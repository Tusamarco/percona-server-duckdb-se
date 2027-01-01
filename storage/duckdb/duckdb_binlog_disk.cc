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

#include "storage/duckdb/duckdb_binlog_disk.h"

#include <sys/statvfs.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

#include "my_dbug.h"
#include "my_sys.h"  // dirname_length
#include "mysql/psi/mysql_thread.h"
#include "sql/binlog.h"                        // mysql_bin_log
#include "sql/mysqld.h"                        // super_read_only
#include "sql/rpl_channel_service_interface.h" // is_any_slave_channel_running
#include "sql/sql_class.h"                     // THD::store_globals
#include "sql/sql_thd_internal_api.h"          // create_internal_thd
#include "storage/duckdb/duckdb_binlog_reader.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_session.h"
#include "storage/duckdb/ha_duckdb.h"

namespace duckdb_se {

namespace {

enum StopKind : int { kNoStop = 0, kReadOnly = 1, kReceiver = 2 };

std::atomic<unsigned long> g_action{kBinlogDiskActionStop};
std::atomic<unsigned> g_min_free{10};
std::atomic<unsigned long long> g_free_bytes{0};
std::atomic<int> g_stop_kind{kNoStop};

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_running = false;
bool g_stop_thread = false;
my_thread_handle g_thread;

/* State of the watch thread only. */
struct Watch {
  // A stop may be made: false after we stopped, true again once the free
  // space has risen above the limit (a DBA who undid our stop while the disk
  // is still short has decided; we only warn).
  bool armed{true};
  bool warned{false};
  std::chrono::steady_clock::time_point last_warning;
};

constexpr auto kWarningInterval = std::chrono::seconds(60);

std::string applier_text(std::string *held_from) {
  BinlogReader &reader = BinlogReader::instance();
  *held_from = reader.held_binlog_file();
  return reader.status().state;
}

bool warning_due(Watch *w) {
  const auto now = std::chrono::steady_clock::now();
  if (w->warned && now - w->last_warning < kWarningInterval) return false;
  w->warned = true;
  w->last_warning = now;
  return true;
}

// A stop we made and the DBA undid: we stop tracking it.
void check_undone() {
  const int kind = g_stop_kind.load();
  if (kind == kReadOnly && !super_read_only) {
    g_stop_kind = kNoStop;
    DUCKDB_LOG_INFO(
        "binary log disk: super_read_only was turned off; the stop set by "
        "duckdb_binlog_disk_action is no longer in force");
  } else if (kind == kReceiver &&
             is_any_slave_channel_running(CHANNEL_RECEIVER_THREAD)) {
    g_stop_kind = kNoStop;
    DUCKDB_LOG_INFO(
        "binary log disk: the replication receiver was started again; the "
        "stop set by duckdb_binlog_disk_action is no longer in force");
  }
}

// Stops what writes: a replica receiving from its source stops receiving;
// its SQL thread goes on and applies the relay log it has (Marco,
// 2026-12-29). Otherwise the server stops accepting writes; our internal
// sessions pass super_read_only (they write only to DuckDB). The kind of
// stop made, or kNoStop on error (*sql, *err, *sql_errno say why).
int run_stop(std::string *sql, std::string *err, unsigned *sql_errno) {
  const bool replica = is_any_slave_channel_running(CHANNEL_RECEIVER_THREAD);
  *sql = replica ? "STOP REPLICA IO_THREAD" : "SET GLOBAL super_read_only = ON";
  if (run_internal_statements({*sql}, err, sql_errno)) return kNoStop;
  return replica ? kReceiver : kReadOnly;
}

// Stops what writes binary logs. true when the stop is in force.
bool make_stop(const std::string &facts) {
  std::string sql;
  std::string err;
  unsigned sql_errno = 0;
  const int kind = run_stop(&sql, &err, &sql_errno);
  if (kind == kNoStop) {
    DUCKDB_LOG_ERROR(
        "binary log disk short: %s; could not run '%s' (%u: %s): the binary "
        "log disk may fill up",
        facts.c_str(), sql.c_str(), sql_errno, err.c_str());
    return false;
  }
  const bool replica = kind == kReceiver;
  g_stop_kind = kind;
  DUCKDB_LOG_ERROR(
      "binary log disk short: %s. We ran '%s' so that the disk does not fill "
      "up (duckdb_binlog_disk_action = STOP). Ways out: make the DuckDB "
      "applier catch up (it then releases the binary logs), then %s; or SET "
      "GLOBAL duckdb_enable = OFF, which releases the binary logs and makes "
      "the copies stale (a history copy then misses the changes of the "
      "purged logs)",
      facts.c_str(), sql.c_str(),
      replica ? "run START REPLICA IO_THREAD"
              : "SET GLOBAL super_read_only = OFF");
  return true;
}

void check(Watch *w) {
  if (!mysql_bin_log.is_open()) return;
  const char *current = mysql_bin_log.get_log_fname();
  std::string dir(current, dirname_length(current));
  if (dir.empty()) dir = ".";
  struct statvfs st;
  if (statvfs(dir.c_str(), &st) != 0) return;
  const unsigned long long total =
      static_cast<unsigned long long>(st.f_blocks) * st.f_frsize;
  unsigned long long free_bytes =
      static_cast<unsigned long long>(st.f_bavail) * st.f_frsize;
  DBUG_EXECUTE_IF("duckdb_binlog_disk_short", { free_bytes = 0; });
  g_free_bytes = free_bytes;
  check_undone();
  if (g_action.load() == kBinlogDiskActionNone) return;
  const unsigned long long limit = total / 100 * g_min_free.load();
  if (free_bytes >= limit) w->armed = true;
  if (free_bytes >= 2 * limit) return;

  const unsigned long long held = BinlogReader::instance().held_binlog_bytes();
  std::string held_from;
  const std::string applier = applier_text(&held_from);
  char facts[1024];
  snprintf(facts, sizeof(facts),
           "%llu bytes free of %llu in %s (duckdb_binlog_disk_min_free %u%%: "
           "%llu bytes); the DuckDB applier holds %llu bytes of binary logs%s%s;"
           " applier state: %s",
           free_bytes, total, dir.c_str(), g_min_free.load(), limit, held,
           held_from.empty() ? "" : " from ", held_from.c_str(),
           applier.c_str());
  if (held == 0) {
    if (warning_due(w))
      DUCKDB_LOG_WARNING(
          "binary log disk short: %s. DuckDB holds no binary log: we do not "
          "stop writes for a disk we do not fill",
          facts);
    return;
  }
  if (free_bytes < limit && w->armed && g_stop_kind.load() == kNoStop) {
    if (make_stop(facts)) {
      w->armed = false;
      w->warned = true;
      w->last_warning = std::chrono::steady_clock::now();
    }
    return;
  }
  if (warning_due(w))
    DUCKDB_LOG_WARNING("binary log disk %s: %s",
                       g_stop_kind.load() != kNoStop
                           ? "short, writes stopped"
                           : (free_bytes < limit ? "short, stop undone by "
                                                   "the DBA"
                                                 : "running short"),
                       facts);
}

// DWL#17 17b: history copies hold rows that exist nowhere else, so they
// need sync_binlog = 1 and innodb_flush_log_at_trx_commit = 1 (SECONDARY_
// LOAD requires them, duckdb_guard refuses SET GLOBAL to anything else).
// A server started with other values (my.cnf, command line) gets the same
// stop as a short binary log disk, whatever duckdb_binlog_disk_action
// says: we keep the history safe first. We never undo the stop; the DBA
// does, after setting the values back. The check is armed again once both
// values are 1.
struct Durability {
  bool armed{true};
  int stop_kind{kNoStop};  // the stop we made, while the DBA keeps it
};

void check_durability(Durability *d) {
  if (d->stop_kind == kReadOnly && !super_read_only) d->stop_kind = kNoStop;
  if (d->stop_kind == kReceiver &&
      is_any_slave_channel_running(CHANNEL_RECEIVER_THREAD))
    d->stop_kind = kNoStop;
  unsigned long flush = 1;
  // Not readable (no session): we check at the next tick.
  if (!innodb_flush_log_at_trx_commit(&flush)) return;
  const unsigned long sync = sync_binlog_period;
  if (sync == 1 && flush == 1) {
    d->armed = true;
    return;
  }
  if (!d->armed) return;
  const std::string history = Registry::instance().first_history_copy();
  if (history.empty()) return;
  if (!internal_statements_available()) return;
  char facts[512];
  snprintf(facts, sizeof(facts),
           "sync_binlog = %lu, innodb_flush_log_at_trx_commit = %lu while "
           "history copies exist (%s is one): a crash can lose history that "
           "exists only in DuckDB",
           sync, flush, history.c_str());
  std::string sql;
  std::string err;
  unsigned sql_errno = 0;
  const int kind = run_stop(&sql, &err, &sql_errno);
  d->armed = false;  // one stop, or one error, per weak period
  if (kind == kNoStop) {
    DUCKDB_LOG_ERROR("%s; could not run '%s' (%u: %s)", facts, sql.c_str(),
                     sql_errno, err.c_str());
    return;
  }
  d->stop_kind = kind;
  DUCKDB_LOG_ERROR(
      "%s. We ran '%s'. Way out: SET GLOBAL sync_binlog = 1, SET GLOBAL "
      "innodb_flush_log_at_trx_commit = 1 (and in the configuration file), "
      "then %s",
      facts, sql.c_str(),
      kind == kReceiver ? "START REPLICA IO_THREAD"
                        : "SET GLOBAL super_read_only = OFF");
}

void *thread_main(void *) {
  my_thread_init();
  // The stop runs in an internal session.
  const bool attached = !session_thread_attach();
  Watch w;
  Durability d;
  // A THD of its own, as the binlog reader has: the durability check reads
  // innodb_flush_log_at_trx_commit through a service that needs current_thd.
  THD *own_thd = create_internal_thd();
  std::unique_lock<std::mutex> lk(g_mutex);
  while (!g_stop_thread) {
    const auto tick = DBUG_EVALUATE_IF("duckdb_binlog_disk_short",
                                       std::chrono::seconds(1),
                                       std::chrono::seconds(5));
    g_cv.wait_for(lk, tick, [] { return g_stop_thread; });
    if (g_stop_thread) break;
    lk.unlock();
    try {
      check(&w);
    } catch (...) {
      // Monitoring never stops the server.
    }
    try {
      // A stop through an internal session may leave the thread without one.
      if (own_thd != nullptr && current_thd != own_thd)
        own_thd->store_globals();
      check_durability(&d);
    } catch (...) {
    }
    lk.lock();
  }
  lk.unlock();
  if (own_thd != nullptr) {
    if (current_thd != own_thd) own_thd->store_globals();
    destroy_internal_thd(own_thd);
  }
  session_thread_end(attached);
  my_thread_exit(nullptr);
  return nullptr;
}

}  // namespace

void set_binlog_disk_action(unsigned long action) { g_action = action; }
void set_binlog_disk_min_free(unsigned percent) { g_min_free = percent; }

bool binlog_disk_watch_start(size_t stack_size, std::string *err) {
  std::lock_guard<std::mutex> lk(g_mutex);
  if (g_running) return false;
  g_stop_thread = false;
  my_thread_attr_t attr;
  if (my_thread_attr_init(&attr) != 0) {
    *err = "cannot start the DuckDB binary log disk watch";
    return true;
  }
  const bool failed =
      my_thread_attr_setstacksize(&attr, stack_size) != 0 ||
      my_thread_attr_setdetachstate(&attr, MY_THREAD_CREATE_JOINABLE) != 0 ||
      mysql_thread_create(PSI_NOT_INSTRUMENTED, &g_thread, &attr, thread_main,
                          nullptr) != 0;
  my_thread_attr_destroy(&attr);
  if (failed) {
    *err = "cannot start the DuckDB binary log disk watch";
    return true;
  }
  g_running = true;
  return false;
}

void binlog_disk_watch_stop() {
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_running) return;
    g_stop_thread = true;
    g_cv.notify_all();
  }
  my_thread_join(&g_thread, nullptr);
  std::lock_guard<std::mutex> lk(g_mutex);
  g_running = false;
}

unsigned long long binlog_disk_free_bytes() { return g_free_bytes.load(); }

bool binlog_disk_stop_in_force() { return g_stop_kind.load() != kNoStop; }

}  // namespace duckdb_se
