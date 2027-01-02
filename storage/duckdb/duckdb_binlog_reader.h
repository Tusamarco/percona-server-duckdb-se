/* Copyright (c) 2026-present, Marco Tusa. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef STORAGE_DUCKDB_DUCKDB_BINLOG_READER_H_
#define STORAGE_DUCKDB_DUCKDB_BINLOG_READER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "my_inttypes.h"
#include "my_thread.h"
#include "storage/duckdb/duckdb_applier.h"
#include "storage/duckdb/duckdb_history_requests.h"  // ReplicatedRequest
#include "storage/duckdb/duckdb_changes.h"
#include "storage/duckdb/duckdb_ddl.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_registry.h"  // BinlogPos
#include "storage/duckdb/duckdb_row_decoder.h"

class THD;
struct Log_info;

namespace mysql::binlog::event {
class Format_description_event;
class Table_map_event;
}

namespace duckdb_se {

/** The full path of a binary log named without directory. */
std::string binlog_full_path(const std::string &base);
/** The binary logs in the index, oldest first, without directory; empty if
    the index cannot be read. */
std::vector<std::string> binlog_files();

/**
  DWL#14 14b: what the start of a restored backup does. The applier replays
  the backup's binary log segment (`dir`, files named as on the source) from
  `from` to `stop`, then goes on at the start of `restart_file`, a binary log
  of this server.
*/
struct RestorePlan {
  bool replay{false};
  std::string dir;
  std::vector<std::string> files;
  BinlogPos from;
  BinlogPos stop;
  std::string restart_file;
};

/**
  DWL#4 steps 4a to 4c-1: follows the binary log after each sync, assembles
  the transactions that touch loaded tables, decodes their rows and collapses
  them per primary key, then merges committed transactions into batches and
  commits each batch to DuckDB in one DuckDB transaction, together with the
  applied position. It runs on one plugin-owned thread without THD and uses
  only the binlog file reader and the standalone event library; DuckDB calls
  run on the executor through the reader's own connection.
*/
class BinlogReader {
 public:
  struct Status {
    std::string state;
    BinlogPos position;
    unsigned long long transactions{0};
    unsigned long long row_events{0};
    unsigned long long rows_decoded{0};
    unsigned long long changes{0};
    std::string last_gtid;
    unsigned long long batches{0};
    unsigned long long rows_written{0};
    unsigned long long large_transactions{0};
    unsigned long long pieces{0};
    unsigned long long ddl_refreshes{0};
    /** DDL applied to a copy in place, without a rebuild (DWL#11 11d). */
    unsigned long long ddl_in_place{0};
    unsigned long long ddl_renames{0};
    unsigned long long ddl_failures{0};
    unsigned long long ddl_deferred{0};
    unsigned long long archived_rows{0};
    unsigned long long purge_transactions{0};
    BinlogPos applied;
    std::string applied_gtid;
    /** Monitoring (2026-11-20). How far DuckDB is behind: 0 when every
        committed transaction is applied; otherwise the age of the oldest
        transaction committed in MySQL and not yet in DuckDB (its
        immediate_commit_timestamp), like Seconds_Behind_Source. */
    double lag_seconds{0};
    /** The state as a number: 0 idle, 1 reading, 2 waiting to commit,
        3 committing, 4 refreshing a copy, 5 error, 6 stopped. */
    unsigned state_code{6};
    /** DuckDB memory and spill (duckdb_memory()), sampled about every 5 s by
        the reader thread (no DuckDB call on the session that asks). */
    unsigned long long memory_used{0};
    unsigned long long temp_storage{0};
    /** DWL#13 step 2: used and free blocks of repository.duckdb times the
        block size (pragma_database_size()), sampled with the memory. Blocks
        freed by deletes or an unload count as free after a checkpoint. */
    unsigned long long lake_used_bytes{0};
    unsigned long long lake_free_bytes{0};
    /** Where the applier's time goes (DWL#11 11a), microseconds since it
        started: reading and decoding events, writing batches in DuckDB,
        the applied position and COMMIT, refreshes after DDL. */
    unsigned long long time_read_us{0};
    unsigned long long time_write_us{0};
    unsigned long long time_commit_us{0};
    unsigned long long time_refresh_us{0};
    /** The last committed batch: "transactions,rows,milliseconds". */
    std::string last_batch;
    /** DWL#11 11b: the factor of the batch size limits now (1 caught up, up
        to kMaxBatchScale while behind). */
    unsigned batch_scale{1};
    unsigned long long batch_byte_closes{0};
    /** DWL#11 11c-2: refreshes after DDL queued or running on the refresh
        worker, the one running ("db.table", empty when none), and the
        worker's time in microseconds. */
    unsigned long long refresh_queue{0};
    std::string refreshing;
    unsigned long long time_refresh_worker_us{0};
    /** DWL#11 11h: microseconds the reader waited for the committer (a batch
        still committing when the next one was ready, or a drain); and the
        largest batch in memory since the start, in bytes (an estimate:
        decoded values and their strings, map entries). */
    unsigned long long time_wait_commit_us{0};
    unsigned long long batch_memory_max{0};
    /** DWL#12 step 3: batch commits retried after DuckDB ran out of
        memory. */
    unsigned long long out_of_memory_retries{0};
  };

  /** DWL#11 11b: behind, the batch size limits double after each batch up
      to this factor of duckdb_apply_batch_max_trx / _rows. */
  static constexpr unsigned kMaxBatchScale = 16;

  static BinlogReader &instance();
  static void register_psi();

  bool start(size_t stack_size, std::string *err);
  void stop();
  /**
    The server is about to destroy the binary log (BFN_BINLOG_END, called by
    clean_up() before plugin_shutdown()): we stop the reader now, and start()
    refuses from now on. The pending batch is still committed.
  */
  void binlog_end();
  /**
    Waits until the applied position reaches pos, asking the reader to commit
    its pending batch at once (resync of a history table, DWL#3 step 3b).
    *not_running: the reader is stopped or in error, nothing to wait for.
    true on timeout (60 s) or KILL, with *err.
  */
  bool wait_applied(const BinlogPos &pos, THD *thd, bool *not_running,
                    std::string *err,
                    unsigned long long timeout_ms = 60000);

  /**
    Called by the transaction observer (after_commit) after the InnoDB
    commit of each transaction, in binary log order with
    binlog_order_commits=ON: the reader never reads past what InnoDB has
    committed. It only records the position and wakes the reader.
  */
  void notify_committed(const char *file, my_off_t pos);
  /**
    The end of the last transaction committed in the binary log (notified by
    after_commit, or the binary log end when the reader started); false when
    the reader is not running or knows none. A rotation (FLUSH BINARY LOGS,
    max_binlog_size) moves the binary log end into a file that holds only
    headers, which the reader reads only with the next commit: a wait for
    that end would never finish. Every commit acknowledged to its client
    has been notified, so this position covers whatever a session can know
    is committed.
  */
  bool committed_position(BinlogPos *pos);
  Status status();
  /** Bytes of binary log between the applied position and the end of the
      binary log, across files (file sizes from the binary log directory); 0
      when everything is applied. */
  unsigned long long lag_bytes();
  /** DWL#13 step 2: bytes of the binary log files the server cannot purge
      because the applier still needs them, from the file it protects to the
      file before the current one (the server never purges the current
      one). 0 when the applier is stopped or works in the current file. */
  unsigned long long held_binlog_bytes();
  /** DWL#13 step 3: the oldest binary log file the applier protects, or
      empty when it protects none. */
  std::string held_binlog_file();
  /** DWL#11 11f: the applier's view of one copy, for
      INFORMATION_SCHEMA.DUCKDB_TABLES. */
  struct TableApply {
    /** Seconds, or unknown (NULL): applier not running or in error, a
        refresh queued at the start (the DDL's time is not kept). */
    bool lag_known{false};
    double lag_seconds{0};
    /** Rows written in the copy since the applier started (deletes,
        archive marks, inserts; an update is a delete and an insert). */
    unsigned long long applied_rows{0};
  };
  /**
    Lag of one copy: the age of the oldest transaction committed in MySQL
    that changed it and is not in DuckDB. The part of the binary log not
    read yet counts for every table (we do not know which tables it
    changes): never less than the age of the oldest unread transaction.
    refreshing: the age of the DDL whose refresh is queued or running.
  */
  TableApply table_apply(const std::string &db, const std::string &table,
                         bool refreshing);

  /** duckdb_apply_debug_log: one error log line per collapsed change. */
  void set_debug_log(bool on) { m_debug_log = on; }
  /**
    duckdb_apply_batch_max_trx / _max_rows / _max_delay_ms. _max_rows is also
    the piece size of large transactions (4c-2).
  */
  void set_batch_max_trx(unsigned long long n) { m_batch_max_trx = n; }
  void set_batch_max_rows(unsigned long long n) { m_batch_max_rows = n; }
  /** duckdb_apply_batch_max_bytes (DWL#12 step 6); 0: no cap. */
  void set_batch_max_bytes(unsigned long long n) { m_batch_max_bytes = n; }
  void set_batch_max_delay_ms(unsigned long long ms) {
    m_batch_max_delay_ms = ms;
    m_cv.notify_all();
  }
  /**
    duckdb_apply_gap_action: when a binary log we need was purged, stop (false)
    or continue at the first available one (true).
  */
  void set_gap_first_available(bool on) { m_gap_first_available = on; }

  /**
    duckdb_apply_start_position: "FIRST", "CURRENT" or a binary log name (its
    start). Resolves it against the binlog index. true on error.
  */
  static bool resolve_start_position(const std::string &value, BinlogPos *pos,
                                     std::string *err);
  /**
    Restarts the reader at `to`, which becomes the applied position. Refused
    before the applied position (transactions would be applied twice).
    *behind gets the tables that may miss changes. The caller holds
    Lake::mutex() and the lake is open. true on error; the reader runs again
    in every case.
  */
  bool repoint(const BinlogPos &to, THD *thd, std::vector<std::string> *behind,
               std::string *err);
  /** A warning when binlog expiry may purge logs the reader needs, or "". */
  static std::string expiry_warning();

  /**
    DWL#17 17a: the rows that statements removing rows without row events
    (TRUNCATE TABLE, DROP / TRUNCATE PARTITION) removed from a history copy
    while its refresh waited. The old copy stopped being applied at the
    first statement; the refresh reads InnoDB as it is at the load. The
    binary log between them is replayed per primary key: a key's first row
    event says whether its old row was still there, a later insert of a
    present key proves a removal by a statement in between, and a key still
    present at the end and missing from InnoDB was removed too. Keys no row
    event touched are compared by the load (old copy against InnoDB).
    Each candidate carries the range of removal statements that may have
    removed it: archived when one of them was tagged duckdb_avoid_purge.
  */
  struct DdlReplay {
    struct Removal {
      bool tagged{false};
      unsigned long long time{0};  // commit time, microseconds
    };
    /** In binary log order; filled by the caller with the first statement
        (RefreshFrom) when it removed rows, then by purged_rows(). */
    std::vector<Removal> removals;
    struct Candidate {
      std::shared_ptr<const TableInfo> info;
      Row row;
      /** Removal statements [lo, hi] that may have removed the row. */
      size_t lo{0}, hi{0};
    };
    /** Rows written in the window and removed by a later statement (a
        later insert of the same key proves it): their binlog values. */
    std::vector<Candidate> removed_values;
    /** Keys of old-copy rows a statement removed (the key's first row event
        is an insert): the row is taken from the old copy, if it has it. */
    std::vector<Candidate> removed_old;
    /** Rows present at the end of the window, written in it: removed if
        InnoDB does not have their key at the load. */
    std::vector<Candidate> present_values;
    /** One row (any image) of every key a row event touched: these keys
        are not compared by the load. */
    std::vector<Candidate> touched;
  };

  /** The rows of purge transactions on one table, as of one Table_map. */
  struct PurgedRows {
    TableInfo info;
    std::vector<ArchivedRow> rows;
  };
  /**
    Reads the binary log after `from` up to `to` for the purge transactions
    (DWL#5) on the table, under any of `names`, and returns their deleted
    rows with the purge's commit time (DWL#11 11c-1). A refresh after DDL
    of a history copy keeps them as archived rows: those rows are no longer
    in InnoDB, and the old copy never received the purges. Called by the
    load, outside the reader thread. true on error (a file purged, a partial
    row image), with *err.
  */
  static bool purged_rows(const BinlogPos &from, const BinlogPos &to,
                          const std::vector<TableName> &names,
                          std::vector<PurgedRows> *out, std::string *err,
                          DdlReplay *replay = nullptr);



 private:
  struct Trx {
    bool relevant{false};
    std::string gtid;
    std::string tag;
    /** The transaction carries the duckdb_avoid_purge tag (DWL#5). */
    bool purge{false};
    /** Original commit time in microseconds: the archive time (DWL#5). */
    unsigned long long commit_time{0};
    /** Commit time on this server (immediate_commit_timestamp), for the
        lag in seconds. */
    unsigned long long local_time{0};
    /**
      Collapsed changes per (db, table): of the whole transaction, or of the
      current piece when it is applied in pieces.
    */
    TableBatches changes;
    /** Rows of loaded tables decoded in `changes`. */
    unsigned long long rows{0};
    /** Estimated bytes of `changes` (DWL#12 step 6): added at decode,
        not reduced when changes collapse (an overestimate), recounted
        exactly when it reaches duckdb_apply_batch_max_bytes. */
    unsigned long long bytes{0};
    /** Its first piece opened the DuckDB transaction (DWL#12 step 6b).
        Kept after an error, which closes that transaction. */
    bool in_pieces{false};
    /** Replicated history requests (DWL#8 phase 4): rows written to
        __duckdb.history_requests. */
    std::vector<ReplicatedRequest> requests;
  };

  BinlogReader() = default;
  static void *thread_main(void *arg);
  void loop();
  /** Puts the reader in error state and waits until it is stopped. */
  void fail_and_wait(const std::string &err);
  bool current_end(BinlogPos *pos, std::string *err);
  bool initial_position(BinlogPos *pos, std::string *err);
  /**
    DWL#14: a lake with a backup cut marker is a restored backup (the live
    lake never keeps the marker). With its binary log segment in the lake
    directory, *plan says what to replay: the oldest binary log of this
    server whose starting GTID set the segment reaches exactly gives the
    stop and where to go on; the marker records them ('replaying') before
    anything is applied, so a restart resumes the replay. A copy restored
    on its own server with its binary logs (no segment, its position still
    in the binary log) just drops the marker. true with *err otherwise: no
    segment, a segment of another backup, or no binary log the segment
    reaches (InnoDB and the copy come from different points).
  */
  bool restore_position(const BinlogPos &applied, RestorePlan *plan,
                        std::string *err);
  /** Applies the plan's segment through the normal event path. */
  bool replay_segment(const RestorePlan &plan, std::string *err);
  /** After the replay: the applied position moves to the plan's restart
      file, the marker and the old log's load positions go, in one DuckDB
      transaction. */
  bool finish_restore(const RestorePlan &plan, std::string *err);
  bool read_file(const BinlogPos &from, const BinlogPos &end,
                 BinlogPos *reached, bool *eof, std::string *err);
  /**
    The binary log after `file`. *gap is set when the logs in between were
    purged (or `file` itself, before we finished it).
  */
  bool next_file(const std::string &file, std::string *next, bool *gap,
                 std::string *err);
  /**
    A purged range ending before `resume`: with duckdb_apply_gap_action=STOP
    an error, otherwise a warning and we continue at `resume`.
  */
  bool handle_gap(const std::string &what, const BinlogPos &resume,
                  std::string *err);
  bool handle_event(const unsigned char *data, const BinlogPos &at,
                    const mysql::binlog::event::Format_description_event &fde,
                    std::string *err);
  static bool table_info(const mysql::binlog::event::Table_map_event &ev,
                         TableInfo *info, std::string *err);
  bool handle_rows(const char *buf,
                   const mysql::binlog::event::Format_description_event &fde,
                   const BinlogPos &at, std::string *err);
  /** DDL on loaded tables: rename and refresh the copies (step 4d). */
  bool handle_ddl(const DdlStatement &ddl, const BinlogPos &at,
                  std::string *err);
  /** Refreshes one copy after DDL: in place or attributes on the reader, a
      rebuild queued on the refresh worker (DWL#11 11c-2); deferred if the
      table was renamed. */
  void refresh_copy(const TableName &t, const ColumnRenames &ddl_renames,
                    const BinlogPos &at, bool attribute_only = false,
                    const ColumnOps *in_place_ops = nullptr,
                    bool removes_rows = false);
  /** Runs the internal SECONDARY_LOAD of a refresh, on con (the reader's or
      the worker's) and its outcome. With in_place_ops on the reader, the
      change is made in place only: true when the copy needs a rebuild
      instead (nothing changed; the caller queues it). */
  bool run_refresh(Lake::Connection &con, bool attached, const TableName &t,
                   const ColumnRenames &renames, const RefreshFrom &from,
                   bool attribute_only, const ColumnOps *in_place_ops,
                   bool on_worker);
  /** A copy that could not follow a DDL: stale, error log, counter. */
  void ddl_failed(Lake::Connection &con, const TableName &t,
                  const std::string &why);
  /** DWL#11 11c-2: the refresh worker thread. */
  static void *refresh_worker_main(void *arg);
  /** A refresh of t queued or running (m_mutex held). */
  bool refresh_busy_locked(const TableName &t) const;
  /** Waits until no refresh of these tables is queued or running. */
  void wait_refreshes(const std::vector<TableName> &tables);
  /** Waits until the refresh worker has nothing queued or running. */
  void wait_all_refreshes();
  /** Queues the refreshes left 'refreshing' by the last stop. */
  void queue_left_refreshes();
  /** A compressed transaction: its inner events, decompressed. */
  bool handle_payload(const char *buf,
                      const mysql::binlog::event::Format_description_event &fde,
                      const BinlogPos &at, std::string *err);
  static bool invalid_event(const char *what, const BinlogPos &at,
                            std::string *err);
  /** A row written to __duckdb.history_requests (DWL#8 phase 4). */
  bool request_row(const TableInfo &info, const Row &row, std::string *err);
  /** Ends a transaction that carries history requests: applies them. */
  bool apply_requests(const BinlogPos &at, std::string *err);
  /** Ends the current transaction at `at` (after its last event). */
  bool end_transaction(bool commit, const BinlogPos &at, std::string *err);
  /**
    Net changes of `changes`; with duckdb_apply_debug_log, one line per
    changed key (at most kMaxDebugLines).
  */
  unsigned long long count_changes(const TableBatches &changes);
  /**
    Writes the changes of the current transaction collected so far as one
    piece (4c-2). The first piece commits the pending batch and opens the
    DuckDB transaction, which stays open until the transaction ends.
  */
  bool write_piece(std::string *err);
  /** Ends the large transaction: last piece, applied position, COMMIT. */
  bool commit_large(const BinlogPos &at, std::string *err);
  /** Rolls back an open large transaction (error, gap, stop). */
  void abandon_large(const char *why);
  /**
    The server never purges the binary log of the applied position nor a
    later one while the applier runs (or waits in error state): we register
    it as being read, as a dump thread does (2026-12-15: a PURGE after the
    reader had read a whole file made it stop on a gap). PURGE BINARY LOGS
    then stops there with a warning; the DBA frees the files with
    duckdb_enable = OFF. Reader thread only.
  */
  void protect_binlog(const std::string &file);
  /** The reader and the committer both move the protection. */
  std::mutex m_guard_mutex;
  /** Lets the server purge every binary log again (the reader stops). */
  void release_binlog();
  /** Commits the batch when a limit is reached (or `force`): hands it over
      to the committer (DWL#11 11h). */
  bool maybe_commit(bool force, std::string *err);
  /** Commits the pending batch and waits until it is committed: what
      follows (DDL, large transactions, requests, stop) comes after it. */
  bool commit_pending(std::string *err);
  /**
    DWL#11 11h: the committer thread writes and commits the batch the reader
    handed over (m_inflight), on its own connection, while the reader reads
    the next one. One batch in flight at most: batches commit one at a time
    in binary log order, each with its applied position.
  */
  static void *committer_main(void *arg);
  void committer_loop();
  /** Gives m_batch to the committer once the previous one is committed; the
      reader goes on with an empty batch. true on error. Reader thread. */
  bool hand_over(std::string *err);
  /** Waits until the committer has committed what it was given; true when
      it failed, with its error. Reader thread. */
  bool drain(std::string *err);
  /** Estimated bytes of a batch in memory (status batch_memory_max). */
  static unsigned long long batch_memory(const Batch &batch);
  /** The same for a set of changes (a batch's or a transaction's). */
  static unsigned long long changes_memory(const TableBatches &tables);
  /** Adds the reading time of the pass since m_read_mark (m_mutex held). */
  void fold_read_time_locked();
  /** When the pending batch must be committed at the latest. */
  std::chrono::steady_clock::time_point batch_deadline() const;
  /** Commits what is pending when the reader stops (best effort). */
  void flush_on_stop();

  std::mutex m_mutex;
  std::condition_variable m_cv;
  bool m_running{false};
  std::atomic<bool> m_stop{false};
  /** Set by binlog_end(): mysql_bin_log must not be used any more. */
  std::atomic<bool> m_binlog_ended{false};
  /** wait_applied() wants the pending batch committed now (under m_mutex). */
  bool m_flush_requested{false};
  /** Idle with nothing pending: all read changes are committed (m_mutex). */
  bool m_caught_up{false};
  /** DWL#14: replaying a backup's binary log segment (m_mutex). Positions
      then name the source's files: wait_applied() never takes them as
      reached. */
  bool m_replaying{false};
  /** While replaying: the directory read_file() opens files in. */
  std::string m_segment_dir;
  std::atomic<bool> m_debug_log{false};
  std::atomic<unsigned long long> m_batch_max_trx{1000};
  std::atomic<unsigned long long> m_batch_max_rows{100000};
  std::atomic<unsigned long long> m_batch_max_bytes{0};
  /** Batches and pieces closed by duckdb_apply_batch_max_bytes (under
      m_mutex). */
  unsigned long long m_batch_byte_closes{0};
  std::atomic<unsigned long long> m_batch_max_delay_ms{1000};
  std::atomic<bool> m_gap_first_available{false};
  size_t m_stack_size{0};
  my_thread_handle m_thread;
  BinlogPos m_committed;  // last committed position, from the observer
  BinlogPos m_position;  // next position to read (start of the next pass)
  // End of the last transaction read, also inside a pass (status only: a
  // pass reads to the committed end and commits batches on the way, while
  // m_position moves only when it ends).
  BinlogPos m_read_at;
  std::string m_state{"stopped"};
  unsigned long long m_transactions{0};
  unsigned long long m_row_events{0};
  unsigned long long m_rows_decoded{0};
  unsigned long long m_changes{0};
  std::string m_last_gtid;
  unsigned long long m_batches{0};
  unsigned long long m_rows_written{0};
  unsigned long long m_large_transactions{0};
  unsigned long long m_pieces{0};
  unsigned long long m_ddl_refreshes{0};
  unsigned long long m_ddl_in_place{0};
  unsigned long long m_ddl_renames{0};
  unsigned long long m_ddl_failures{0};
  unsigned long long m_ddl_deferred{0};
  unsigned long long m_archived_rows{0};
  unsigned long long m_purge_transactions{0};
  // DWL#11 11a timings (under m_mutex), see Status.
  unsigned long long m_time_read_us{0};
  unsigned long long m_time_write_us{0};
  unsigned long long m_time_commit_us{0};
  unsigned long long m_time_refresh_us{0};
  // Reading time of the pass in progress, counted up to m_read_mark: a pass
  // can last a whole catch-up, so each batch commit adds what was read so
  // far (fold_read_time_locked()). m_inner_mark: write + commit + refresh
  // time at m_read_mark. Under m_mutex.
  bool m_in_pass{false};
  std::chrono::steady_clock::time_point m_read_mark;
  unsigned long long m_inner_mark{0};
  // DWL#11 11h (under m_mutex): what the reader spent on anything but
  // reading (pieces, its own refreshes, waiting for the committer): reading
  // time is the pass minus this, as commits now run beside it.
  unsigned long long m_reader_busy_us{0};
  unsigned long long m_time_wait_commit_us{0};
  unsigned long long m_batch_memory_max{0};
  unsigned long long m_out_of_memory_retries{0};  // under m_mutex
  /** Retries of the current large transaction after DuckDB ran out of
      memory (DWL#12 step 6b); reader thread only, 0 once it commits. */
  unsigned m_large_oom_attempt{0};
  std::string m_last_batch;
  // DWL#11 11b: factor of the batch size limits (reader thread; atomic for
  // the status).
  std::atomic<unsigned> m_batch_scale{1};
  // More committed binary log than read: the reader is behind (m_mutex
  // taken here).
  bool behind();
  // The lag now (m_mutex held), as Status::lag_seconds.
  double lag_locked() const;
  BinlogPos m_applied;  // last committed (applied) position
  std::string m_applied_gtid;
  // Lag (under m_mutex): local commit time of the oldest transaction in the
  // pending batch, of the last transaction read, and the time the reader
  // fell behind after being caught up (microseconds since the epoch).
  unsigned long long m_pending_since{0};
  unsigned long long m_read_time{0};
  unsigned long long m_behind_since{0};
  unsigned long long m_batch_last_time{0};  // newest transaction in the batch
  // DWL#11 11h: oldest transaction of the batch being filled (the in-flight
  // batch keeps m_pending_since until it is committed), and the newest of
  // the in-flight batch.
  unsigned long long m_filling_since{0};
  unsigned long long m_inflight_last_time{0};
  unsigned long long m_applied_time{0};     // newest applied transaction
  // DuckDB memory sample (duckdb_memory()), written by the reader thread.
  std::atomic<unsigned long long> m_memory_used{0};
  std::atomic<unsigned long long> m_temp_storage{0};
  std::atomic<unsigned long long> m_lake_used_bytes{0};
  std::atomic<unsigned long long> m_lake_free_bytes{0};
  std::chrono::steady_clock::time_point m_memory_sampled{};
  /** Samples duckdb_memory() when the last sample is 5 s old (reader thread,
      outside m_mutex). */
  void sample_memory();
  // Used only by the reader thread.
  /** Registered with mysql_bin_log while set (protect_binlog()). */
  Log_info *m_purge_guard{nullptr};
  std::string m_purge_guard_file;
  std::map<unsigned long long, std::pair<std::string, std::string>>
      m_table_map;
  /** Decoded Table_map of loaded tables in the current transaction, by
      table id. */
  std::map<unsigned long long, std::shared_ptr<const TableInfo>> m_table_info;
  /**
    DWL#11 11g: decoded Table_maps kept across transactions, by table id,
    with the bytes they were decoded from (names, column types, metadata,
    optional metadata: all table_info() reads). The same bytes give the
    same TableInfo, so a later Table_map with them is not decoded again.
  */
  struct CachedTableMap {
    std::string signature;
    std::shared_ptr<const TableInfo> info;
  };
  std::map<unsigned long long, CachedTableMap> m_table_cache;
  /** The decoded Table_map for ev, from m_table_cache or decoded now. */
  bool cached_table_info(const mysql::binlog::event::Table_map_event &ev,
                         std::shared_ptr<const TableInfo> *info,
                         std::string *err);
  Trx m_trx;
  Batch m_batch;
  /**
    Open while a large transaction is applied in pieces (4c-2): from its
    first piece to its end. Rolled back before m_con is closed.
  */
  OpenTransaction m_large;
  /** The reader thread is attached to the session service (refresh). */
  bool m_session_attached{false};
  /** The reader's DuckDB connection, open while the thread runs. */
  std::unique_ptr<Lake::Connection> m_con;
  /** DWL#11 11h: the committer, its connection and the batch it commits.
      m_inflight and the flags are handed over under m_mutex;
      m_commit_cv signals both ways. */
  std::unique_ptr<Lake::Connection> m_commit_con;
  Batch m_inflight;
  bool m_inflight_busy{false};
  bool m_commit_failed{false};
  std::string m_commit_error;
  bool m_stop_committer{false};
  std::condition_variable m_commit_cv;
  my_thread_handle m_committer_thread;
  bool m_committer_started{false};
  std::thread::id m_reader_thread_id;
  /** DWL#11 11f (m_mutex): per table, the local commit time of its oldest
      transaction in the batch being read, in the batch in flight; rows
      written per table since the start. One entry per table, set when a
      table enters a batch, not per transaction. */
  std::map<TableKey, unsigned long long> m_filling_tables;
  std::map<TableKey, unsigned long long> m_inflight_tables;
  std::map<TableKey, unsigned long long> m_table_rows;
  /** DWL#11 11c-2: rebuilds after DDL waiting for the refresh worker, and
      the one it runs (under m_mutex; m_refresh_cv signals changes). */
  struct RefreshJob {
    TableName table;
    ColumnRenames renames;
    RefreshFrom from;
    /** Local commit time of the DDL, microseconds (0: queued at the start,
        unknown). DWL#11 11f. */
    unsigned long long since{0};
  };
  std::deque<RefreshJob> m_refresh_queue;
  TableName m_refresh_active;
  unsigned long long m_refresh_active_since{0};
  std::condition_variable m_refresh_cv;
  my_thread_handle m_refresh_thread;
  bool m_refresh_thread_started{false};
  /** Time of the refresh worker's loads, microseconds (m_mutex). */
  unsigned long long m_time_refresh_worker_us{0};
  /** Last batch commit, for position-only commits. */
  std::chrono::steady_clock::time_point m_last_commit;
};

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_BINLOG_READER_H_
