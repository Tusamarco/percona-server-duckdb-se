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

#ifndef STORAGE_DUCKDB_DUCKDB_LAKE_H_
#define STORAGE_DUCKDB_DUCKDB_LAKE_H_

#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>

#include "duckdb.h"

class THD;

namespace duckdb_se {

/** The message of a loadable function's error, with DuckDB's text for a
    task interrupted by KILL ("INTERRUPT Error: Interrupted!") written as
    "interrupted"; the rest of the message (a resume call) is kept. */
std::string udf_error_text(const std::string &err);
/** Runs one statement on a DuckDB connection. Call only on an executor thread. */
bool run_sql(duckdb_connection con, const std::string &sql, std::string *err);
/** Runs a query and returns its first value as text. Executor thread only. */
bool query_value_sql(duckdb_connection con, const std::string &sql,
                     std::string *value, std::string *err);

/** DuckDB ran out of memory (duckdb_memory_limit; DWL#12 step 3). Errors
    reach us as text from the executor thread: DuckDB writes the type of an
    OutOfMemoryException as "Out of Memory Error", and its buffer manager's
    messages ("could not allocate block", "failed to pin block", ...) also
    appear wrapped in other errors (at COMMIT). */
bool is_out_of_memory_error(const std::string &err);

/** Settings used when the lake opens (from the duckdb_* variables). */
struct LakeSettings {
  const char *data_path;
  unsigned long long memory_limit;
  /** duckdb_checkpoint_threshold: WAL size that makes DuckDB checkpoint
      at the next commit (DWL#12 step 5). */
  unsigned long long checkpoint_threshold;
  unsigned int threads;
  unsigned int executor_threads;
  unsigned long long executor_stack_size;
  /** duckdb_tmp_path: where DuckDB spills (empty: <data_path>/tmp; a
      relative path against the datadir). */
  const char *tmp_path;
  /** duckdb_restore_path: where backups are read from by
      duckdb_history_restore (DWL#14 14f); empty: none. */
  const char *restore_path;
  /** duckdb_files_path: where the import and export functions read and
      write files (DWL#14 14g); empty: none. */
  const char *files_path;
};

/**
  The DuckDB instance of this server, in memory, with the lake attached as
  "lake": a native DuckDB database file, repository.duckdb (2026-11-25,
  named lake.duckdb until 2026-11-26). A DuckLake lake of a version before
  2026-11-25 is refused: the versions up to the tag duckdb-ducklake-migration
  migrate it. There is one per process. Callers hold mutex() around open(), close()
  and the setters. Every DuckDB call runs on an executor thread. All functions
  follow the server convention: true means error, with the message in *err.
*/
class Lake {
 public:
  /**
    A DuckDB connection for one operation of one session. Every call runs on an
    executor thread; a KILL of the session interrupts it. While a Connection
    exists the lake cannot be closed: close() waits.
  */
  class Connection {
   public:
    ~Connection();
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    /**
      Runs fn(connection, err) on an executor thread. A KILL of the session
      drops the task if it is queued and interrupts it if it runs. true on
      error.
    */
    bool execute(
        const std::function<bool(duckdb_connection, std::string *)> &fn,
        std::string *err);
    /**
      Same as execute(), but not interruptible: for cleanup (ROLLBACK, destroying
      an appender), which must run even after a KILL.
    */
    bool execute_cleanup(
        const std::function<bool(duckdb_connection, std::string *)> &fn,
        std::string *err);
    bool run(const std::string &sql, std::string *err);
    /** Runs a query and returns the first value of the first row as text. */
    bool query_value(const std::string &sql, std::string *value,
                     std::string *err);

   private:
    friend class Lake;
    bool run_task(
        const std::function<bool(duckdb_connection, std::string *)> &fn,
        std::string *err, bool interruptible);
    Connection(std::shared_lock<std::shared_mutex> usage,
               duckdb_connection con, THD *thd);
    std::shared_lock<std::shared_mutex> m_usage;
    duckdb_connection m_con;
    /** Session to check for KILL; nullptr for internal operations. */
    THD *m_thd;
  };

  static Lake &instance();

  std::mutex &mutex() { return m_mutex; }
  /**
    Held by the binlog applier while it commits a batch and by an unload while
    it changes a table and the registry: the applier never writes a table
    being unloaded.
  */
  std::mutex &apply_mutex() { return m_apply_mutex; }
  bool is_open() const { return m_db != nullptr; }
  /** Resolved lake directory, empty when closed. */
  const std::string &path() const { return m_path; }
  /** Resolved duckdb_restore_path, empty when unset or closed. */
  const std::string &restore_path() const { return m_restore_path; }
  /** Resolved duckdb_files_path, empty when unset or closed. */
  const std::string &files_path() const { return m_files_path; }

  /**
    Resolves and checks the lake directory, creates what is missing, starts the
    executor, opens DuckDB and attaches the lake (design doc, Startup sequence).
  */
  bool open(const LakeSettings &settings, std::string *err);
  /** Waits for open Connections, closes DuckDB and stops the executor. */
  void close();

  /**
    DWL#13 step 4, duckdb_compact_lake(): with the lake closed (the caller
    holds mutex()), copies repository.duckdb into a new file with a DuckDB
    instance of its own, checks every table there, and puts the new file in
    place (the old one stays as repository.duckdb.old until
    remove_replaced()). A crash at any point is recovered at the next
    open. true on error, the repository unchanged.
  */
  static bool compact_closed(const LakeSettings &settings,
                             std::string *summary, std::string *err);
  /** Removes the file a compaction replaced, once the lake opened. */
  static void remove_replaced(const LakeSettings &settings);
  /** The compacted file does not open: the replaced one goes back (the
      compacted one kept as repository.duckdb.failed). */
  static bool restore_replaced(const LakeSettings &settings, std::string *err);

  /** A new connection for thd, or nullptr with *err set. */
  std::unique_ptr<Connection> connect(THD *thd, std::string *err);

  bool set_memory_limit(unsigned long long bytes, std::string *err);
  bool set_threads(unsigned int threads, std::string *err);
  bool set_checkpoint_threshold(unsigned long long bytes, std::string *err);
  /** Size of the DuckDB WAL (repository.duckdb.wal) in bytes; 0 when the
      lake is closed or there is no WAL. Never waits for mutex(), held
      by a long open or close: SHOW STATUS stays responsive. */
  unsigned long long wal_bytes();
  /** Size of repository.duckdb in bytes (DWL#13 step 2), from the file
      system; 0 when the lake is closed. Never waits for mutex(). */
  unsigned long long lake_file_bytes();

 private:
  Lake() = default;
  /** Runs SQL on the admin connection; executor thread only. */
  bool run(const std::string &sql, std::string *err) {
    return run_sql(m_admin, sql, err);
  }
  /** Runs a nullptr-terminated list of statements; executor thread only. */
  bool run_all(const char *const *statements, std::string *err);
  /** DuckDB part of open(): runs on an executor thread. */
  bool open_duckdb(const std::string &lake, const std::string &tmp,
                   const LakeSettings &settings, std::string *err);
  /** Closes DuckDB: runs on an executor thread. */
  void close_duckdb();
  /** Drops build tables left by a load interrupted before its swap. */
  void drop_build_leftovers();

  std::mutex m_mutex;
  std::mutex m_apply_mutex;
  /** Shared by each Connection, exclusive while opening or closing. */
  std::shared_mutex m_usage;
  duckdb_database m_db{nullptr};
  /** Internal connection for setup and settings; operations get their own. */
  duckdb_connection m_admin{nullptr};
  std::string m_path;
  std::string m_restore_path;
  std::string m_files_path;
  /** The WAL file while the lake is open, for wal_bytes(). */
  std::mutex m_wal_mutex;
  std::string m_wal_path;
};

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_LAKE_H_
