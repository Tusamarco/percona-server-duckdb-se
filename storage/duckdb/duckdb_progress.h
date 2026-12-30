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

#ifndef STORAGE_DUCKDB_DUCKDB_PROGRESS_H_
#define STORAGE_DUCKDB_DUCKDB_PROGRESS_H_

#include <chrono>
#include <memory>
#include <string>

#include "storage/duckdb/duckdb_registry.h"  // BinlogPos

class THD;

namespace duckdb_se {

/**
  Progress of the copies being loaded (SECONDARY_LOAD, and the refresh after
  DDL, which is an internal SECONDARY_LOAD), and the waits for the binlog
  applier (T0, 2026-11-19).

  The load publishes its rows; whoever waits shows them where MySQL users
  look: SHOW PROCESSLIST (the thread's state text) and Performance Schema
  (stage `stage/duckdb/...` with WORK_COMPLETED / WORK_ESTIMATED). The MySQL
  protocol cannot send a message to a client during its statement: the
  waiting client gets a note at the end.
*/

/** Registers the Performance Schema stages (plugin init). */
void register_progress_stages();

/**
  While it lives, the session shows the Performance Schema stage
  stage/duckdb/running query in DuckDB and SHOW PROCESSLIST "DuckDB:
  running the query (until its first rows)": the offloaded query runs in
  DuckDB during optimization. The previous stage comes back at the end.
*/
/** The lane of an offloaded query (DWL#12): short or heavy. */
enum class Lane { SHORT = 0, HEAVY = 1 };

/**
  Admission control of offloaded queries (2026-11-27): at most `limit`
  statements compute in DuckDB at once (duckdb_max_concurrent_queries);
  each is admitted from just before DuckDB starts until the statement ends.
  Too many memory-heavy queries at once (TPC-H Q21, Q16, Q3 at 16 streams)
  filled duckdb_memory_limit and made DuckDB spill and stall everything.

  Two lanes (DWL#12, 2026-12-18): `reserved` of the `limit` running
  queries are kept for short queries. Heavy queries run up to
  `limit - reserved` at once; short queries take any free place, so a short
  query never waits behind heavy ones only. The lane only decides who may
  start: every running query uses all of DuckDB's threads.
*/
class QuerySlot {
 public:
  /** Waits until the query may run (SHOW PROCESSLIST "Waiting to run in
      DuckDB: ...", stage stage/duckdb/waiting to run in DuckDB (short lane)
      or (heavy lane)). nullptr when the session was killed (KILL QUERY,
      max_execution_time) while waiting. `limit` 0: no limit. */
  static std::unique_ptr<QuerySlot> acquire(THD *thd, unsigned limit,
                                            unsigned reserved, Lane lane);
  ~QuerySlot();
  QuerySlot(const QuerySlot &) = delete;
  QuerySlot &operator=(const QuerySlot &) = delete;

  Lane lane() const { return m_lane; }
  /** Milliseconds since the query was admitted. */
  double held_ms() const;

  /** Places kept for short queries out of `limit`: `setting`, at least
      1 and at most limit - 1; 0 when
      limit is 0 or 1 (no lanes possible). */
  static unsigned resolve_reserved(unsigned limit, unsigned setting);

  static unsigned long running();
  static unsigned long running(Lane lane);
  static unsigned long long admitted(Lane lane);
  static unsigned long long waits();
  static unsigned long long wait_us();
  static unsigned long long waits(Lane lane);
  static unsigned long long wait_us(Lane lane);

 private:
  explicit QuerySlot(Lane lane);
  Lane m_lane;
  std::chrono::steady_clock::time_point m_start;
};

class RunningStage {
 public:
  explicit RunningStage(THD *thd);
  ~RunningStage();
  RunningStage(const RunningStage &) = delete;
  RunningStage &operator=(const RunningStage &) = delete;

 private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

/** One copy being loaded or refreshed. */
struct LoadProgress {
  std::string db;
  std::string table;
  bool refresh{false};  // after DDL (applier), not a user SECONDARY_LOAD
  unsigned long long rows_total{0};  // InnoDB's estimate
  double seconds{0};
  unsigned long long rows_done{0};
  std::string phase;  // "copying rows", "copying archived rows", "committing"
};

/**
  Publishes the progress of one load while it lives (load_table_into_lake).
  When `thd` is a client session (a user SECONDARY_LOAD), its own state and
  stage show the progress too.
*/
class LoadTracker {
 public:
  /** label: the operation in the thread's state and the error log
      (duckdb_rewrite_copy uses its own name). */
  LoadTracker(THD *thd, const std::string &db, const std::string &table,
              bool refresh, unsigned long long rows_total,
              const char *label = "SECONDARY_LOAD");
  ~LoadTracker();
  LoadTracker(const LoadTracker &) = delete;
  LoadTracker &operator=(const LoadTracker &) = delete;

  /** Rows read from InnoDB so far (called per chunk). */
  void rows(unsigned long long done);
  void phase(const char *what);

 private:
  struct Impl;
  std::unique_ptr<Impl> m;
};

/** The load of db.table in progress, if any. */
bool load_progress(const std::string &db, const std::string &table,
                   LoadProgress *out);

/** Result of wait_for_applier(). */
enum class WaitResult { APPLIED, TIMEOUT, KILLED, NOT_RUNNING, REFRESHING };

/**
  Waits until the binlog applier has applied `target`, showing what it waits
  for (applier state, the refresh in progress with its rows) in the
  thread's state and stage, refreshed about once a second. `timeout_ms` 0
  means no limit (KILL QUERY and max_execution_time still stop it).
  `refreshed` (optional) receives the table whose refresh was seen, and
  `rows` its row count.

  `own_table` ("db.table", optional): the caller holds that table's metadata
  lock (a consistency check, a resync). If the applier starts refreshing
  that table it needs the lock too: we return REFRESHING at once, so that
  the caller ends and releases it, instead of both waiting (the applier
  would stop for every table).
*/
/**
  Waits while the copy of db.table is queued or being rebuilt by the
  applier's refresh worker (DWL#11 11c-2), showing it in the thread's state.
  APPLIED when it is not (or no longer) refreshing; TIMEOUT after
  timeout_ms (0: no limit); KILLED.
*/
WaitResult wait_for_refresh(THD *thd, const std::string &db,
                            const std::string &table,
                            unsigned long long timeout_ms, const char *why,
                            double *waited_seconds = nullptr);

WaitResult wait_for_applier(THD *thd, const BinlogPos &target,
                            unsigned long long timeout_ms, const char *why,
                            double *waited_seconds, std::string *refreshed,
                            unsigned long long *rows,
                            const std::string *own_table = nullptr);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_PROGRESS_H_
