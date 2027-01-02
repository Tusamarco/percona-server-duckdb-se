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

#include "storage/duckdb/duckdb_binlog_reader.h"

#include <strings.h>

#include <algorithm>
#include <functional>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "my_sys.h"
#include "mysql/binlog/event/binlog_event.h"
#include "mysql/binlog/event/compression/payload_event_buffer_istream.h"
#include "mysql/binlog/event/control_events.h"
#include "mysql/binlog/event/rows_event.h"
#include "mysql/binlog/event/statement_events.h"
#include "mysql/psi/mysql_thread.h"
#include "sql/binlog.h"         // mysql_bin_log, Log_info
#include "my_dir.h"             // my_stat
#include "sql/binlog_reader.h"  // Binlog_file_reader
#include "sql/mysqld.h"  // opt_bin_log, binlog_expire_logs_seconds
#include "sql/rpl_gtid.h"  // Gtid_set
#include "sql/current_thd.h"
#include "sql/sql_thd_internal_api.h"  // create_internal_thd
#include "storage/duckdb/duckdb_backup.h"  // restore_position
#include "storage/duckdb/duckdb_crash.h"
#include "storage/duckdb/duckdb_ddl.h"
#include "storage/duckdb/duckdb_history_requests.h"
#include "storage/duckdb/duckdb_json.h"  // set_json_thd
#include "storage/duckdb/duckdb_load.h"  // refresh and rename after DDL
#include "storage/duckdb/duckdb_offload.h"  // memory_limit_bytes
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_session.h"
#include "storage/duckdb/duckdb_types.h"  // quote_literal

namespace duckdb_se {

// GTID tag of purge transactions on retain_history tables (DWL#5). Fixed: the
// purge job's SQL is the only place it appears, so nothing can disagree.
constexpr const char *kAvoidPurgeTag = "duckdb_avoid_purge";

namespace bev = mysql::binlog::event;

namespace {

PSI_thread_key key_thread_duckdb_reader = PSI_NOT_INSTRUMENTED;

#ifdef HAVE_PSI_INTERFACE
// Visible in performance_schema.threads as thread/duckdb/binlog_reader.
PSI_thread_info reader_thread_info[] = {
    {&key_thread_duckdb_reader, "binlog_reader", "duckdb_binlog",
     PSI_FLAG_SINGLETON | PSI_FLAG_THREAD_SYSTEM, 0, PSI_DOCUMENT_ME}};
#endif

// The table id, column bitmaps and row data of a rows event are protected
// members of the event library class; a derived class gives us read access
// without changing the library.
struct RowsEventHeader : public bev::Rows_event {
  RowsEventHeader(const char *buf, const bev::Format_description_event *fde)
      : bev::Rows_event(buf, fde) {}
  unsigned long long table_id() const { return m_table_id.id(); }
  bev::Log_event_type type() const { return m_type; }
  const std::vector<uint8_t> &before_columns() const {
    return columns_before_image;
  }
  const std::vector<uint8_t> &after_columns() const {
    return columns_after_image;
  }
  const std::vector<uint8_t> &rows() const { return row; }
};

// At most this many debug log lines per transaction.
constexpr unsigned kMaxDebugLines = 100;

// Without changes to loaded tables we record a new applied position at most
// this often: each commit writes to the lake file, and the position only
// shortens the re-read after a restart.
constexpr std::chrono::seconds kPositionCommitInterval{60};

unsigned long long now_micros() {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

}  // namespace

// All binary logs live in the directory of the current one; we keep names
// without directory and build the full path only to open a file.
std::string binlog_full_path(const std::string &base) {
  const char *current = mysql_bin_log.get_log_fname();
  return std::string(current, dirname_length(current)) + base;
}

// The binary logs in the index, oldest first, without directory. Empty if the
// index cannot be read.
std::vector<std::string> binlog_files() {
  std::vector<std::string> files;
  auto [error, list] = mysql_bin_log.get_log_index(true);
  // The listing ends with LOG_INFO_EOF when it reaches the end of the index:
  // that is success. Any other value is a read error.
  if (error != LOG_INFO_EOF) return files;
  for (const std::string &f : list) files.push_back(binlog_base_name(f.c_str()));
  return files;
}

namespace {

bool in_index(const std::vector<std::string> &files, const std::string &file) {
  for (const std::string &f : files)
    if (f == file) return true;
  return false;
}

// The copy follows this server's binary log only if its last applied
// transaction is one this server executed, and its applied position is
// inside its file. A CLONE, InnoDB restored without its copy, or RESET
// BINARY LOGS AND GTIDS give a binary log whose files may have the copy's
// file names but other contents: resuming there by name would apply
// unrelated events (found by DWL#14 14d, 2026-12-23). Returns true on a
// read error; *why is empty when the position can be in this binary log.
bool foreign_position(const BinlogPos &applied, const std::string &gtid,
                      std::string *why, std::string *err) {
  why->clear();
  if (!gtid.empty()) {
    Tsid_map map(nullptr);
    Gtid_set last(&map);
    Gtid_set executed(&map);
    const std::string executed_text = gtid_executed_set();
    if (last.add_gtid_text(gtid.c_str()) != RETURN_STATUS_OK ||
        executed.add_gtid_text(executed_text.c_str()) != RETURN_STATUS_OK) {
      *err = "cannot read the GTID '" + gtid + "' or gtid_executed";
      return true;
    }
    if (!last.is_subset(&executed)) {
      *why = "the last transaction applied to the DuckDB copies, " + gtid +
             ", is not in this server's gtid_executed";
      return false;
    }
  }
  std::error_code ec;
  const auto size =
      std::filesystem::file_size(binlog_full_path(applied.file), ec);
  if (!ec && applied.pos > size)
    *why = "the applied position " + applied.file + ":" +
           std::to_string(applied.pos) + " is after the end of " +
           applied.file + " (" + std::to_string(size) + " bytes)";
  return false;
}

// The first binary log after `file` (names sort in creation order).
bool file_after(const std::vector<std::string> &files, const std::string &file,
                std::string *next) {
  for (const std::string &f : files) {
    if (file < f) {
      *next = f;
      return true;
    }
  }
  return false;
}

// The sequence number of a binary log name (binlog.000028 -> 28).
unsigned long long binlog_sequence(const std::string &name) {
  const size_t dot = name.rfind('.');
  if (dot == std::string::npos) return 0;
  return std::strtoull(name.c_str() + dot + 1, nullptr, 10);
}

std::string join(const std::vector<std::string> &names) {
  std::string out;
  for (const std::string &n : names) out += (out.empty() ? "" : ", ") + n;
  return out;
}

}  // namespace

bool BinlogReader::resolve_start_position(const std::string &value,
                                          BinlogPos *pos, std::string *err) {
  if (!mysql_bin_log.is_open()) {
    *err = "the binary log is not open";
    return true;
  }
  if (strcasecmp(value.c_str(), "CURRENT") == 0) {
    Log_info info;
    if (mysql_bin_log.get_current_log(&info) != 0) {
      *err = "cannot read the current binary log position";
      return true;
    }
    *pos = BinlogPos{binlog_base_name(info.log_file_name), info.pos};
    return false;
  }
  const std::vector<std::string> files = binlog_files();
  if (files.empty()) {
    *err = "cannot read the binary log index";
    return true;
  }
  if (strcasecmp(value.c_str(), "FIRST") == 0) {
    *pos = BinlogPos{files.front(), 0};
    return false;
  }
  // Only a file name: the start of a file is always a transaction boundary.
  const std::string name = binlog_base_name(value.c_str());
  if (!in_index(files, name)) {
    *err = "binary log " + name +
           " is not in the binary log index (use a name from SHOW BINARY "
           "LOGS, FIRST or CURRENT)";
    return true;
  }
  *pos = BinlogPos{name, 0};
  return false;
}

std::string BinlogReader::expiry_warning() {
  if (!opt_bin_log || !opt_binlog_expire_logs_auto_purge ||
      binlog_expire_logs_seconds == 0 || binlog_expire_logs_seconds >= 86400)
    return "";
  return "binlog_expire_logs_seconds=" +
         std::to_string(binlog_expire_logs_seconds) +
         " is less than one day: binary logs the DuckDB applier has not read "
         "yet (while it is stopped or behind) can be purged, and the DuckDB "
         "copies then need a reload";
}

bool BinlogReader::repoint(const BinlogPos &to, THD *thd,
                           std::vector<std::string> *behind,
                           std::string *err) {
  stop();  // commits the pending batch
  bool failed = false;
  bool moved = false;
  {
    auto con = Lake::instance().connect(thd, err);
    BinlogPos applied;
    std::string gtid;
    failed = !con || read_applied_position(*con, &applied, &gtid, err);
    // The binary logs were reset after our last commit (RESET BINARY LOGS
    // AND GTIDS): the applied position is after the end of the binary log
    // and names a file of the old log, so "before the applied position"
    // means nothing; nothing can be applied twice. Load positions of the
    // old log are cleared: otherwise the new log's changes up to them would
    // be skipped as already loaded, silently.
    // The applied position may also belong to another binary log (CLONE,
    // InnoDB restored without its copies, reset with gtid_purged set back):
    // the same as a reset, but every load position is of the other log, so
    // all of them are cleared (end stays empty, before every position).
    BinlogPos end;
    bool reset = false;
    std::string foreign;
    if (!failed && !applied.empty()) {
      std::string end_err;
      reset = !current_end(&end, &end_err) && end < applied;
      if (!reset && !foreign_position(applied, gtid, &foreign, &end_err) &&
          !foreign.empty()) {
        reset = true;
        end = BinlogPos();
      }
    }
    if (!failed && !reset && !applied.empty() && to < applied) {
      *err = "the position " + to.file + ":" + std::to_string(to.pos) +
             " is before the applied position " + applied.file + ":" +
             std::to_string(applied.pos) +
             ": transactions in between would be applied twice";
      failed = true;
    }
    moved = applied.empty() || applied < to;
    if (!failed && reset) {
      if (con->run("UPDATE lake.__mysql.tables SET load_binlog_file = NULL, "
                   "load_binlog_pos = NULL WHERE load_binlog_file > " +
                       quote_literal(end.file) +
                       " OR (load_binlog_file = " + quote_literal(end.file) +
                       " AND load_binlog_pos > " + std::to_string(end.pos) +
                       ")",
                   err))
        failed = true;
      else
        *behind = Registry::instance().forget_old_log_positions(end);
      if (!failed && !foreign.empty())
        DUCKDB_LOG_WARNING(
            "binlog applier: %s: the binary log is not the one the copies "
            "followed; repointing to %s:%llu. Reload every copy: their "
            "contents are not those of this InnoDB",
            foreign.c_str(), to.file.c_str(), to.pos);
      else if (!failed)
        DUCKDB_LOG_WARNING(
            "binlog applier: the binary logs were reset after the applied "
            "position %s:%llu; repointing to %s:%llu. Changes committed "
            "between the applied position and the reset are not in DuckDB: "
            "reload the copies that changed then",
            applied.file.c_str(), applied.pos, to.file.c_str(), to.pos);
    }
    if (!failed) failed = store_applied_position(*con, to, "", err);
  }
  if (!failed && moved && behind->empty())
    *behind = Registry::instance().loaded_before(to);
  std::string start_err;
  if (start(m_stack_size, &start_err)) {
    if (!failed) *err = start_err;
    return true;
  }
  if (!failed)
    DUCKDB_LOG_WARNING(
        "binlog applier repointed to %s:%llu (duckdb_apply_start_position); "
        "loaded tables that may be behind InnoDB: %s",
        to.file.c_str(), to.pos,
        behind->empty() ? "none" : join(*behind).c_str());
  return failed;
}

bool BinlogReader::handle_gap(const std::string &what, const BinlogPos &resume,
                              std::string *err) {
  const std::vector<std::string> behind =
      Registry::instance().loaded_before(resume);
  // No loaded table needs the purged range: nothing is lost.
  if (behind.empty()) {
    DUCKDB_LOG_INFO(
        "binlog applier: %s; no loaded table needs it, continuing at %s",
        what.c_str(), resume.file.c_str());
    return false;
  }
  const std::string msg =
      what + "; loaded tables that may be behind InnoDB: " + join(behind);
  if (!m_gap_first_available) {
    *err = msg +
           ". Reload them and SET GLOBAL duckdb_apply_start_position = "
           "'FIRST'";
    return true;
  }
  DUCKDB_LOG_WARNING(
      "binlog applier: %s. Continuing at %s "
      "(duckdb_apply_gap_action=FIRST_AVAILABLE): reload those tables",
      msg.c_str(), resume.file.c_str());
  return false;
}

BinlogReader &BinlogReader::instance() {
  static BinlogReader reader;
  return reader;
}

void BinlogReader::register_psi() {
#ifdef HAVE_PSI_INTERFACE
  mysql_thread_register("duckdb", reader_thread_info, 1);
#endif
}

void *BinlogReader::thread_main(void *) {
  my_thread_init();
  // For the refresh after DDL (internal SECONDARY_LOAD), at the top of the
  // stack. Without it, a refresh fails and the table is marked stale.
  BinlogReader &reader = BinlogReader::instance();
  reader.m_session_attached = !session_thread_attach();
  if (!reader.m_session_attached)
    DUCKDB_LOG_WARNING(
        "binlog reader: cannot attach to the session service; DDL on loaded "
        "tables will mark them stale instead of refreshing them");
  // A THD of its own for this thread, as the server's background threads
  // have: turning the binary log's JSON into text uses the server's code,
  // which reads current_thd (duckdb_json.cc).
  THD *json_thd = create_internal_thd();
  set_json_thd(json_thd);
  // DWL#11 11c-2: the refresh worker, for the rebuilds after DDL.
  {
    my_thread_attr_t attr;
    if (my_thread_attr_init(&attr) == 0) {
      reader.m_refresh_thread_started =
          my_thread_attr_setstacksize(&attr, reader.m_stack_size) == 0 &&
          my_thread_attr_setdetachstate(&attr, MY_THREAD_CREATE_JOINABLE) ==
              0 &&
          mysql_thread_create(key_thread_duckdb_reader,
                              &reader.m_refresh_thread, &attr,
                              refresh_worker_main, nullptr) == 0;
      my_thread_attr_destroy(&attr);
    }
    if (!reader.m_refresh_thread_started)
      DUCKDB_LOG_WARNING(
          "binlog reader: cannot start the refresh worker; copies changed by "
          "DDL stay 'refreshing' until the next start");
  }
  // DWL#11 11h: the committer. Without it every batch is refused (an
  // error state), never committed out of order.
  {
    std::lock_guard<std::mutex> lk(reader.m_mutex);
    reader.m_stop_committer = false;
    reader.m_inflight_busy = false;
    reader.m_commit_failed = false;
    reader.m_commit_error.clear();
    // DWL#11 11f: nothing read yet (the rows per table keep counting).
    reader.m_filling_tables.clear();
    reader.m_inflight_tables.clear();
  }
  {
    my_thread_attr_t attr;
    if (my_thread_attr_init(&attr) == 0) {
      reader.m_committer_started =
          my_thread_attr_setstacksize(&attr, reader.m_stack_size) == 0 &&
          my_thread_attr_setdetachstate(&attr, MY_THREAD_CREATE_JOINABLE) ==
              0 &&
          mysql_thread_create(key_thread_duckdb_reader,
                              &reader.m_committer_thread, &attr,
                              committer_main, nullptr) == 0;
      my_thread_attr_destroy(&attr);
    }
    if (!reader.m_committer_started) {
      std::lock_guard<std::mutex> lk(reader.m_mutex);
      reader.m_commit_failed = true;
      reader.m_commit_error = "cannot start the committer thread";
    }
  }
  // An exception must not leave the thread: std::terminate would stop mysqld.
  // An open large transaction holds apply_mutex: we roll it back before
  // waiting in error state, or every unload would wait until the stop.
  try {
    reader.loop();
  } catch (const std::exception &e) {
    reader.abandon_large("internal error");
    reader.fail_and_wait(std::string("internal error: ") + e.what());
  } catch (...) {
    reader.abandon_large("internal error");
    reader.fail_and_wait("internal error");
  }
  reader.abandon_large("reader stopped");
  // The committer ends after the batch it holds (flush_on_stop() drained it
  // on a normal stop).
  if (reader.m_committer_started) {
    {
      std::lock_guard<std::mutex> lk(reader.m_mutex);
      reader.m_stop_committer = true;
      reader.m_commit_cv.notify_all();
    }
    my_thread_join(&reader.m_committer_thread, nullptr);
    reader.m_committer_started = false;
  }
  // Stopped (duckdb_enable = OFF, shutdown): the server may purge again.
  reader.release_binlog();
  if (reader.m_refresh_thread_started) {
    {
      std::lock_guard<std::mutex> lk(reader.m_mutex);
      reader.m_refresh_cv.notify_all();
    }
    my_thread_join(&reader.m_refresh_thread, nullptr);
    reader.m_refresh_thread_started = false;
  }
  {
    // What the worker did not run stays 'refreshing' in the lake.
    std::lock_guard<std::mutex> lk(reader.m_mutex);
    reader.m_refresh_queue.clear();
  }
  // The lake cannot close while our connection is open.
  try {
    reader.m_con.reset();
  } catch (...) {
  }
  set_json_thd(nullptr);
  if (json_thd != nullptr) {
    if (current_thd != json_thd) json_thd->store_globals();
    destroy_internal_thd(json_thd);
  }
  // my_thread_end(), after detaching from the service.
  session_thread_end(reader.m_session_attached);
  reader.m_session_attached = false;
  my_thread_exit(nullptr);
  return nullptr;
}

bool BinlogReader::start(size_t stack_size, std::string *err) {
  std::lock_guard<std::mutex> lk(m_mutex);
  if (m_running) return false;
  if (m_binlog_ended) {
    *err = "the binary log is closed (server shutdown)";
    return true;
  }
  // opt_bin_log is the configured setting, known at plugin init. The binary
  // log itself is opened later during startup (after the storage engines), so
  // the reader thread waits for it.
  if (!opt_bin_log) {
    m_state = "idle: binary log disabled";
    return false;
  }
  m_stack_size = stack_size;
  m_committed = BinlogPos();
  m_position = BinlogPos();
  m_read_at = BinlogPos();
  m_stop = false;
  m_state = "waiting for the binary log";
  const std::string expiry = expiry_warning();
  if (!expiry.empty()) DUCKDB_LOG_WARNING("%s", expiry.c_str());

  my_thread_attr_t attr;
  if (my_thread_attr_init(&attr) != 0) {
    *err = "cannot start the DuckDB binlog reader";
    return true;
  }
  const bool failed =
      my_thread_attr_setstacksize(&attr, stack_size) != 0 ||
      my_thread_attr_setdetachstate(&attr, MY_THREAD_CREATE_JOINABLE) != 0 ||
      mysql_thread_create(key_thread_duckdb_reader, &m_thread, &attr,
                          thread_main, nullptr) != 0;
  my_thread_attr_destroy(&attr);
  if (failed) {
    *err = "cannot start the DuckDB binlog reader";
    return true;
  }
  m_running = true;
  return false;
}

void BinlogReader::stop() {
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (!m_running) return;
    m_stop = true;
    m_cv.notify_all();
    m_refresh_cv.notify_all();
    m_commit_cv.notify_all();  // a committer waiting for DuckDB memory
  }
  my_thread_join(&m_thread, nullptr);
  std::lock_guard<std::mutex> lk(m_mutex);
  m_running = false;
  m_state = "stopped";
}

void BinlogReader::binlog_end() {
  m_binlog_ended = true;
  stop();
  std::lock_guard<std::mutex> lk(m_mutex);
  m_state = "stopped: binary log closed";
}

bool BinlogReader::wait_applied(const BinlogPos &pos, THD *thd,
                                bool *not_running, std::string *err,
                                unsigned long long timeout_ms) {
  *not_running = false;
  // The reader commits at once on request, so a long wait means it is far
  // behind.
  const auto limit = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(timeout_ms);
  std::unique_lock<std::mutex> lk(m_mutex);
  // Done when the applied position reaches pos, or when the reader has read
  // past pos and has nothing pending (only binlog headers after its last
  // commit, which do not move the applied position).
  // While a backup's segment is replayed, positions name the source's files:
  // never reached.
  while (m_replaying ||
         (m_applied < pos && !(m_caught_up && !(m_position < pos)))) {
    if (!m_running || m_state.compare(0, 5, "error") == 0 ||
        m_state.compare(0, 4, "idle:") == 0) {
      *not_running = true;
      return false;
    }
    if (thd_killed(thd)) {
      *err = "interrupted while waiting for the binlog applier";
      return true;
    }
    if (std::chrono::steady_clock::now() >= limit) {
      *err = "the binlog applier has not reached the load position " +
             pos.file + ":" + std::to_string(pos.pos) +
             " within " + std::to_string(timeout_ms) +
             " ms (it is at " + m_applied.file + ":" +
             std::to_string(m_applied.pos) + "); try again";
      return true;
    }
    m_flush_requested = true;
    m_cv.notify_all();
    m_cv.wait_for(lk, std::chrono::milliseconds(100));
  }
  return false;
}

void BinlogReader::fail_and_wait(const std::string &err) {
  std::unique_lock<std::mutex> lk(m_mutex);
  m_state = "error: " + err;
  DUCKDB_LOG_ERROR("binlog reader stopped: %s", err.c_str());
  m_cv.wait(lk, [this] { return m_stop.load(); });
}

void BinlogReader::notify_committed(const char *file, my_off_t pos) {
  if (file == nullptr) return;
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_running) return;
  BinlogPos committed{file, pos};
  if (m_committed < committed) {
    // Everything was read and applied: DuckDB is behind from now on.
    if (m_caught_up && !(m_position < m_committed) && m_behind_since == 0)
      m_behind_since = now_micros();
    m_committed = std::move(committed);
    m_cv.notify_one();
  }
}

bool BinlogReader::committed_position(BinlogPos *pos) {
  std::lock_guard<std::mutex> lk(m_mutex);
  if (!m_running || m_committed.empty()) return false;
  *pos = m_committed;
  return true;
}

// Lag: the oldest transaction committed in MySQL and not in DuckDB.
BinlogReader::TableApply BinlogReader::table_apply(const std::string &db,
                                                  const std::string &table,
                                                  bool refreshing) {
  TableApply ta;
  const TableKey key{db, table};
  std::lock_guard<std::mutex> lk(m_mutex);
  if (auto it = m_table_rows.find(key); it != m_table_rows.end())
    ta.applied_rows = it->second;
  // Stopped or in error: unknown here; duckdb_apply_lag_seconds goes on.
  if (!m_running || m_commit_failed || m_state.compare(0, 5, "error") == 0)
    return ta;
  const unsigned long long now = now_micros();
  auto age = [now](unsigned long long since) {
    return since != 0 && now > since
               ? static_cast<double>(now - since) / 1e6
               : 0.0;
  };
  if (refreshing) {
    unsigned long long since = 0;
    if (m_refresh_active.db == db && m_refresh_active.table == table)
      since = m_refresh_active_since;
    for (const RefreshJob &job : m_refresh_queue)
      if (job.table.db == db && job.table.table == table &&
          (since == 0 || (job.since != 0 && job.since < since)))
        since = job.since;
    if (since == 0) return ta;  // queued at the start: the DDL's time is lost
    ta.lag_known = true;
    ta.lag_seconds = age(since);
    return ta;
  }
  ta.lag_known = true;
  unsigned long long oldest = 0;
  for (const auto *tables : {&m_inflight_tables, &m_filling_tables}) {
    if (auto it = tables->find(key);
        it != tables->end() && (oldest == 0 || it->second < oldest))
      oldest = it->second;
  }
  double lag = age(oldest);
  // Where the reader is: inside a pass m_read_at, at its start m_position.
  const BinlogPos &read = m_position < m_read_at ? m_read_at : m_position;
  if (read < m_committed) {
    // Not read yet: its tables are unknown, it counts for every table. The
    // oldest unread transaction committed after the one being read
    // (m_read_time) and after the applier was last caught up.
    const unsigned long long unread =
        m_read_time > m_behind_since ? m_read_time : m_behind_since;
    const double unread_lag = unread != 0 ? age(unread) : lag_locked();
    if (unread_lag > lag) lag = unread_lag;
  }
  ta.lag_seconds = lag;
  return ta;
}

double BinlogReader::lag_locked() const {
  if (m_caught_up && !(m_position < m_committed)) return 0;
  unsigned long long oldest = m_pending_since;
  if (oldest == 0 && m_read_time > m_applied_time) oldest = m_read_time;
  if (oldest == 0) oldest = m_behind_since;
  const unsigned long long now = now_micros();
  if (oldest != 0 && now > oldest)
    return static_cast<double>(now - oldest) / 1e6;
  return 0;
}

BinlogReader::Status BinlogReader::status() {
  std::lock_guard<std::mutex> lk(m_mutex);
  Status s;
  s.state = m_state;
  // The reading position: inside a pass, where reading has got to (the
  // pass start m_position stays behind it until the pass ends).
  s.position = m_position < m_read_at ? m_read_at : m_position;
  s.transactions = m_transactions;
  s.row_events = m_row_events;
  s.rows_decoded = m_rows_decoded;
  s.changes = m_changes;
  s.last_gtid = m_last_gtid;
  s.batches = m_batches;
  s.rows_written = m_rows_written;
  s.large_transactions = m_large_transactions;
  s.pieces = m_pieces;
  s.ddl_refreshes = m_ddl_refreshes;
  s.ddl_in_place = m_ddl_in_place;
  s.ddl_renames = m_ddl_renames;
  s.ddl_failures = m_ddl_failures;
  s.ddl_deferred = m_ddl_deferred;
  s.archived_rows = m_archived_rows;
  s.purge_transactions = m_purge_transactions;
  s.applied = m_applied;
  s.applied_gtid = m_applied_gtid;
  s.lag_seconds = lag_locked();
  s.time_read_us = m_time_read_us;
  s.time_write_us = m_time_write_us;
  s.time_commit_us = m_time_commit_us;
  s.time_refresh_us = m_time_refresh_us;
  s.last_batch = m_last_batch;
  s.batch_scale = m_batch_scale;
  s.batch_byte_closes = m_batch_byte_closes;
  s.time_wait_commit_us = m_time_wait_commit_us;
  s.batch_memory_max = m_batch_memory_max;
  s.out_of_memory_retries = m_out_of_memory_retries;
  s.refresh_queue =
      m_refresh_queue.size() + (m_refresh_active.table.empty() ? 0 : 1);
  if (!m_refresh_active.table.empty())
    s.refreshing = m_refresh_active.db + "." + m_refresh_active.table;
  s.time_refresh_worker_us = m_time_refresh_worker_us;
  auto starts = [this](const char *p) {
    return m_state.compare(0, strlen(p), p) == 0;
  };
  s.state_code = starts("idle:")               ? 6
                 : starts("idle")              ? 0
                 : starts("reading")           ? 1
                 : starts("waiting to commit") ? 2
                 : starts("committing")        ? 3
                 : starts("refreshing")        ? 4
                 : starts("error")             ? 5
                 : starts("waiting for DuckDB memory") ? 7  // DWL#12
                 : starts("restoring backup")  ? 8  // DWL#14
                                               : 6;
  s.memory_used = m_memory_used;
  s.temp_storage = m_temp_storage;
  s.lake_used_bytes = m_lake_used_bytes;
  s.lake_free_bytes = m_lake_free_bytes;
  return s;
}

bool BinlogReader::current_end(BinlogPos *pos, std::string *err) {
  Log_info info;
  if (mysql_bin_log.get_current_log(&info) != 0) {
    *err = "cannot read the current binary log position";
    return true;
  }
  *pos = BinlogPos{binlog_base_name(info.log_file_name), info.pos};
  return false;
}

// Without an applied position (first start), we start at the earliest load
// position among loaded tables, or at the current end of the binary log.
bool BinlogReader::initial_position(BinlogPos *pos, std::string *err) {
  if (current_end(pos, err)) return true;
  BinlogPos earliest;
  if (Registry::instance().earliest_load_position(&earliest) &&
      earliest < *pos)
    *pos = earliest;
  return false;
}

bool BinlogReader::restore_position(const BinlogPos &applied,
                                    RestorePlan *plan, std::string *err) {
  *plan = RestorePlan();
  bool found = false;
  BackupCut cut;
  if (read_backup_cut(*m_con, &found, &cut, err)) return true;
  if (!found) return false;
  const std::vector<std::string> files = binlog_files();
  if (files.empty()) {
    *err = "cannot read the binary log index";
    return true;
  }
  const bool replaying = cut.state == "replaying";
  const std::string dir = segment_dir();
  bool has_segment = false;
  SegmentManifest manifest;
  if (read_segment_manifest(dir, &has_segment, &manifest, err)) return true;
  // Without its segment the copy cannot be placed: a binary log of this
  // server with the name of the copy's position is another file (a restored
  // server numbers its logs again), so we never resume there by name.
  if (!has_segment) {
    *err = "the DuckDB copy is a backup taken at " + cut.position.file + ":" +
           std::to_string(cut.position.pos) +
           " (duckdb_backup_begin), but the lake directory has no binary log "
           "segment (binlog_segment): restore it with the copy, or run "
           "duckdb_backup_end after the InnoDB backup next time";
    return true;
  }
  if (!(manifest.start.file == cut.position.file &&
        manifest.start.pos == cut.position.pos)) {
    *err = "the binary log segment in " + dir + " starts at " +
           manifest.start.file + ":" + std::to_string(manifest.start.pos) +
           ", the DuckDB copy is at " + cut.position.file + ":" +
           std::to_string(cut.position.pos) +
           ": they come from different backups";
    return true;
  }
  plan->dir = dir;
  if (replaying) {
    // A restart during the replay: we go on from the last committed batch.
    if (!in_index(files, cut.restart_file)) {
      *err = "binary log " + cut.restart_file +
             ", where the applier goes on after the backup's replay, is not "
             "in the binary log index";
      return true;
    }
    plan->from = applied;
    plan->stop = cut.stop;
    plan->restart_file = cut.restart_file;
  } else {
    if (!(applied.file == cut.position.file &&
          applied.pos == cut.position.pos)) {
      *err = "the DuckDB copy's applied position " + applied.file + ":" +
             std::to_string(applied.pos) + " is not its backup position " +
             cut.position.file + ":" + std::to_string(cut.position.pos);
      return true;
    }
    // The oldest binary log of this server whose starting set the segment
    // reaches exactly: InnoDB's point (a file XtraBackup copied may already
    // hold some of the backup's last transactions: then the replay stops
    // before them and the applier reads them here).
    std::string last_why;
    for (const std::string &f : files) {
      std::string x;
      std::string read_err;
      if (binlog_gtids_before(binlog_full_path(f), &x, &read_err)) {
        DUCKDB_LOG_WARNING("binlog applier: %s", read_err.c_str());
        continue;
      }
      // Tests: InnoDB's point inside the segment (MTR cannot restore InnoDB
      // at a point between duckdb_backup_begin and duckdb_backup_end).
      DBUG_EXECUTE_IF("duckdb_restore_x_from_file", {
        std::ifstream in(Lake::instance().path() + "/debug_restore_x");
        std::getline(in, x);
      });
      bool matched = false;
      BinlogPos stop;
      std::string why;
      if (match_segment(dir, manifest, x, applied, &matched, &stop, &why, err))
        return true;
      if (matched) {
        plan->from = applied;
        plan->stop = stop;
        plan->restart_file = f;
        break;
      }
      last_why = f + " starts at '" + x + "': " + why;
    }
    if (plan->restart_file.empty()) {
      *err = "the DuckDB copy was backed up at " + cut.position.file + ":" +
             std::to_string(cut.position.pos) +
             " (duckdb_backup_begin), but its binary log segment reaches no "
             "binary log of this server exactly (" +
             last_why +
             "): InnoDB was restored from another backup than the copy. "
             "Restore the copy and the InnoDB backup of the same backup, or "
             "reload the copies (history copies cannot be reloaded)";
      return true;
    }
    // Recorded before anything is applied: a restart resumes the replay
    // instead of reading this server's files of the same names.
    std::lock_guard<std::mutex> guard(Lake::instance().apply_mutex());
    if (m_con->run("UPDATE lake.__mysql.backup_cut SET state = 'replaying', "
                   "stop_file = " +
                       quote_literal(plan->stop.file) +
                       ", stop_pos = " + std::to_string(plan->stop.pos) +
                       ", restart_file = " + quote_literal(plan->restart_file),
                   err))
      return true;
  }
  for (const auto &f : manifest.files)
    if (!(f.first < plan->from.file) && !(plan->stop.file < f.first))
      plan->files.push_back(f.first);
  plan->replay = true;
  DUCKDB_LOG_INFO(
      "binlog applier: restored backup: replaying its binary log segment "
      "from %s:%llu to %s:%llu, then going on at %s",
      plan->from.file.c_str(), plan->from.pos, plan->stop.file.c_str(),
      plan->stop.pos, plan->restart_file.c_str());
  return false;
}

bool BinlogReader::replay_segment(const RestorePlan &plan, std::string *err) {
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_replaying = true;
    m_state = "restoring backup: replaying binary log segment";
    m_reader_thread_id = std::this_thread::get_id();
    m_filling_since = 0;
    m_position = plan.from;
    m_read_at = BinlogPos();
    m_applied = plan.from;
    m_applied_gtid.clear();
    m_batch = Batch();
    m_batch.end = plan.from;
    m_last_commit = std::chrono::steady_clock::now();
  }
  m_segment_dir = plan.dir;
  bool failed = false;
  BinlogPos from = plan.from;
  for (size_t i = 0; i < plan.files.size() && !m_stop; ++i) {
    if (plan.files[i] != from.file) continue;
    BinlogPos reached;
    bool eof = false;
    // read_file() stops at plan.stop in its file and reads other files to
    // their end.
    if (read_file(from, plan.stop, &reached, &eof, err)) {
      failed = true;
      break;
    }
    if (m_stop || from.file == plan.stop.file) break;
    if (!eof || i + 1 >= plan.files.size()) {
      *err = "binary log segment file " + from.file + " ended early";
      failed = true;
      break;
    }
    from = BinlogPos{plan.files[i + 1], 0};
  }
  if (!failed && !m_stop && m_trx.in_pieces) {
    *err = "the binary log segment ends inside transaction " + m_trx.gtid;
    failed = true;
  }
  if (failed) abandon_large("reader error");
  if (!failed && !m_stop) failed = hand_over(err) || drain(err);
  m_segment_dir.clear();
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_replaying = false;
  }
  return failed;
}

bool BinlogReader::finish_restore(const RestorePlan &plan, std::string *err) {
  const BinlogPos restart{plan.restart_file, 0};
  {
    std::lock_guard<std::mutex> guard(Lake::instance().apply_mutex());
    // Load positions of the old log mean nothing in the new one: a later
    // name would make the applier skip the new log's changes.
    if (m_con->execute(
            [&](duckdb_connection c, std::string *e) {
              if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
              if (write_applied_position(c, restart, "", e) ||
                  run_sql(c, "DELETE FROM lake.__mysql.backup_cut", e) ||
                  run_sql(c,
                          "UPDATE lake.__mysql.tables SET load_binlog_file "
                          "= NULL, load_binlog_pos = NULL",
                          e) ||
                  run_sql(c, "COMMIT", e)) {
                std::string ignored;
                run_sql(c, "ROLLBACK", &ignored);
                return true;
              }
              return false;
            },
            err))
      return true;
  }
  Registry::instance().forget_old_log_positions(BinlogPos());
  DUCKDB_LOG_INFO(
      "binlog applier: restored backup: binary log segment replayed up to "
      "%s:%llu; applying from %s (%s can be removed)",
      plan.stop.file.c_str(), plan.stop.pos, plan.restart_file.c_str(),
      plan.dir.c_str());
  return false;
}

void BinlogReader::loop() {
  // We wait until the server has opened (and recovered) the binary log and
  // is operating. The binary log opens inside init_server_components(), but
  // gtid_executed is completed from the binary logs only later
  // (init_gtid_sets()): after a crash, the check of the last applied GTID
  // against gtid_executed (foreign_position()) could see an incomplete set,
  // take our own binary log for a foreign one and stop the applier (found
  // by MTR crash_load, 2026-12-26).
  {
    std::unique_lock<std::mutex> lk(m_mutex);
    while (!m_stop &&
           (!mysql_bin_log.is_open() || !internal_statements_available()))
      m_cv.wait_for(lk, std::chrono::seconds(1));
    if (m_stop) return;
  }
  std::string err;
  BinlogPos start;
  BinlogPos end;
  BinlogPos applied;
  std::string applied_gtid;
  // We resume after the last committed batch; committed transactions are
  // never applied twice and uncommitted ones are read again.
  m_con = Lake::instance().connect(nullptr, &err);
  if (m_con) queue_left_refreshes();
  bool failed_start =
      !m_con || read_applied_position(*m_con, &applied, &applied_gtid, &err) ||
      current_end(&end, &err);
  // DWL#14: a restored backup replays its binary log segment up to InnoDB's
  // point, then goes on in this server's binary log, never in the source's.
  if (!failed_start && !applied.empty()) {
    RestorePlan plan;
    failed_start = restore_position(applied, &plan, &err);
    if (!failed_start && plan.replay) {
      failed_start = replay_segment(plan, &err);
      // Stopped meanwhile: the marker stays 'replaying', the next start
      // resumes from the last committed batch.
      if (!failed_start && m_stop) return;
      if (!failed_start) failed_start = finish_restore(plan, &err);
      if (!failed_start) {
        applied = BinlogPos{plan.restart_file, 0};
        applied_gtid.clear();
      }
    }
  }
  if (!failed_start) {
    if (!applied.empty()) {
      start = applied;
      if (end < start) {
        // The binary logs were reset after our last commit: a gap.
        err = "the applied position " + start.file + ":" +
              std::to_string(start.pos) +
              " is after the end of the binary log (binary logs reset?): "
              "SET GLOBAL duckdb_apply_start_position = 'FIRST', then reload "
              "the copies that changed before the reset";
        failed_start = true;
      }
      std::string why;
      if (!failed_start)
        failed_start = foreign_position(applied, applied_gtid, &why, &err);
      if (!failed_start && !why.empty()) {
        err = why +
              ": the binary log is not the one the copies follow (a CLONE, "
              "InnoDB restored without its copies, or RESET BINARY LOGS AND "
              "GTIDS). Restore the copies that belong to this InnoDB "
              "(duckdb_backup_begin and duckdb_backup_end), or SET GLOBAL "
              "duckdb_apply_start_position = 'FIRST' and reload the copies "
              "(history copies cannot be reloaded)";
        failed_start = true;
      }
    } else {
      failed_start = initial_position(&start, &err);
    }
  }
  // The start file may have been purged while we were stopped.
  bool resumed_after_gap = false;
  if (!failed_start) {
    const std::vector<std::string> files = binlog_files();
    std::string after;
    if (files.empty()) {
      err = "cannot read the binary log index";
      failed_start = true;
    } else if (!in_index(files, start.file) &&
               file_after(files, start.file, &after)) {
      const BinlogPos resume{after, 0};
      failed_start = handle_gap("binary log " + start.file +
                                    " was purged before it was read",
                                resume, &err);
      if (!failed_start) {
        start = resume;
        resumed_after_gap = true;
      }
    }
  }

  if (!failed_start) protect_binlog(start.file);
  std::unique_lock<std::mutex> lk(m_mutex);
  if (failed_start) {
    m_state = "error: " + err;
    DUCKDB_LOG_ERROR("binlog reader: %s", err.c_str());
    m_cv.wait(lk, [this] { return m_stop.load(); });
    return;
  }
  m_reader_thread_id = std::this_thread::get_id();
  m_filling_since = 0;
  m_position = start;
  m_read_at = BinlogPos();
  m_applied = applied;
  m_applied_gtid = applied_gtid;
  m_batch = Batch();
  m_batch.end = start;
  m_batch.last_gtid = applied_gtid;
  // After a gap we record the new start, so we never look for the purged
  // files again.
  m_batch.pending = resumed_after_gap;
  m_last_commit = std::chrono::steady_clock::now();
  // The current end of the binary log counts as committed: at server startup
  // crash recovery has committed every transaction in it. At a runtime start
  // (duckdb_enable, duckdb_apply_start_position) a transaction between its
  // binary log sync and its InnoDB commit at that moment can be read before
  // InnoDB shows it (DWL-04, known limitation); later reads wait for
  // after_commit.
  if (m_committed < end) m_committed = end;
  DUCKDB_LOG_INFO("binlog reader started at %s:%llu (%s)", start.file.c_str(),
                  start.pos,
                  applied.empty() ? "no applied position yet"
                                  : "applied position");

  while (!m_stop) {
    if (m_commit_failed) {
      // DWL#11 11h: the committer failed on the batch it was given.
      m_state = "error: " + m_commit_error;
      DUCKDB_LOG_ERROR("binlog applier stopped: %s", m_commit_error.c_str());
      m_cv.wait(lk, [this] { return m_stop.load(); });
      return;
    }
    if (!(m_position < m_committed)) {
      // Nothing new to read: caught up, the configured batch limits again
      // (DWL#11 11b).
      m_batch_scale = 1;
      // We commit the pending batch when it is due.
      if (m_batch.pending) {
        const auto deadline = batch_deadline();
        // wait_applied() asks for the pending batch now.
        if (!m_flush_requested &&
            std::chrono::steady_clock::now() < deadline) {
          // Read, not yet committed ("idle" means everything is committed).
          m_state = "waiting to commit";
          m_cv.wait_until(lk, deadline);
          continue;
        }
        m_state = "committing";
        m_flush_requested = false;
        lk.unlock();
        const bool failed = hand_over(&err);
        lk.lock();
        if (failed) {
          m_state = "error: " + err;
          DUCKDB_LOG_ERROR("binlog applier stopped: %s", err.c_str());
          m_cv.wait(lk, [this] { return m_stop.load(); });
          return;
        }
        continue;
      }
      // DWL#11 11h: "idle" means everything read is committed, the batch in
      // flight too. The committer wakes us when it is done.
      if (m_inflight_busy) {
        m_state = "committing";
        m_cv.wait(lk, [this] {
          return !m_inflight_busy || m_stop.load() ||
                 m_position < m_committed;
        });
        continue;
      }
      m_state = "idle";
      // Everything read is committed: wait_applied() may stop waiting.
      m_caught_up = true;
      m_behind_since = 0;
      m_cv.notify_all();
      // The DuckDB memory sample for monitoring, also while idle: outside
      // m_mutex, then everything is checked again.
      if (std::chrono::steady_clock::now() - m_memory_sampled >=
          std::chrono::seconds(5)) {
        lk.unlock();
        sample_memory();
        lk.lock();
        continue;
      }
      // DWL#8: undo windows that ended become final, only while idle and
      // about once an hour (outside m_mutex: it writes DuckDB).
      if (history_expire_due_now()) {
        lk.unlock();
        history_expire_due();
        lk.lock();
        continue;
      }
      m_cv.wait_for(lk, std::chrono::seconds(5));
      continue;
    }
    m_state = "reading";
    m_caught_up = false;
    const BinlogPos from = m_position;
    const BinlogPos end = m_committed;
    lk.unlock();

    BinlogPos reached = from;
    bool eof = false;
    bool gap = false;
    std::string next;
    BinlogPos resume;
    // Reading time: the pass minus what the reader spent on anything else
    // (pieces, its own refreshes, waiting for the committer: DWL#11 11h);
    // each batch handed over inside the pass adds what was read up to it.
    {
      std::lock_guard<std::mutex> g(m_mutex);
      m_in_pass = true;
      m_read_mark = std::chrono::steady_clock::now();
      m_inner_mark = m_reader_busy_us;
    }
    bool failed = read_file(from, end, &reached, &eof, &err);
    {
      std::lock_guard<std::mutex> g(m_mutex);
      fold_read_time_locked();
      m_in_pass = false;
    }
    if (failed) {
      // Purged before (or while) we read it?
      const std::vector<std::string> files = binlog_files();
      std::string after;
      if (!files.empty() && !in_index(files, from.file) &&
          file_after(files, from.file, &after)) {
        gap = true;
        resume = BinlogPos{after, 0};
        failed = handle_gap("binary log " + from.file +
                                " was purged before it was read",
                            resume, &err);
      }
    } else if (eof) {
      failed = next_file(from.file, &next, &gap, &err);
      if (!failed && gap) {
        resume = BinlogPos{next, 0};
        failed = handle_gap("binary logs between " + from.file + " and " +
                                next + " were purged before they were read",
                            resume, &err);
      }
    }
    // DWL#12 step 6b: a large transaction that ran DuckDB out of memory is
    // read again instead of stopping the applier, as a batch commit is
    // retried (step 3). A failed piece or COMMIT has already closed the
    // DuckDB transaction: we test the transaction, not m_large.open().
    const bool large_oom =
        failed && m_trx.in_pieces && is_out_of_memory_error(err);
    const std::string large_gtid = m_trx.gtid;
    // A large transaction cut by an error or a gap is never complete: we roll
    // back what it wrote (outside m_mutex: it runs DuckDB).
    if (failed || gap) abandon_large(failed ? "reader error" : "binlog gap");

    lk.lock();
    if (large_oom && !m_stop) {
      // Its pieces are rolled back and the batch before it was committed
      // first: the applied position is its start, so nothing is applied
      // twice. We wait (1, 2, 4, 8, 16, then every 30 s) and read it again.
      const unsigned attempt = ++m_large_oom_attempt;
      const unsigned wait_s = attempt <= 5 ? 1U << (attempt - 1) : 30;
      const std::string first = err.substr(0, err.find('\n'));
      m_out_of_memory_retries++;
      m_state = "waiting for DuckDB memory (retry " + std::to_string(attempt) +
                " in " + std::to_string(wait_s) + " s): large transaction " +
                large_gtid + ": " + first;
      DUCKDB_LOG_WARNING(
          "binlog applier: DuckDB out of memory applying the large transaction "
          "%s (duckdb_memory_limit %llu MB): retry %u in %u s: %s",
          large_gtid.c_str(), memory_limit_bytes() >> 20, attempt, wait_s,
          first.c_str());
      m_cv.wait_for(lk, std::chrono::seconds(wait_s),
                    [this] { return m_stop.load(); });
      m_trx = Trx();
      m_table_map.clear();
      m_table_info.clear();
      m_position = m_applied;
      m_batch = Batch();
      m_batch.end = m_applied;
      continue;
    }
    if (failed) {
      m_state = "error: " + err;
      DUCKDB_LOG_ERROR("binlog reader stopped: %s", err.c_str());
      m_cv.wait(lk, [this] { return m_stop.load(); });
      return;
    }
    if (gap) {
      // A transaction cut by the gap is incomplete: we drop it.
      m_trx = Trx();
      m_table_map.clear();
      m_table_info.clear();
      m_position = resume;
      m_batch.end = resume;
      m_batch.pending = true;
    } else {
      m_position = eof ? BinlogPos{next, 0} : reached;
    }
  }
  lk.unlock();
  flush_on_stop();
}

// We read one file from `from`. In the active file we stop at the committed
// position; an older file is read to its end (*eof = true).
bool BinlogReader::read_file(const BinlogPos &from, const BinlogPos &end,
                             BinlogPos *reached, bool *eof, std::string *err) {
  Binlog_file_reader reader(true /* verify checksums */);
  // DWL#14: a backup's segment is read from its own directory.
  const std::string path = m_segment_dir.empty()
                               ? binlog_full_path(from.file)
                               : m_segment_dir + "/" + from.file;
  if (reader.open(path.c_str(), from.pos)) {
    *err = "cannot open binary log " + path + ": " + reader.get_error_str();
    return true;
  }
  const bool active = from.file == end.file;
  while (!m_stop) {
    if (active && reader.position() >= end.pos) break;
    unsigned char *data = nullptr;
    unsigned int length = 0;
    if (reader.read_event_data(&data, &length)) {
      if (!active && reader.get_error_type() == Binlog_read_error::READ_EOF) {
        *eof = true;
        break;
      }
      *err = "cannot read binary log " + from.file + ": " +
             reader.get_error_str();
      return true;
    }
    const BinlogPos at{from.file, reader.position()};
    // A Format_description_event defines how the following events are encoded
    // (checksums in particular). read_event_data() does not record it, and
    // open() reads it only when it starts after it (sql/binlog_reader.h), so
    // we record it ourselves.
    if (data[EVENT_TYPE_OFFSET] == bev::FORMAT_DESCRIPTION_EVENT) {
      bev::Format_description_event fde(reinterpret_cast<const char *>(data),
                                        &reader.format_description_event());
      const bool valid = fde.header()->get_is_valid();
      if (valid) reader.set_format_description_event(fde);
      reader.allocator()->deallocate(data);
      if (!valid) return invalid_event("Format_description", at, err);
      continue;
    }
    const bool failed =
        handle_event(data, at, reader.format_description_event(), err);
    reader.allocator()->deallocate(data);
    if (failed) return true;
  }
  *reached = BinlogPos{from.file, reader.position()};
  return false;
}

// We read `file` to its end, so its own purge loses nothing; a gap is a
// missing sequence number before the next file in the index.
bool BinlogReader::next_file(const std::string &file, std::string *next,
                             bool *gap, std::string *err) {
  const std::vector<std::string> files = binlog_files();
  if (files.empty()) {
    *err = "cannot read the binary log index";
    return true;
  }
  if (!file_after(files, file, next)) {
    *err = "no binary log after " + file + " in the binary log index";
    return true;
  }
  *gap = binlog_sequence(*next) != binlog_sequence(file) + 1;
  return false;
}

bool BinlogReader::handle_event(const unsigned char *data, const BinlogPos &at,
                                const bev::Format_description_event &fde,
                                std::string *err) {
  const char *buf = reinterpret_cast<const char *>(data);
  // Without the file's format description we would decode the checksum as
  // event data (and the event library asserts on it in debug builds).
  if (fde.footer()->checksum_alg == bev::BINLOG_CHECKSUM_ALG_UNDEF) {
    *err = "format description of " + at.file +
           " not read before its events";
    return true;
  }
  switch (static_cast<bev::Log_event_type>(data[EVENT_TYPE_OFFSET])) {
    case bev::GTID_LOG_EVENT:
    case bev::GTID_TAGGED_LOG_EVENT: {
      bev::Gtid_event ev(buf, &fde);
      if (!ev.header()->get_is_valid()) return invalid_event("GTID", at, err);
      // A large transaction must end (XID, COMMIT or ROLLBACK) before the
      // next one starts; otherwise its pieces would be committed with no end.
      if (m_large.open()) {
        *err = "transaction " + m_trx.gtid + " has no end event before " +
               at.file + ":" + std::to_string(at.pos);
        return true;
      }
      const auto tsid = ev.get_tsid();
      m_trx = Trx();
      m_trx.gtid = tsid.to_string() + ":" + std::to_string(ev.get_gno());
      m_trx.tag = tsid.get_tag().to_string();
      // A purge transaction (DWL#5) carries the fixed tag; the tag belongs
      // to this transaction only (gtid_next is a session variable).
      m_trx.purge = m_trx.tag == kAvoidPurgeTag;
      m_trx.commit_time = ev.original_commit_timestamp;
      // 0 would mean "not archived": we never use it as an archive time.
      if (m_trx.commit_time == 0) m_trx.commit_time = now_micros();
      // The commit on this server (on a replica: when the replica committed
      // it), for the lag in seconds.
      m_trx.local_time = ev.immediate_commit_timestamp != 0
                             ? ev.immediate_commit_timestamp
                             : m_trx.commit_time;
      {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_read_time = m_trx.local_time;
      }
      m_table_map.clear();
      m_table_info.clear();
      return false;
    }
    case bev::TABLE_MAP_EVENT: {
      bev::Table_map_event ev(buf, &fde);
      if (!ev.header()->get_is_valid())
        return invalid_event("Table_map", at, err);
      m_table_map[ev.m_table_id.id()] = {ev.m_dbnam, ev.m_tblnam};
      // Replicated history requests (DWL#8 phase 4) are rows of this InnoDB
      // table, which has no copy.
      const bool requests =
          ev.m_dbnam == kRequestsDb && ev.m_tblnam == kRequestsTable;
      // A copy: an unload may remove the registry entry at any time.
      TableState state;
      if (!requests &&
          (!Registry::instance().snapshot(ev.m_dbnam, ev.m_tblnam, &state) ||
           !state.usable()))
        return false;
      std::shared_ptr<const TableInfo> info;
      if (cached_table_info(ev, &info, err)) {
        *err = ev.m_dbnam + "." + ev.m_tblnam + ": " + *err;
        return true;
      }
      m_table_info[ev.m_table_id.id()] = std::move(info);
      return false;
    }
    case bev::WRITE_ROWS_EVENT:
    case bev::UPDATE_ROWS_EVENT:
    case bev::DELETE_ROWS_EVENT:
    case bev::PARTIAL_UPDATE_ROWS_EVENT: {
      return handle_rows(buf, fde, at, err);
    }
    case bev::XID_EVENT:
      return end_transaction(true, at, err);
    case bev::QUERY_EVENT: {
      bev::Query_event ev(buf, &fde, bev::QUERY_EVENT);
      if (!ev.header()->get_is_valid()) return invalid_event("Query", at, err);
      const std::string query(ev.query, ev.q_len);
      if (query == "BEGIN") return false;
      // A savepoint is logged inside its transaction; it does not end it. The
      // server logs ROLLBACK TO SAVEPOINT only for non-transactional changes,
      // which loaded (InnoDB) tables never have.
      if (query.compare(0, 9, "SAVEPOINT") == 0 ||
          query.compare(0, 11, "ROLLBACK TO") == 0)
        return false;
      if (query != "COMMIT" && query != "ROLLBACK") {
        // DDL on loaded tables: the copies are renamed or refreshed here, in
        // binlog order (DWL#4 step 4d).
        const std::string db =
            ev.db != nullptr ? std::string(ev.db, ev.db_len) : std::string();
        const DdlStatement ddl =
            parse_ddl(query, db, lower_case_table_names != 0);
        if (!ddl.empty() && handle_ddl(ddl, at, err)) return true;
        if (ddl.empty()) {
          // DML logged as text (binlog_format STATEMENT or MIXED in the
          // writing session; the guard refuses it on this server, a source
          // may still send it): the change cannot be applied, so a copy it
          // writes becomes stale. It belongs to its transaction: the
          // transaction goes on (2026-11-26, external review).
          const std::vector<TableName> targets =
              parse_dml_targets(query, db, lower_case_table_names != 0);
          if (!targets.empty()) {
            for (const TableName &t : targets) {
              TableState state;
              if (Registry::instance().snapshot(t.db, t.table, &state))
                ddl_failed(*m_con, t,
                           "a change logged as a statement (binlog_format = "
                           "STATEMENT or MIXED in the writing session, GTID " +
                               m_trx.gtid +
                               "): only row events can be applied; write to "
                               "tables with a DuckDB copy with binlog_format "
                               "= ROW");
            }
            return false;
          }
        }
      }
      // COMMIT ends a transaction on non-XID engines; ROLLBACK discards it; a
      // DDL statement is a transaction of its own.
      return end_transaction(query != "ROLLBACK", at, err);
    }
    case bev::XA_PREPARE_LOG_EVENT:
      // The changes of an XA transaction are committed later by XA COMMIT, in
      // another binlog transaction. Not supported yet: we stop rather than
      // lose them.
      if (m_trx.relevant) {
        *err = "XA transaction " + m_trx.gtid +
               " changes loaded tables: XA is not supported yet";
        return true;
      }
      m_trx = Trx();
      return false;
    case bev::TRANSACTION_PAYLOAD_EVENT:
      return handle_payload(buf, fde, at, err);
    default:
      return false;
  }
}

// Builds the column description of a loaded table from its Table_map event.
// binlog_row_metadata=FULL gives column names, signedness, charsets and the
// primary key.
bool BinlogReader::cached_table_info(const bev::Table_map_event &ev,
                                     std::shared_ptr<const TableInfo> *info,
                                     std::string *err) {
  std::string signature;
  signature.reserve(ev.m_dbnam.size() + ev.m_tblnam.size() + 2 +
                    sizeof(ev.m_colcnt) + ev.m_colcnt +
                    ev.m_field_metadata_size + ev.m_optional_metadata_len);
  signature.append(ev.m_dbnam).push_back('\0');
  signature.append(ev.m_tblnam).push_back('\0');
  signature.append(reinterpret_cast<const char *>(&ev.m_colcnt),
                   sizeof(ev.m_colcnt));
  signature.append(reinterpret_cast<const char *>(ev.m_coltype), ev.m_colcnt);
  signature.append(reinterpret_cast<const char *>(ev.m_field_metadata),
                   ev.m_field_metadata_size);
  signature.append(reinterpret_cast<const char *>(ev.m_optional_metadata),
                   ev.m_optional_metadata_len);
  CachedTableMap &cached = m_table_cache[ev.m_table_id.id()];
  if (cached.info == nullptr || cached.signature != signature) {
    auto decoded = std::make_shared<TableInfo>();
    if (table_info(ev, decoded.get(), err)) {
      m_table_cache.erase(ev.m_table_id.id());
      return true;
    }
    // Table ids change with every DDL and table cache eviction: the cache
    // is bounded by starting over.
    if (m_table_cache.size() > 4096) {
      m_table_cache.clear();
      CachedTableMap &fresh = m_table_cache[ev.m_table_id.id()];
      fresh.signature = std::move(signature);
      fresh.info = std::move(decoded);
      *info = fresh.info;
      return false;
    }
    cached.signature = std::move(signature);
    cached.info = std::move(decoded);
  }
  *info = cached.info;
  return false;
}

bool BinlogReader::table_info(const bev::Table_map_event &ev, TableInfo *info,
                              std::string *err) {
  info->db = ev.m_dbnam;
  info->table = ev.m_tblnam;
  bev::Table_map_event::Optional_metadata_fields opt(
      ev.m_optional_metadata, ev.m_optional_metadata_len);
  if (!opt.is_valid || opt.m_column_name.size() != ev.m_colcnt) {
    *err = "column names missing from the binary log (binlog_row_metadata="
           "FULL is required)";
    return true;
  }
  auto charset_of = [&opt](size_t index) -> unsigned int {
    if (!opt.m_column_charset.empty())
      return index < opt.m_column_charset.size() ? opt.m_column_charset[index]
                                                 : 0;
    for (const auto &pair : opt.m_default_charset.charset_pairs)
      if (pair.first == index) return pair.second;
    return opt.m_default_charset.default_charset;
  };
  auto enum_set_charset_of = [&opt](size_t index) -> unsigned int {
    if (!opt.m_enum_and_set_column_charset.empty())
      return index < opt.m_enum_and_set_column_charset.size()
                 ? opt.m_enum_and_set_column_charset[index]
                 : 0;
    for (const auto &pair : opt.m_enum_and_set_default_charset.charset_pairs)
      if (pair.first == index) return pair.second;
    return opt.m_enum_and_set_default_charset.default_charset;
  };

  const unsigned char *meta = ev.m_field_metadata;
  const unsigned char *meta_end = meta + ev.m_field_metadata_size;
  size_t numeric = 0;
  size_t character = 0;
  size_t enum_set = 0, enums = 0, sets = 0;
  for (unsigned long i = 0; i < ev.m_colcnt; i++) {
    ColumnInfo c;
    c.name = opt.m_column_name[i];
    c.type = ev.m_coltype[i];
    if (read_column_metadata(c.type, &meta, meta_end, &c.metadata, err)) {
      *err = "column " + c.name + ": " + *err;
      return true;
    }
    if (type_has_signedness(c.type)) {
      c.is_unsigned =
          numeric < opt.m_signedness.size() && opt.m_signedness[numeric];
      numeric++;
    }
    if (type_is_character(c.type, c.metadata)) c.charset = charset_of(character++);
    if (c.type == MYSQL_TYPE_STRING) {
      unsigned int real_type, length;
      decode_string_metadata(c.metadata, &real_type, &length);
      if (real_type == MYSQL_TYPE_ENUM || real_type == MYSQL_TYPE_SET) {
        // Elements and charset of ENUM / SET columns, counted among ENUM and
        // SET columns in column order.
        const bool is_enum = real_type == MYSQL_TYPE_ENUM;
        const auto &lists =
            is_enum ? opt.m_enum_str_value : opt.m_set_str_value;
        size_t &next = is_enum ? enums : sets;
        if (next >= lists.size()) {
          *err = "column " + c.name +
                 ": ENUM/SET values missing from the binary log "
                 "(binlog_row_metadata=FULL is required)";
          return true;
        }
        c.enum_set = real_type;
        c.elements = lists[next++];
        c.charset = enum_set_charset_of(enum_set++);
      }
    }
    info->columns.push_back(std::move(c));
  }
  for (const auto &pk : opt.m_primary_key) info->primary_key.push_back(pk.first);
  if (info->primary_key.empty()) {
    *err = "primary key missing from the binary log metadata";
    return true;
  }
  return false;
}

bool BinlogReader::handle_rows(const char *buf,
                               const bev::Format_description_event &fde,
                               const BinlogPos &at, std::string *err) {
  RowsEventHeader ev(buf, &fde);
  if (!ev.header()->get_is_valid()) return invalid_event("rows", at, err);
  const auto info_it = m_table_info.find(ev.table_id());
  if (info_it == m_table_info.end()) return false;  // not a loaded table
  const TableInfo &info = *info_it->second;
  if (info.db == kRequestsDb && info.table == kRequestsTable) {
    // A replicated history request: applied when its transaction ends. Only
    // new rows are requests (deleting old ones is housekeeping).
    if (ev.type() != bev::WRITE_ROWS_EVENT) return false;
    const std::vector<uint8_t> &data = ev.rows();
    const unsigned char *pos = data.data();
    const unsigned char *end = pos + (data.empty() ? 0 : data.size() - 1);
    Row row;
    while (pos < end) {
      if (decode_row(info, ev.after_columns(), &pos, end, &row, err) ||
          request_row(info, row, err)) {
        *err = std::string(kRequestsDb) + "." + kRequestsTable + ": " + *err;
        return true;
      }
    }
    return false;
  }
  // A copy: an unload may remove the registry entry at any time.
  TableState state;
  if (!Registry::instance().snapshot(info.db, info.table, &state) ||
      !state.usable())
    return false;
  // Changes up to the load position are already in the loaded copy.
  if (!state.load_position.empty() && !(state.load_position < at))
    return false;

  if (ev.type() == bev::PARTIAL_UPDATE_ROWS_EVENT) {
    // Only the changed part of a JSON value (binlog_row_value_options =
    // PARTIAL_JSON in the writing session): the copy cannot rebuild the
    // value. That copy becomes stale (as after a failed refresh); the
    // applier goes on with the other tables.
    ddl_failed(*m_con, TableName{info.db, info.table},
               "partial JSON update in the binary log "
               "(binlog_row_value_options = PARTIAL_JSON); keep "
               "binlog_row_value_options empty for tables with a DuckDB copy");
    return false;
  }
  // Every column in each row image: a partial image (binlog_row_image =
  // MINIMAL or NOBLOB in the writing session) leaves the other columns
  // unknown, and applying it would set them to NULL. That copy becomes
  // stale instead (2026-11-26, external review).
  {
    const size_t ncols = info.columns.size();
    auto complete = [&](const std::vector<uint8_t> &bits) {
      for (size_t i = 0; i < ncols; i++)
        if (i / 8 >= bits.size() || ((bits[i / 8] >> (i % 8)) & 1) == 0)
          return false;
      return true;
    };
    const bool needs_before = ev.type() != bev::WRITE_ROWS_EVENT;
    const bool needs_after = ev.type() != bev::DELETE_ROWS_EVENT;
    if ((needs_before && !complete(ev.before_columns())) ||
        (needs_after && !complete(ev.after_columns()))) {
      ddl_failed(*m_con, TableName{info.db, info.table},
                 "partial row image in the binary log (binlog_row_image = "
                 "MINIMAL or NOBLOB in the writing session, GTID " +
                     m_trx.gtid +
                     "); write to tables with a DuckDB copy with "
                     "binlog_row_image = FULL");
      return false;
    }
  }
  const TableKey key{info.db, info.table};
  auto changes_it = m_trx.changes.find(key);
  if (changes_it == m_trx.changes.end())
    changes_it = m_trx.changes
                     .emplace(key, BatchTable(info_it->second,
                                              state.retain_history,
                                              state.load_position))
                     .first;
  TableChanges &changes = changes_it->second.changes;

  const std::vector<uint8_t> &data = ev.rows();
  const unsigned char *pos = data.data();
  // The event library appends one zero byte after the row data
  // (libs/mysql/binlog/event/rows_event.cpp), which is not part of any row.
  const unsigned char *end = pos + (data.empty() ? 0 : data.size() - 1);
  Row before;
  Row after;
  unsigned long long decoded = 0;
  while (pos < end) {
    bool failed = false;
    switch (ev.type()) {
      // DWL#12 step 6: each row's size counted before it is moved.
      case bev::WRITE_ROWS_EVENT:
        failed = decode_row(info, ev.after_columns(), &pos, end, &after, err);
        if (!failed) {
          m_trx.bytes += kChangeMemory + row_memory(after);
          failed = changes.insert(std::move(after), err);
        }
        break;
      case bev::DELETE_ROWS_EVENT:
        failed = decode_row(info, ev.before_columns(), &pos, end, &before, err);
        if (!failed) {
          m_trx.bytes += kChangeMemory + row_memory(before);
          changes.remove(before, m_trx.purge, m_trx.commit_time);
        }
        break;
      case bev::UPDATE_ROWS_EVENT:
        failed =
            decode_row(info, ev.before_columns(), &pos, end, &before, err) ||
            decode_row(info, ev.after_columns(), &pos, end, &after, err);
        if (!failed) {
          m_trx.bytes +=
              kChangeMemory + row_memory(before) + row_memory(after);
          failed = changes.update(before, std::move(after), err);
        }
        break;
      default:
        *err = "unexpected rows event type";
        failed = true;
        break;
    }
    if (failed) {
      *err = info.db + "." + info.table + ": " + *err;
      return true;
    }
    decoded++;
  }
  m_trx.relevant = true;
  m_trx.rows += decoded;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_row_events++;
    m_rows_decoded += decoded;
  }
  // A transaction larger than a batch is written in pieces of that size, so
  // memory stays bounded (4c-2). We check after whole rows events. Since
  // DWL#12 step 6 a piece also closes at duckdb_apply_batch_max_bytes.
  const unsigned long long max_bytes = m_batch_max_bytes;
  if (m_trx.rows >= m_batch_max_rows) return write_piece(err);
  // The count at decode never subtracts rows a later change of the same key
  // replaced: past the cap we count again exactly (walking the changes) and
  // write a piece within 10% of the cap, so the walk runs a few times per
  // piece, not after every rows event.
  if (max_bytes != 0 && m_trx.bytes >= max_bytes) {
    m_trx.bytes = changes_memory(m_trx.changes);
    if (m_trx.bytes >= max_bytes - max_bytes / 10) {
      {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_batch_byte_closes++;
      }
      return write_piece(err);
    }
  }
  return false;
}

namespace {

std::string mysql_ident(const std::string &name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += '`';
    out += c;
  }
  return out + "`";
}

}  // namespace

// A DDL statement on loaded tables (DWL#4 step 4d). The server allows it
// (HTON_SECONDARY_ENGINE_SUPPORTS_DDL), locally or from replication; we bring
// the copies in line here, in binlog order: renames first, then a refresh of
// each changed table from InnoDB. The changes before the statement are
// committed first, to the copies as they were. A failure marks the table
// stale and the reader goes on: a DDL never stops the applier.
bool BinlogReader::handle_ddl(const DdlStatement &ddl, const BinlogPos &at,
                              std::string *err) {
  // A refresh of one of these tables still queued or running (DWL#11
  // 11c-2) ends first: the statement applies to the copy it builds.
  {
    std::vector<TableName> tables;
    for (const auto &[from, to] : ddl.renames) {
      tables.push_back(from);
      tables.push_back(to);
    }
    for (const TableName &t : ddl.refresh) tables.push_back(t);
    for (const TableName &t : ddl.attribute_only) tables.push_back(t);
    wait_refreshes(tables);
  }
  // A copy loaded (or refreshed) after this statement already has its effect.
  auto concerned = [&at](const TableName &t) {
    TableState state;
    return Registry::instance().snapshot(t.db, t.table, &state) &&
           (state.load_position.empty() || state.load_position < at);
  };
  // A stale copy is detached: a DDL renames it with its table, but never
  // refreshes it. It comes back only through an explicit SECONDARY_LOAD,
  // which checks the structure (DWL#3 step 3b).
  auto to_refresh = [&concerned](const TableName &t) {
    TableState state;
    return concerned(t) &&
           Registry::instance().snapshot(t.db, t.table, &state) &&
           !state.stale;
  };
  bool any = false;
  for (const auto &[from, to] : ddl.renames) any = any || concerned(from);
  for (const TableName &t : ddl.refresh) any = any || to_refresh(t);
  for (const TableName &t : ddl.attribute_only) any = any || to_refresh(t);
  if (!any) return false;
  if (commit_pending(err)) return true;

  for (const auto &[from, to] : ddl.renames) {
    if (!concerned(from)) continue;
    TableState before;
    Registry::instance().snapshot(from.db, from.table, &before);
    std::string e;
    if (rename_in_lake(*m_con, from.db, from.table, to.db, to.table, &e)) {
      ddl_failed(*m_con, from, "rename to " + to.db + "." + to.table + " failed: " + e);
      continue;
    }
    DUCKDB_LOG_INFO("binlog applier: DuckDB copy of %s.%s renamed to %s.%s",
                    from.db.c_str(), from.table.c_str(), to.db.c_str(),
                    to.table.c_str());
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_ddl_renames++;
    }
    // The rename a deferred refresh was waiting for: the table exists again,
    // under its new name. (Its new load position then skips any refresh of
    // the same name later in this statement.)
    if (before.refresh_pending) refresh_copy(to, ColumnRenames(), at);
  }
  for (const TableName &t : ddl.refresh) {
    // After a rename the target name is in the registry, with the old load
    // position: it is refreshed too.
    if (to_refresh(t))
      refresh_copy(t, ddl.column_renames, at, false,
                   ddl.in_place_candidate ? &ddl.column_ops : nullptr,
                   std::find(ddl.removes_rows.begin(), ddl.removes_rows.end(),
                             t) != ddl.removes_rows.end());
  }
  // SECONDARY_ENGINE_ATTRIBUTE alone (DWL#8): the load applies a
  // history_undo_days change as metadata, a retain_history change as a
  // refresh.
  for (const TableName &t : ddl.attribute_only)
    if (to_refresh(t)) refresh_copy(t, ColumnRenames(), at, true);
  std::lock_guard<std::mutex> lk(m_mutex);
  m_state = "reading";
  return false;
}

// Brings the copy of t in line with a DDL. Changes in place (DWL#11 11d) and
// attribute updates run here, on the reader: they are short. A rebuild from
// InnoDB goes to the refresh worker (DWL#11 11c-2) and the reader goes on with
// the other tables: the table is marked 'refreshing' first (durable, so a
// restart runs the refresh again), which makes the reader skip its row
// events. That loses nothing: the internal SECONDARY_LOAD holds
// MDL_SHARED_NO_WRITE from before its position P until its registry write,
// so every change to the table is either before P (in the load) or after the
// registry knows P (applied as usual).
void BinlogReader::refresh_copy(const TableName &t,
                                const ColumnRenames &ddl_renames,
                                const BinlogPos &at, bool attribute_only,
                                const ColumnOps *in_place_ops,
                                bool removes_rows) {
  TableState state;
  if (!Registry::instance().snapshot(t.db, t.table, &state)) return;
  // Where the copy stopped being applied (DWL#11 11c-1): this statement, or
  // the first DDL of a refresh that waited for a RENAME (with the names the
  // table had since). A history copy keeps the rows purged after it.
  RefreshFrom from;
  if (state.refresh_pending) from = decode_refresh_from(state.pending_from);
  // The same statement again (read again after a restart, its refresh
  // recorded before the crash): its renames are already in the pending ones.
  const bool same_statement = state.refresh_pending && !from.empty() &&
                              from.file == at.file && from.pos == at.pos;
  // A refresh still waiting adds this statement's renames to its own.
  const ColumnRenames renames =
      !state.refresh_pending ? ddl_renames
      : same_statement
          ? decode_renames(state.pending_renames)
          : compose_renames(decode_renames(state.pending_renames), ddl_renames);
  if (from.empty()) {
    from.file = at.file;
    from.pos = at.pos;
    from.names = {t};
    // DWL#17 17a: whether this statement removed rows, and its tag: the
    // refresh reads only the statements after it from the binary log.
    from.first_removes = removes_rows;
    from.first_tagged = removes_rows && m_trx.purge;
    from.first_time = removes_rows ? m_trx.commit_time : 0;
  }
  const bool in_place = in_place_ops != nullptr && !state.refresh_pending;
  if (attribute_only) {
    run_refresh(*m_con, m_session_attached, t, renames, from, true, nullptr,
                false);
    return;
  }
  // A change in place, if the copy allows it; otherwise a rebuild, queued.
  if (in_place && !run_refresh(*m_con, m_session_attached, t, renames, from,
                               false, in_place_ops, false))
    return;
  std::string e;
  if (mark_refresh_pending_in_lake(*m_con, t.db, t.table, renames, from, &e,
                                   true)) {
    ddl_failed(*m_con, t, "cannot record the refresh after DDL: " + e);
    return;
  }
  // Killed here, the refresh is recorded but not queued: the next start
  // queues it (queue_left_refreshes()).
  crash_point("duckdb_crash_refresh_queued");
  std::lock_guard<std::mutex> lk(m_mutex);
  m_refresh_queue.push_back(RefreshJob{t, renames, from, m_trx.local_time});
  m_refresh_cv.notify_all();
}

// Rebuilds (or changes in place, or updates the attributes of) the copy of t
// through an internal SECONDARY_LOAD. The load finds the table by its current
// name. When the reader is behind, the table may have been renamed (or
// dropped) since the statement: then it does not exist (ER_NO_SUCH_TABLE),
// and the refresh waits for that RENAME, which is later in the binary log (a
// DROP has already unloaded the copy).
bool BinlogReader::run_refresh(Lake::Connection &con, bool attached,
                               const TableName &t,
                               const ColumnRenames &renames,
                               const RefreshFrom &from, bool attribute_only,
                               const ColumnOps *in_place_ops, bool on_worker) {
  if (!on_worker) {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_state = "refreshing " + t.db + "." + t.table;
  }
  if (!attached) {
    ddl_failed(con, t,
               "refresh after DDL failed: the applier cannot run internal "
               "statements (not attached to the session service)");
    return false;
  }
  // After a restart the applier may meet a DDL again whose refresh a crash
  // interrupted, before the server accepts internal sessions (it is still
  // starting): we wait for it instead of failing, which marked the copy
  // stale (found by DWL#10 10a, crash_load). Stopped while waiting, the
  // refresh is recorded as pending (on the worker it already is: state
  // 'refreshing', run again at the next start).
  while (!m_stop && !internal_statements_available())
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  if (m_stop) {
    std::string pe;
    if (!on_worker &&
        mark_refresh_pending_in_lake(con, t.db, t.table, renames, from, &pe))
      ddl_failed(con, t, "cannot record the deferred refresh: " + pe);
    return false;
  }
  if (attribute_only)
    request_attribute_update(t.db, t.table, from);
  else if (in_place_ops != nullptr)
    // DWL#11 11d: the load changes the copy in place if it can; on the
    // reader only in place (DWL#11 11c-2: a rebuild goes to the worker).
    request_refresh(t.db, t.table, renames, from, *in_place_ops, !on_worker);
  else
    request_refresh(t.db, t.table, renames, from);
  std::string e;
  unsigned sql_errno = 0;
  const auto refresh_started = std::chrono::steady_clock::now();
  const bool failed = run_internal_statements(
      {"ALTER TABLE " + mysql_ident(t.db) + "." + mysql_ident(t.table) +
       " SECONDARY_LOAD"},
      &e, &sql_errno);
  {
    // The worker's time is apart: the reader's reading time is its pass
    // minus the writes, commits and refreshes made inside it.
    std::lock_guard<std::mutex> lk(m_mutex);
    const unsigned long long refresh_us = elapsed_micros(refresh_started);
    if (on_worker) {
      m_time_refresh_worker_us += refresh_us;
    } else {
      m_time_refresh_us += refresh_us;
      m_reader_busy_us += refresh_us;
    }
  }
  cancel_refresh(t.db, t.table);  // if the load did not consume it
  cancel_attribute_update(t.db, t.table);
  if (!failed && rebuild_needed(t.db, t.table)) return true;
  if (!failed) {
    const bool changed_in_place = took_in_place(t.db, t.table);
    DUCKDB_LOG_INFO("binlog applier: DuckDB copy of %s.%s %s after DDL",
                    t.db.c_str(), t.table.c_str(),
                    attribute_only     ? "updated (attributes)"
                    : changed_in_place ? "changed in place"
                                       : "refreshed");
    // An attribute-only update is not a refresh (nothing was rebuilt when
    // only history_undo_days changed), nor is a change in place.
    std::lock_guard<std::mutex> lk(m_mutex);
    if (changed_in_place)
      m_ddl_in_place++;
    else if (!attribute_only)
      m_ddl_refreshes++;
    return false;
  }
  // Unloaded (or dropped) while its refresh was queued: nothing to do.
  TableState now;
  if (!Registry::instance().snapshot(t.db, t.table, &now)) {
    DUCKDB_LOG_INFO(
        "binlog applier: the DuckDB copy of %s.%s was unloaded before its "
        "refresh after DDL ran",
        t.db.c_str(), t.table.c_str());
    return false;
  }
  if (sql_errno == ER_NO_SUCH_TABLE) {
    std::string pe;
    if (mark_refresh_pending_in_lake(con, t.db, t.table, renames, from, &pe)) {
      ddl_failed(con, t, "cannot record the deferred refresh: " + pe);
      return false;
    }
    DUCKDB_LOG_INFO(
        "binlog applier: %s.%s was renamed or dropped after the statement: "
        "its DuckDB copy is refreshed at its rename",
        t.db.c_str(), t.table.c_str());
    std::lock_guard<std::mutex> lk(m_mutex);
    m_ddl_deferred++;
    return false;
  }
  ddl_failed(con, t, "refresh after DDL failed: " + e);
  return false;
}

// DWL#11 11c-2: the refresh worker runs the queued rebuilds one at a time,
// with its own DuckDB connection and session-service attachment. Started and
// stopped with the reader thread; a refresh not run when it stops stays
// 'refreshing' in the lake and is queued again at the next start.
void *BinlogReader::refresh_worker_main(void *) {
  my_thread_init();
  BinlogReader &reader = BinlogReader::instance();
  const bool attached = !session_thread_attach();
  std::string err;
  std::unique_ptr<Lake::Connection> con =
      Lake::instance().connect(nullptr, &err);
  try {
    std::unique_lock<std::mutex> lk(reader.m_mutex);
    for (;;) {
      reader.m_refresh_cv.wait(lk, [&reader] {
        return reader.m_stop || !reader.m_refresh_queue.empty();
      });
      if (reader.m_stop) break;
      RefreshJob job = reader.m_refresh_queue.front();
      reader.m_refresh_queue.pop_front();
      reader.m_refresh_active = job.table;
      reader.m_refresh_active_since = job.since;
      lk.unlock();
      TableState state;
      // Unloaded, dropped or marked stale meanwhile: nothing to refresh.
      if (Registry::instance().snapshot(job.table.db, job.table.table,
                                        &state) &&
          state.refreshing) {
        DBUG_EXECUTE_IF("duckdb_hold_refresh_worker", {
          while (!reader.m_stop &&
                 DBUG_EVALUATE_IF("duckdb_hold_refresh_worker", true, false))
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        });
        if (!con)
          reader.ddl_failed(*reader.m_con, job.table,
                            "refresh after DDL failed: " + err);
        else
          reader.run_refresh(*con, attached, job.table, job.renames, job.from,
                             false, nullptr, true);
      }
      lk.lock();
      reader.m_refresh_active = TableName();
      reader.m_refresh_active_since = 0;
      reader.m_refresh_cv.notify_all();
    }
  } catch (...) {
    DUCKDB_LOG_ERROR("binlog applier: the refresh worker stopped on an error");
    std::lock_guard<std::mutex> lk(reader.m_mutex);
    reader.m_refresh_active = TableName();
    reader.m_refresh_cv.notify_all();
  }
  try {
    con.reset();
  } catch (...) {
  }
  session_thread_end(attached);
  my_thread_exit(nullptr);
  return nullptr;
}

bool BinlogReader::refresh_busy_locked(const TableName &t) const {
  if (m_refresh_active.db == t.db && m_refresh_active.table == t.table)
    return true;
  for (const RefreshJob &j : m_refresh_queue)
    if (j.table.db == t.db && j.table.table == t.table) return true;
  return false;
}

void BinlogReader::wait_refreshes(const std::vector<TableName> &tables) {
  std::unique_lock<std::mutex> lk(m_mutex);
  m_refresh_cv.wait(lk, [&] {
    if (m_stop) return true;
    for (const TableName &t : tables)
      if (refresh_busy_locked(t)) return false;
    return true;
  });
}

void BinlogReader::queue_left_refreshes() {
  std::lock_guard<std::mutex> lk(m_mutex);
  for (const auto &[db, table] : Registry::instance().refreshing_tables()) {
    TableState state;
    if (!Registry::instance().snapshot(db, table, &state)) continue;
    const TableName t{db, table};
    if (refresh_busy_locked(t)) continue;
    DUCKDB_LOG_INFO(
        "binlog applier: the refresh after DDL of %s.%s was not finished at "
        "the last stop: queued again",
        db.c_str(), table.c_str());
    m_refresh_queue.push_back(
        RefreshJob{t, decode_renames(state.pending_renames),
                   decode_refresh_from(state.pending_from)});
  }
  m_refresh_cv.notify_all();
}

void BinlogReader::wait_all_refreshes() {
  std::unique_lock<std::mutex> lk(m_mutex);
  m_refresh_cv.wait(lk, [&] {
    return m_stop || (m_refresh_queue.empty() && m_refresh_active.table.empty());
  });
}

void BinlogReader::ddl_failed(Lake::Connection &con, const TableName &t,
                              const std::string &why) {
  std::string e;
  // On the reader, a batch in flight with changes read before the DDL is
  // committed before the copy is marked stale (DWL#11 11h). Its error, if
  // any, stops the applier at its next pass.
  if (std::this_thread::get_id() == m_reader_thread_id) (void)drain(&e);
  e.clear();
  if (mark_stale_in_lake(con, t.db, t.table, &e))
    DUCKDB_LOG_WARNING("binlog applier: cannot record %s.%s as stale: %s",
                       t.db.c_str(), t.table.c_str(), e.c_str());
  DUCKDB_LOG_ERROR(
      "binlog applier: %s.%s: %s. The DuckDB copy is stale: its changes are "
      "no longer applied (classic table: SECONDARY_UNLOAD and SECONDARY_LOAD; "
      "history table: SECONDARY_LOAD reattaches it)",
      t.db.c_str(), t.table.c_str(), why.c_str());
  std::lock_guard<std::mutex> lk(m_mutex);
  m_ddl_failures++;
}

// binlog_transaction_compression=ON: the events of a transaction (all but its
// GTID event) are compressed in one payload event. We decode them as the
// replica applier does (Transaction_payload_log_event::do_apply_event): the
// inner events carry no checksum, so they are read with a copy of the format
// description that has checksums off. Their position is the position after
// the payload event, where the transaction ends.
bool BinlogReader::handle_payload(const char *buf,
                                  const bev::Format_description_event &fde,
                                  const BinlogPos &at, std::string *err) {
  bev::Transaction_payload_event tpe(buf, &fde);
  if (!tpe.header()->get_is_valid())
    return invalid_event("Transaction_payload", at, err);
  bev::Format_description_event inner_fde(fde);
  inner_fde.footer()->checksum_alg = bev::BINLOG_CHECKSUM_ALG_OFF;
  bev::compression::Payload_event_buffer_istream istream(tpe);
  bev::compression::Payload_event_buffer_istream::Buffer_ptr_t event;
  while (istream >> event) {
    if (handle_event(event->data(), at, inner_fde, err)) return true;
  }
  if (istream.has_error()) {
    *err = "cannot decompress the transaction payload before " + at.file +
           ":" + std::to_string(at.pos) + ": " + istream.get_error_str();
    return true;
  }
  return false;
}

bool BinlogReader::purged_rows(const BinlogPos &from, const BinlogPos &to,
                               const std::vector<TableName> &names,
                               std::vector<PurgedRows> *out, std::string *err,
                               DdlReplay *replay) {
  if (from.empty() || !(from < to)) return false;
  const auto start = std::chrono::steady_clock::now();
  bool purge = false;
  uint64_t commit_time = 0;
  // Table_map id -> info, of the current transaction.
  std::map<unsigned long long, std::shared_ptr<const TableInfo>> tables;
  const TableInfo *grouped = nullptr;  // the info of out->back()
  auto wanted = [&names](const std::string &db, const std::string &table) {
    return std::any_of(names.begin(), names.end(), [&](const TableName &t) {
      return t.db == db && t.table == table;
    });
  };
  // DWL#17 17a: the replay per primary key (DdlReplay). A key's old row
  // (in the old copy) is there until its first row event says otherwise.
  enum class KeySt { OLD, PRESENT, ABSENT };
  struct KeyState {
    KeySt st{KeySt::OLD};
    std::shared_ptr<const TableInfo> info;
    Row row;
    size_t epoch{0};  // removal statements before the row was last seen
  };
  std::unordered_map<std::string, KeyState> keys;
  auto key_of = [](const TableInfo &info, const Row &row) {
    return TableChanges(info.primary_key, true).key_of(row);
  };
  auto epoch = [&replay]() { return replay->removals.size(); };
  // A row written under its key (an insert, an update's after image).
  auto written = [&](const std::shared_ptr<const TableInfo> &info,
                     Row &&row) {
    auto [it, fresh] = keys.try_emplace(key_of(*info, row));
    KeyState &ks = it->second;
    if (fresh) {
      // The key's old row, if the old copy has it, was removed by one of
      // the statements so far: the insert would have failed otherwise.
      if (epoch() > 0)
        replay->removed_old.push_back({info, row, 0, epoch() - 1});
      replay->touched.push_back({info, row, 0, 0});
    } else if (ks.st == KeySt::PRESENT && ks.epoch < epoch()) {
      // Present when last seen, written again: a statement in between
      // removed that row.
      replay->removed_values.push_back(
          {ks.info, std::move(ks.row), ks.epoch, epoch() - 1});
    }
    ks.st = KeySt::PRESENT;
    ks.info = info;
    ks.row = std::move(row);
    ks.epoch = epoch();
  };
  // A row removed under its key (a delete, an update's before image): it
  // was there until then.
  auto removed = [&](const std::shared_ptr<const TableInfo> &info,
                     const Row &row) {
    auto [it, fresh] = keys.try_emplace(key_of(*info, row));
    if (fresh) replay->touched.push_back({info, row, 0, 0});
    it->second.st = KeySt::ABSENT;
    it->second.row.clear();
    it->second.info.reset();
  };
  auto complete = [](const TableInfo &info, const std::vector<uint8_t> &bits) {
    for (size_t i = 0; i < info.columns.size(); i++)
      if (i / 8 >= bits.size() || ((bits[i / 8] >> (i % 8)) & 1) == 0)
        return false;
    return true;
  };
  // One event; a compressed transaction payload calls it for its events.
  std::function<bool(const unsigned char *, const BinlogPos &,
                     const bev::Format_description_event &)>
      event = [&](const unsigned char *data, const BinlogPos &at,
                  const bev::Format_description_event &fde) -> bool {
    const char *buf = reinterpret_cast<const char *>(data);
    if (fde.footer()->checksum_alg == bev::BINLOG_CHECKSUM_ALG_UNDEF) {
      *err = "format description of " + at.file + " not read before its events";
      return true;
    }
    const auto type = static_cast<bev::Log_event_type>(data[EVENT_TYPE_OFFSET]);
    switch (type) {
      case bev::GTID_LOG_EVENT:
      case bev::GTID_TAGGED_LOG_EVENT: {
        bev::Gtid_event ev(buf, &fde);
        if (!ev.header()->get_is_valid()) return invalid_event("GTID", at, err);
        purge = ev.get_tsid().get_tag().to_string() == kAvoidPurgeTag;
        // As the reader: 0 is never an archive time.
        commit_time = ev.original_commit_timestamp != 0
                          ? ev.original_commit_timestamp
                          : now_micros();
        tables.clear();
        grouped = nullptr;
        return false;
      }
      case bev::QUERY_EVENT: {
        // DWL#17 17a: a statement that removes rows of the table.
        if (replay == nullptr) return false;
        bev::Query_event ev(buf, &fde, bev::QUERY_EVENT);
        if (!ev.header()->get_is_valid()) return invalid_event("Query", at, err);
        const std::string query(ev.query, ev.q_len);
        if (query == "BEGIN" || query == "COMMIT") return false;
        const std::string db =
            ev.db != nullptr ? std::string(ev.db, ev.db_len) : std::string();
        const DdlStatement ddl =
            parse_ddl(query, db, lower_case_table_names != 0);
        for (const TableName &t : ddl.removes_rows)
          if (wanted(t.db, t.table)) {
            replay->removals.push_back({purge, commit_time});
            break;
          }
        return false;
      }
      case bev::TABLE_MAP_EVENT: {
        if (!purge && replay == nullptr) return false;
        bev::Table_map_event ev(buf, &fde);
        if (!ev.header()->get_is_valid())
          return invalid_event("Table_map", at, err);
        if (!wanted(ev.m_dbnam, ev.m_tblnam)) return false;
        auto info = std::make_shared<TableInfo>();
        if (table_info(ev, info.get(), err)) {
          *err = ev.m_dbnam + "." + ev.m_tblnam + ": " + *err;
          return true;
        }
        tables[ev.m_table_id.id()] = std::move(info);
        grouped = nullptr;
        return false;
      }
      case bev::WRITE_ROWS_EVENT:
      case bev::UPDATE_ROWS_EVENT:
      case bev::PARTIAL_UPDATE_ROWS_EVENT:
      case bev::DELETE_ROWS_EVENT: {
        const bool is_delete = type == bev::DELETE_ROWS_EVENT;
        if (tables.empty() || (replay == nullptr && !(purge && is_delete)))
          return false;
        RowsEventHeader ev(buf, &fde);
        if (!ev.header()->get_is_valid())
          return invalid_event("Rows", at, err);
        auto it = tables.find(ev.table_id());
        if (it == tables.end()) return false;
        const std::shared_ptr<const TableInfo> &info = it->second;
        if (type == bev::PARTIAL_UPDATE_ROWS_EVENT) {
          *err = "partial JSON update of " + info->db + "." + info->table +
                 " before " + at.file + ":" + std::to_string(at.pos);
          return true;
        }
        const bool needs_before = type != bev::WRITE_ROWS_EVENT;
        const bool needs_after = !is_delete;
        if ((needs_before && !complete(*info, ev.before_columns())) ||
            (needs_after && !complete(*info, ev.after_columns()))) {
          *err = std::string("partial row image in ") +
                 (purge && is_delete ? "a purge" : "a change") + " of " +
                 info->db + "." + info->table + " before " + at.file + ":" +
                 std::to_string(at.pos);
          return true;
        }
        if (purge && is_delete && grouped != info.get()) {
          out->push_back(PurgedRows{*info, {}});
          grouped = info.get();
        }
        const std::vector<uint8_t> &rows = ev.rows();
        const unsigned char *pos = rows.data();
        // The event library appends one zero byte after the row data.
        const unsigned char *end = pos + (rows.empty() ? 0 : rows.size() - 1);
        while (pos < end) {
          Row before, after;
          if (needs_before &&
              decode_row(*info, ev.before_columns(), &pos, end, &before, err))
            return true;
          if (needs_after &&
              decode_row(*info, ev.after_columns(), &pos, end, &after, err))
            return true;
          if (replay != nullptr) {
            if (needs_before) removed(info, before);
            if (needs_after) written(info, std::move(after));
          }
          if (purge && is_delete)
            out->back().rows.push_back(
                ArchivedRow{std::move(before), commit_time});
        }
        return false;
      }
      case bev::TRANSACTION_PAYLOAD_EVENT: {
        bev::Transaction_payload_event tpe(buf, &fde);
        if (!tpe.header()->get_is_valid())
          return invalid_event("Transaction_payload", at, err);
        bev::Format_description_event inner_fde(fde);
        inner_fde.footer()->checksum_alg = bev::BINLOG_CHECKSUM_ALG_OFF;
        bev::compression::Payload_event_buffer_istream istream(tpe);
        bev::compression::Payload_event_buffer_istream::Buffer_ptr_t inner;
        while (istream >> inner)
          if (event(inner->data(), at, inner_fde)) return true;
        if (istream.has_error()) {
          *err = "cannot decompress the transaction payload before " +
                 at.file + ":" + std::to_string(at.pos) + ": " +
                 istream.get_error_str();
          return true;
        }
        return false;
      }
      default:
        return false;
    }
  };

  // The files from `from` to `to`, as the reader walks them (read_file()).
  BinlogPos at = from;
  while (true) {
    Binlog_file_reader reader(true /* verify checksums */);
    if (reader.open(binlog_full_path(at.file).c_str(), at.pos)) {
      *err = "cannot open binary log " + at.file + ": " +
             reader.get_error_str();
      return true;
    }
    const bool last = at.file == to.file;
    while (!(last && reader.position() >= to.pos)) {
      unsigned char *data = nullptr;
      unsigned int length = 0;
      if (reader.read_event_data(&data, &length)) {
        if (!last && reader.get_error_type() == Binlog_read_error::READ_EOF)
          break;
        *err = "cannot read binary log " + at.file + ": " +
               reader.get_error_str();
        return true;
      }
      const BinlogPos here{at.file, reader.position()};
      if (data[EVENT_TYPE_OFFSET] == bev::FORMAT_DESCRIPTION_EVENT) {
        bev::Format_description_event fde(reinterpret_cast<const char *>(data),
                                          &reader.format_description_event());
        const bool valid = fde.header()->get_is_valid();
        if (valid) reader.set_format_description_event(fde);
        reader.allocator()->deallocate(data);
        if (!valid) return invalid_event("Format_description", here, err);
        continue;
      }
      const bool failed = event(data, here, reader.format_description_event());
      reader.allocator()->deallocate(data);
      if (failed) return true;
    }
    if (last) break;
    const std::vector<std::string> files = binlog_files();
    std::string next;
    if (!file_after(files, at.file, &next)) {
      *err = "no binary log after " + at.file + " in the binary log index";
      return true;
    }
    if (binlog_sequence(next) != binlog_sequence(at.file) + 1) {
      *err = "binary logs after " + at.file + " were purged";
      return true;
    }
    at = BinlogPos{next, 0};
  }
  if (replay != nullptr)
    for (auto &[key, ks] : keys)
      if (ks.st == KeySt::PRESENT && ks.epoch < epoch())
        replay->present_values.push_back(
            {ks.info, std::move(ks.row), ks.epoch, epoch() - 1});
  size_t rows = 0;
  for (const PurgedRows &p : *out) rows += p.rows.size();
  if (rows > 0)
    DUCKDB_LOG_INFO(
      "binlog applier: %zu rows purged from %s.%s while its copy waited for "
      "its refresh, read back from %s:%llu to %s:%llu in %.1f s",
      rows, names.empty() ? "" : names.back().db.c_str(),
      names.empty() ? "" : names.back().table.c_str(), from.file.c_str(),
      static_cast<unsigned long long>(from.pos), to.file.c_str(),
      static_cast<unsigned long long>(to.pos),
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count());
  return false;
}

bool BinlogReader::invalid_event(const char *what, const BinlogPos &at,
                                 std::string *err) {
  *err = std::string("invalid ") + what + " event before " + at.file + ":" +
         std::to_string(at.pos);
  return true;
}

unsigned long long BinlogReader::count_changes(const TableBatches &changes) {
  unsigned long long n = 0;
  unsigned lines = 0;
  for (const auto &table : changes) {
    n += table.second.changes.net_changes();
    if (!m_debug_log) continue;
    for (const auto &key : table.second.changes.changes()) {
      if (!key.second.has_effect() || lines >= kMaxDebugLines) continue;
      lines++;
      DUCKDB_LOG_INFO("duckdb apply: %s %s.%s key=%s %s", m_trx.gtid.c_str(),
                      table.first.first.c_str(), table.first.second.c_str(),
                      table.second.changes.readable_key(key.second.key_row)
                          .c_str(),
                      key.second.to_string().c_str());
    }
  }
  return n;
}

bool BinlogReader::write_piece(std::string *err) {
  if (!m_large.open()) {
    // Batches end at transaction boundaries: the batch before this
    // transaction is committed on its own first.
    if (commit_pending(err) || m_large.begin(*m_con, err)) return true;
    m_trx.in_pieces = true;
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_large_transactions++;
    }
    DUCKDB_LOG_INFO(
        "binlog applier: transaction %s changes more than %llu rows of loaded "
        "tables: applied in pieces in one DuckDB transaction",
        m_trx.gtid.c_str(), m_batch_max_rows.load());
  }
  const unsigned long long changes = count_changes(m_trx.changes);
  const auto piece_started = std::chrono::steady_clock::now();
  if (m_large.apply(*m_con, m_trx.changes, m_debug_log, err)) return true;
  {
    // Counted now, not at the final commit: the pieces are written during
    // reading passes, whose reading time excludes them.
    std::lock_guard<std::mutex> lk(m_mutex);
    const unsigned long long piece_us = elapsed_micros(piece_started);
    m_time_write_us += piece_us;
    m_reader_busy_us += piece_us;
    // DWL#11 11f: the batch before was drained; the tables of this
    // transaction are pending since its commit.
    for (const auto &[key, bt] : m_trx.changes)
      m_filling_tables.emplace(key, m_trx.local_time);
  }
  crash_point("duckdb_crash_large_piece");
  // The next piece is collapsed on its own, relative to the rows written so
  // far in the DuckDB transaction.
  m_trx.changes.clear();
  m_trx.rows = 0;
  m_trx.bytes = 0;
  std::lock_guard<std::mutex> lk(m_mutex);
  m_pieces++;
  m_changes += changes;
  return false;
}

bool BinlogReader::commit_large(const BinlogPos &at, std::string *err) {
  const std::string gtid = m_trx.gtid.empty() ? m_batch.last_gtid : m_trx.gtid;
  const unsigned long long changes = count_changes(m_trx.changes);
  CommitStats stats;
  const auto last_piece_started = std::chrono::steady_clock::now();
  if (m_large.apply(*m_con, m_trx.changes, m_debug_log, err)) return true;
  // stats.write_us would count every piece again (write_piece() counted
  // them): only the last piece is added below.
  const unsigned long long last_piece_us = elapsed_micros(last_piece_started);
  if (m_large.commit(*m_con, at, gtid, &stats, err)) return true;
  const unsigned long long busy_us = elapsed_micros(last_piece_started);
  const unsigned long long written =
      stats.deleted + stats.archived + stats.inserted;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_time_write_us += last_piece_us;
    m_time_commit_us += stats.commit_us;
    m_reader_busy_us += busy_us;
    m_last_batch = "1," + std::to_string(written) + "," +
                   std::to_string((stats.write_us + stats.commit_us) / 1000);
    m_transactions++;
    m_changes += changes;
    m_last_gtid = m_trx.gtid;
    m_pieces++;
    m_batches++;
    m_rows_written += written;
    for (const auto &[key, n] : stats.rows_per_table) m_table_rows[key] += n;
    m_filling_tables.clear();
    m_archived_rows += stats.archived_rows;
    if (m_trx.purge) m_purge_transactions++;
    m_read_at = at;
    m_applied = at;
    m_applied_gtid = gtid;
    m_applied_time = m_trx.local_time;
    m_large_oom_attempt = 0;
    // Drained before the first piece: nothing else is pending.
    m_pending_since = 0;
    m_filling_since = 0;
    m_behind_since = 0;
  }
  DUCKDB_LOG_INFO("binlog applier: transaction %s applied in pieces, %llu rows "
                  "written",
                  m_trx.gtid.c_str(), written);
  protect_binlog(at.file);
  // The batch was committed before the first piece: it starts again here.
  m_batch.end = at;
  m_batch.last_gtid = gtid;
  m_last_commit = std::chrono::steady_clock::now();
  m_trx = Trx();
  return false;
}

void BinlogReader::abandon_large(const char *why) {
  try {
    if (!m_con || !m_large.open()) return;
    m_large.rollback(*m_con);
    DUCKDB_LOG_WARNING(
        "binlog applier: DuckDB transaction of the large transaction %s rolled "
        "back (%s)",
        m_trx.gtid.c_str(), why);
  } catch (...) {
    // Called on error paths: it must not throw.
  }
}

bool BinlogReader::request_row(const TableInfo &info, const Row &row,
                               std::string *err) {
  ReplicatedRequest rq;
  bool have_key = false;
  for (size_t i = 0; i < info.columns.size() && i < row.size(); i++) {
    const std::string &name = info.columns[i].name;
    const Value &v = row[i];
    const std::string text = v.s;
    const bool flag = (v.kind == Value::Kind::INT && v.i != 0) ||
                      (v.kind == Value::Kind::UINT && v.u != 0);
    if (name == "request_key") {
      rq.key = text;
      have_key = true;
    } else if (name == "kind") {
      rq.kind = text;
      rq.update = text == "UPDATE";
    } else if (name == "db") {
      rq.db = text;
    } else if (name == "tbl") {
      rq.tbl = text;
    } else if (name == "force_live") {
      rq.force = flag;
    } else if (name == "with_undo") {
      rq.undo_wanted = flag;
    } else if (name == "rowid_sql") {
      rq.rowid_sql = text;
    } else if (name == "sets_sql") {
      rq.sets = text;
    } else if (name == "columns_sql") {
      rq.columns = text;
    } else if (name == "stmt") {
      rq.stmt = text;
    } else if (name == "requested_by") {
      rq.requested_by = text;
    }
  }
  // A restore (DWL#14 14f) or a history import (14g-2) has no rows to
  // select: its parameters are in sets_sql.
  // A redaction (DWL#17 17c): the key of the request it redacts.
  const bool restore =
      rq.kind == "RESTORE" || rq.kind == "IMPORT" || rq.kind == "REDACT";
  if (!have_key || rq.db.empty() || rq.tbl.empty() ||
      (restore ? rq.sets.empty() : rq.rowid_sql.empty()) ||
      (rq.update && rq.sets.empty())) {
    *err = "a request row without its key, table or statement (GTID " +
           m_trx.gtid + ")";
    return true;
  }
  m_trx.requests.push_back(std::move(rq));
  return false;
}

// A transaction that wrote history requests (DWL#8 phase 4): the pending
// batch is committed first, then each request is applied with the position
// after the transaction, in the same DuckDB transaction.
bool BinlogReader::apply_requests(const BinlogPos &at, std::string *err) {
  if (m_large.open() || m_trx.relevant) {
    // The plugin writes a request in a transaction of its own, and the
    // guard refuses other writes to the table.
    *err = "transaction " + m_trx.gtid +
           " writes history requests and other changes to loaded tables";
    return true;
  }
  if (commit_pending(err)) return true;
  // A request on a copy being refreshed would find it not usable (DWL#11
  // 11c-2): requests are rare, we wait for every refresh to end.
  wait_all_refreshes();
  const auto requests_started = std::chrono::steady_clock::now();
  // MTR: holds the applier before a replicated request (the function's
  // wait timeout).
  DBUG_EXECUTE_IF("duckdb_hold_history_request", {
    while (!m_stop && DBUG_EVALUATE_IF("duckdb_hold_history_request", true,
                                       false))
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  });
  {
    std::lock_guard<std::mutex> apply(Lake::instance().apply_mutex());
    for (const ReplicatedRequest &rq : m_trx.requests) {
      if (m_con->execute(
              [&](duckdb_connection c, std::string *e) {
                return history_apply_replicated(c, rq, at, m_trx.gtid, e);
              },
              err)) {
        *err = "replicated history request " + rq.key + ": " + *err;
        return true;
      }
    }
  }
  m_batch.end = at;
  if (!m_trx.gtid.empty()) m_batch.last_gtid = m_trx.gtid;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_transactions++;
    m_last_gtid = m_trx.gtid;
    m_read_at = at;
    m_applied = at;
    if (!m_trx.gtid.empty()) m_applied_gtid = m_trx.gtid;
    m_applied_time =
        m_trx.local_time != 0 ? m_trx.local_time : now_micros();
    m_pending_since = 0;
    m_filling_since = 0;
    m_behind_since = 0;
    m_reader_busy_us += elapsed_micros(requests_started);
  }
  protect_binlog(at.file);
  m_last_commit = std::chrono::steady_clock::now();
  m_trx = Trx();
  return false;
}

bool BinlogReader::end_transaction(bool commit, const BinlogPos &at,
                                   std::string *err) {
  if (!commit) {
    abandon_large("ROLLBACK in the binary log");
    m_trx = Trx();
    return false;
  }
  if (!m_trx.requests.empty()) return apply_requests(at, err);
  if (m_large.open()) return commit_large(at, err);
  std::vector<TableKey> added;
  if (m_trx.relevant) {
    const unsigned long long changes = count_changes(m_trx.changes);
    {
      std::lock_guard<std::mutex> lk(m_mutex);
      m_transactions++;
      m_changes += changes;
      m_last_gtid = m_trx.gtid;
      if (m_trx.purge) m_purge_transactions++;
    }
    // A table loaded again since its changes in the batch: those changes
    // belong to the old copy, so we commit (and skip) them first.
    if (m_batch.reloaded(m_trx.changes) && commit_pending(err)) return true;
    // DWL#12 step 6: the batch is handed over before this transaction would
    // take it past duckdb_apply_batch_max_bytes, so a batch stays within the
    // cap (a transaction above it came in pieces).
    const unsigned long long max_bytes = m_batch_max_bytes;
    // The counts only grow (collapsed changes are not subtracted): past the
    // cap we count both again exactly, so a batch of repeatedly changed rows
    // is not closed early, and close it within 10% of the cap, so the walk
    // runs a few times per batch, not at every transaction.
    if (max_bytes != 0 && m_batch.transactions > 0 &&
        m_batch.bytes + m_trx.bytes > max_bytes) {
      m_batch.bytes = changes_memory(m_batch.tables);
      m_trx.bytes = changes_memory(m_trx.changes);
      if (m_batch.bytes + m_trx.bytes > max_bytes - max_bytes / 10) {
        {
          std::lock_guard<std::mutex> lk(m_mutex);
          m_batch_byte_closes++;
        }
        if (hand_over(err)) return true;
      }
    }
    if (m_batch.add(std::move(m_trx.changes), err, &added)) return true;
    m_batch.bytes += m_trx.bytes;
  }
  // Every committed transaction moves the position, relevant or not.
  m_batch.end = at;
  if (!m_trx.gtid.empty()) m_batch.last_gtid = m_trx.gtid;
  m_batch.pending = true;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    const unsigned long long t =
        m_trx.local_time != 0 ? m_trx.local_time : now_micros();
    // With a batch in flight, m_pending_since stays its oldest transaction
    // until the committer is done; m_filling_since is this batch's.
    if (m_pending_since == 0) m_pending_since = t;
    if (m_filling_since == 0) m_filling_since = t;
    // DWL#11 11f: only tables new to the batch, once per batch.
    for (TableKey &key : added) m_filling_tables.emplace(std::move(key), t);
    m_batch_last_time = t;
    m_read_at = at;
  }
  m_trx = Trx();
  const bool failed = maybe_commit(false, err);
  // Tests: hold the reader inside its pass, after this transaction (and its
  // batch, when it was committed).
  DBUG_EXECUTE_IF("duckdb_hold_reader_after_trx", {
    while (!m_stop && DBUG_EVALUATE_IF("duckdb_hold_reader_after_trx", true,
                                       false))
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  });
  return failed;
}

std::chrono::steady_clock::time_point BinlogReader::batch_deadline() const {
  if (m_batch.transactions > 0)
    return m_batch.first + std::chrono::milliseconds(m_batch_max_delay_ms);
  return m_last_commit + kPositionCommitInterval;
}

bool BinlogReader::behind() {
  std::lock_guard<std::mutex> lk(m_mutex);
  return m_read_at < m_committed;
}

// DWL#11 11b: caught up, a batch closes at duckdb_apply_batch_max_trx /
// _rows or after _delay_ms, as configured. Behind (more committed binary log
// than read), the delay would close batches long before their size (on
// thebeast, 2026-12-14: 4,768 transactions against a limit of 50,000), and
// every batch pays a DuckDB commit: we close on size only, and the size
// limits double after each batch, up to kMaxBatchScale times the configured
// ones. A batch stays open at most kMaxBatchScale times the delay, so DuckDB
// still moves on when the backlog grows slowly. Caught up again, the
// configured limits come back.
bool BinlogReader::maybe_commit(bool force, std::string *err) {
  if (!m_batch.pending) return false;
  if (force) return commit_pending(err);
  const unsigned scale = m_batch_scale;
  const bool full = m_batch.transactions >= m_batch_max_trx * scale ||
                    m_batch.rows >= m_batch_max_rows * scale;
  const auto now = std::chrono::steady_clock::now();
  if (!full && now < batch_deadline()) return false;
  const bool is_behind = behind();
  if (!full && is_behind && m_batch.transactions > 0 &&
      now < m_batch.first + std::chrono::milliseconds(m_batch_max_delay_ms *
                                                      kMaxBatchScale))
    return false;
  if (hand_over(err)) return true;
  if (!is_behind)
    m_batch_scale = 1;
  else if (full && scale < kMaxBatchScale)
    m_batch_scale = scale * 2;
  return false;
}

void BinlogReader::fold_read_time_locked() {
  if (!m_in_pass) return;
  const auto now = std::chrono::steady_clock::now();
  const unsigned long long pass_us = static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::microseconds>(now - m_read_mark)
          .count());
  const unsigned long long inner_now = m_reader_busy_us;
  const unsigned long long inner = inner_now - m_inner_mark;
  if (pass_us > inner) m_time_read_us += pass_us - inner;
  m_read_mark = now;
  m_inner_mark = inner_now;
}

bool BinlogReader::commit_pending(std::string *err) {
  return hand_over(err) || drain(err);
}

bool BinlogReader::hand_over(std::string *err) {
  if (!m_batch.pending) return false;
  // Settings SECONDARY_LOAD required that are dynamic: changed later, the
  // guarantees they give stop holding, so the applier stops with the
  // reason rather than apply under them (2026-11-26, external review).
  // binlog_format / binlog_row_image: the guard refuses such writes and the
  // row events are checked (handle_rows()).
  // (binlog_row_metadata: each Table_map event without column names
  // already stops the applier, table_info().)
  if (!opt_binlog_order_commits) {
    *err = "binlog_order_commits is OFF: DuckDB could show a transaction "
           "before InnoDB commits it. Set it back to ON, then SET GLOBAL "
           "duckdb_enable = OFF and ON: the applier resumes from its applied "
           "position";
    return true;
  }
  {
    // sync_binlog: a crash can then lose binary log transactions InnoDB
    // committed, and history copies their archived rows; nothing to stop,
    // so a warning when it changes.
    static uint warned_for = 1;
    if (sync_binlog_period != warned_for) {
      warned_for = sync_binlog_period;
      if (sync_binlog_period != 1)
        DUCKDB_LOG_WARNING(
            "sync_binlog is %u: after a crash the binary log can miss "
            "transactions InnoDB committed, and DuckDB copies (history "
            "copies: their archived rows) would miss them too; "
            "SECONDARY_LOAD of history tables requires sync_binlog = 1",
            sync_binlog_period);
    }
  }
  // One batch in flight: the previous one must be committed first.
  if (drain(err)) return true;
  const BinlogPos end = m_batch.end;
  const std::string last_gtid = m_batch.last_gtid;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    m_inflight = std::move(m_batch);
    m_inflight_last_time = m_batch_last_time;
    m_inflight_busy = true;
    m_inflight_tables = std::move(m_filling_tables);
    m_filling_tables.clear();
    // What reading the next batch has added so far counts as reading.
    fold_read_time_locked();
    m_filling_since = 0;
    m_commit_cv.notify_all();
  }
  // The next batch starts where this one ends (Batch::clear() keeps them).
  m_batch = Batch();
  m_batch.end = end;
  m_batch.last_gtid = last_gtid;
  m_last_commit = std::chrono::steady_clock::now();
  sample_memory();
  return false;
}
bool BinlogReader::drain(std::string *err) {
  std::unique_lock<std::mutex> lk(m_mutex);
  if (m_inflight_busy) {
    const auto started = std::chrono::steady_clock::now();
    m_commit_cv.wait(lk, [this] { return !m_inflight_busy; });
    const unsigned long long waited = elapsed_micros(started);
    m_time_wait_commit_us += waited;
    m_reader_busy_us += waited;
  }
  if (m_commit_failed) {
    *err = m_commit_error;
    return true;
  }
  return false;
}

void *BinlogReader::committer_main(void *) {
  my_thread_init();
  BinlogReader &reader = BinlogReader::instance();
  try {
    reader.committer_loop();
  } catch (...) {
    std::lock_guard<std::mutex> lk(reader.m_mutex);
    reader.m_commit_failed = true;
    reader.m_commit_error = "internal error in the committer";
    reader.m_inflight_busy = false;
    reader.m_commit_cv.notify_all();
    reader.m_cv.notify_all();
  }
  my_thread_end();
  my_thread_exit(nullptr);
  return nullptr;
}

void BinlogReader::committer_loop() {
  std::string err;
  // Its own connection: the reader keeps its own for sampling, DDL and
  // large transactions (it drains before writing anything itself).
  std::unique_ptr<Lake::Connection> con =
      Lake::instance().connect(nullptr, &err);
  std::unique_lock<std::mutex> lk(m_mutex);
  for (;;) {
    m_commit_cv.wait(lk,
                     [this] { return m_inflight_busy || m_stop_committer; });
    if (!m_inflight_busy) break;
    lk.unlock();
    // MTR: holds a batch in flight while the reader reads the next one.
    DBUG_EXECUTE_IF("duckdb_hold_committer", {
      while (!m_stop &&
             DBUG_EVALUATE_IF("duckdb_hold_committer", true, false))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    });
    const unsigned long long bytes = batch_memory(m_inflight);
    CommitStats stats;
    bool failed = false;
    if (!con) {
      failed = true;
      err = "the committer has no DuckDB connection: " + err;
    } else {
      crash_point("duckdb_crash_batch_read");
      // DWL#12 step 3: DuckDB out of memory (queries hold it) is not the
      // batch's fault. The transaction was rolled back and the batch is
      // unchanged, so we wait and commit it again: 1, 2, 4, 8, 16, then
      // every 30 seconds, until it fits or the applier stops. Other errors
      // stop the applier.
      for (unsigned attempt = 1;; attempt++) {
        stats = CommitStats();
        failed = commit_batch(*con, m_inflight, m_debug_log, &stats, &err);
        if (!failed || !is_out_of_memory_error(err)) break;
        const unsigned wait_s = attempt <= 5 ? 1u << (attempt - 1) : 30u;
        const std::string first = err.substr(0, err.find('\n'));
        DUCKDB_LOG_WARNING(
            "binlog applier: DuckDB out of memory committing a batch of %llu "
            "transactions (duckdb_memory_limit %llu MB): retry %u in %u s: "
            "%s",
            static_cast<unsigned long long>(m_inflight.transactions),
            memory_limit_bytes() >> 20, attempt, wait_s, first.c_str());
        std::unique_lock<std::mutex> wl(m_mutex);
        m_out_of_memory_retries++;
        m_state = "waiting for DuckDB memory (retry " +
                  std::to_string(attempt) + " in " + std::to_string(wait_s) +
                  " s): " + first.substr(0, 200);
        if (m_commit_cv.wait_for(wl, std::chrono::seconds(wait_s), [this] {
              return m_stop.load() || m_stop_committer;
            }))
          break;  // stopping: the batch is read again at the next start
        // The reader sets its own state again once the batch is committed.
      }
      if (!failed) crash_point("duckdb_crash_batch_committed");
    }
    if (!failed) protect_binlog(m_inflight.end.file);
    lk.lock();
    if (failed) {
      m_commit_failed = true;
      m_commit_error = err;
    } else {
      m_time_write_us += stats.write_us;
      m_time_commit_us += stats.commit_us;
      if (bytes > m_batch_memory_max) m_batch_memory_max = bytes;
      // A commit of the applied position alone (transactions on tables
      // without a copy, at most once a minute or when a query asks for it)
      // is not a batch: neither counted nor shown as the last one. Its time
      // stays in time_commit_us.
      if (m_inflight.transactions > 0) {
        m_last_batch =
            std::to_string(m_inflight.transactions) + "," +
            std::to_string(m_inflight.rows) + "," +
            std::to_string((stats.write_us + stats.commit_us) / 1000);
        m_batches++;
      }
      m_rows_written += stats.deleted + stats.archived + stats.inserted;
      m_archived_rows += stats.archived_rows;
      for (const auto &[key, n] : stats.rows_per_table)
        m_table_rows[key] += n;
      m_inflight_tables.clear();
      m_applied = m_inflight.end;
      m_applied_gtid = m_inflight.last_gtid;
      m_applied_time = m_inflight_last_time;
      // The oldest transaction not applied is now in the batch being filled.
      m_pending_since = m_filling_since;
      m_behind_since = 0;
    }
    // The rows are freed outside m_mutex; the reader may hand over the next
    // batch as soon as we say we are done.
    TableBatches done = std::move(m_inflight.tables);
    m_inflight.clear();
    m_inflight_busy = false;
    m_commit_cv.notify_all();
    m_cv.notify_all();
    lk.unlock();
    done.clear();
    lk.lock();
  }
  lk.unlock();
  con.reset();
}

unsigned long long BinlogReader::batch_memory(const Batch &batch) {
  return changes_memory(batch.tables);
}

unsigned long long BinlogReader::changes_memory(const TableBatches &tables) {
  // libstdc++ keeps strings of up to 15 bytes inside the object.
  auto value_bytes = [](const Value &v) {
    unsigned long long b = sizeof(Value);
    if (v.s.capacity() > 15) b += v.s.capacity() + 1;
    if (v.w.capacity() > 15) b += v.w.capacity() + 1;
    return b;
  };
  auto row_bytes = [&value_bytes](const Row &row) {
    unsigned long long b = (row.capacity() - row.size()) * sizeof(Value);
    for (const Value &v : row) b += value_bytes(v);
    return b;
  };
  unsigned long long bytes = 0;
  for (const auto &[key, bt] : tables) {
    for (const auto &[k, kc] : bt.changes.changes()) {
      // Map node and bucket: about two pointers and the hash besides.
      bytes += sizeof(KeyChange) + 32 + (k.capacity() > 15 ? k.capacity() : 0);
      bytes += row_bytes(kc.key_row) + row_bytes(kc.live_row);
      for (const ArchivedRow &a : kc.archived_rows)
        bytes += sizeof(ArchivedRow) + row_bytes(a.row);
    }
  }
  return bytes;
}

void BinlogReader::protect_binlog(const std::string &file) {
  std::lock_guard<std::mutex> guard_lock(m_guard_mutex);
  if (file.empty() || file == m_purge_guard_file) return;
  char name[FN_REFLEN];
  mysql_bin_log.make_log_name(name, file.c_str());
  auto *guard = new Log_info();
  // The name as the index holds it, which is what purge compares.
  if (mysql_bin_log.find_log_pos(guard, name, /*need_lock_index=*/true) !=
      0) {
    // Already purged: the reader reports the gap when it gets there. The
    // earlier file stays protected meanwhile.
    delete guard;
    return;
  }
  // No THD: the purge warning names thread 0.
  guard->thread_id = 0;
  // The new file first, then the old one released: never a moment without.
  mysql_bin_log.register_log_info(guard);
  Log_info *old = m_purge_guard;
  m_purge_guard = guard;
  m_purge_guard_file = file;
  if (old != nullptr) {
    mysql_bin_log.unregister_log_info(old);
    delete old;
  }
}

void BinlogReader::release_binlog() {
  std::lock_guard<std::mutex> guard_lock(m_guard_mutex);
  if (m_purge_guard == nullptr) return;
  mysql_bin_log.unregister_log_info(m_purge_guard);
  delete m_purge_guard;
  m_purge_guard = nullptr;
  m_purge_guard_file.clear();
}

void BinlogReader::sample_memory() {
  const auto now = std::chrono::steady_clock::now();
  if (!m_con || now - m_memory_sampled < std::chrono::seconds(5)) return;
  m_memory_sampled = now;
  unsigned long long used = 0, temp = 0, lake_used = 0, lake_free = 0;
  bool lake_known = false;
  std::string err;
  const bool failed = m_con->execute(
      [&](duckdb_connection c, std::string *e) {
        duckdb_result res;
        if (duckdb_query(c,
                         "SELECT COALESCE(sum(memory_usage_bytes), 0)::UBIGINT, "
                         "COALESCE(sum(temporary_storage_bytes), 0)::UBIGINT "
                         "FROM duckdb_memory()",
                         &res) == DuckDBError) {
          const char *m = duckdb_result_error(&res);
          *e = m != nullptr ? m : "duckdb_memory() failed";
          duckdb_destroy_result(&res);
          return true;
        }
        used = duckdb_value_uint64(&res, 0, 0);
        temp = duckdb_value_uint64(&res, 1, 0);
        duckdb_destroy_result(&res);
        // DWL#13 step 2: the lake file's blocks. Only the block counts
        // (metadata): cheap. A failure keeps the last sample.
        if (duckdb_query(c,
                         "SELECT (block_size * used_blocks)::UBIGINT, "
                         "(block_size * free_blocks)::UBIGINT "
                         "FROM pragma_database_size() "
                         "WHERE database_name = 'lake'",
                         &res) != DuckDBError &&
            duckdb_row_count(&res) == 1) {
          lake_used = duckdb_value_uint64(&res, 0, 0);
          lake_free = duckdb_value_uint64(&res, 1, 0);
          lake_known = true;
        }
        duckdb_destroy_result(&res);
        return false;
      },
      &err);
  if (failed) return;  // keep the last sample; monitoring never stops us
  m_memory_used = used;
  m_temp_storage = temp;
  if (lake_known) {
    m_lake_used_bytes = lake_used;
    m_lake_free_bytes = lake_free;
  }
}

std::string BinlogReader::held_binlog_file() {
  std::lock_guard<std::mutex> guard_lock(m_guard_mutex);
  return m_purge_guard_file;
}

unsigned long long BinlogReader::held_binlog_bytes() {
  std::string from;
  {
    std::lock_guard<std::mutex> guard_lock(m_guard_mutex);
    from = m_purge_guard_file;
  }
  if (from.empty()) return 0;
  const std::vector<std::string> files = binlog_files();
  if (files.empty()) return 0;
  // The last file of the index is the current one: never purged anyway.
  unsigned long long bytes = 0;
  for (size_t i = 0; i + 1 < files.size(); ++i) {
    if (files[i] < from) continue;
    MY_STAT st;
    if (my_stat(binlog_full_path(files[i]).c_str(), &st, MYF(0)) != nullptr)
      bytes += static_cast<unsigned long long>(st.st_size);
  }
  return bytes;
}

unsigned long long BinlogReader::lag_bytes() {
  BinlogPos from, to;
  {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_caught_up && !(m_position < m_committed)) return 0;
    from = m_applied;
    to = m_committed;
  }
  if (from.empty() || to.empty() || !(from < to)) return 0;
  if (from.file == to.file) return to.pos - from.pos;
  // Across files: the rest of the applied file, the files in between, and
  // the start of the current one.
  auto size = [](const std::string &file) -> unsigned long long {
    MY_STAT st;
    return my_stat(binlog_full_path(file).c_str(), &st, MYF(0)) != nullptr
               ? static_cast<unsigned long long>(st.st_size)
               : 0;
  };
  unsigned long long bytes = 0;
  const unsigned long long first = size(from.file);
  if (first > from.pos) bytes += first - from.pos;
  for (const std::string &f : binlog_files())
    if (from.file < f && f < to.file) bytes += size(f);
  return bytes + to.pos;
}

void BinlogReader::flush_on_stop() {
  // An unfinished large transaction is read again at the next start; the
  // batch before it was already committed.
  abandon_large("reader stopped");
  if (!m_con || !m_batch.pending) return;
  std::string err;
  if (commit_pending(&err))
    DUCKDB_LOG_WARNING(
        "binlog applier: the pending batch was not committed at stop (%s); "
        "it is read again at the next start",
        err.c_str());
}

}  // namespace duckdb_se
