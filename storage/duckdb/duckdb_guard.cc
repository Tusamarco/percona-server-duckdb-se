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

#include "storage/duckdb/duckdb_guard.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "mysql/plugin_audit.h"
#include "mysqld_error.h"
#include "sql/mysqld.h"  // opt_bin_log
#include "sql/query_options.h"  // OPTION_BIN_LOG
#include "sql/system_variables.h"  // binlog_format, binlog_row_image
#include "sql/sql_class.h"
#include "sql/sql_error.h"  // Diagnostics_area, Sql_condition
#include "sql/sql_alter.h"  // Alter_info
#include "sql/sql_lex.h"
#include "sql/sql_parse.h"  // sql_command_flags
#include "sql/table.h"      // Table_ref
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_load.h"  // history_scope_full
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_offload.h"   // ddl_wait_refresh
#include "storage/duckdb/duckdb_progress.h"  // wait_for_applier
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_history_requests.h"  // kRequestsDb
#include "storage/duckdb/duckdb_history_view.h"      // kHistoryMarker
#include "storage/duckdb/duckdb_session.h"  // is_internal_session

namespace duckdb_se {

namespace {

std::atomic<bool> g_active{false};
std::atomic<unsigned long long> g_forced{0};
std::atomic<unsigned long long> g_rejected{0};

// The statements (LEX) the guard marked secondary-only, per connection: the
// server never clears the mark, so a prepared statement marked under FULL
// would stay marked under LIVE; we clear our own mark then.
std::mutex g_marks_mutex;
std::unordered_map<const THD *, const LEX *> g_marks;

int stop(THD *, const std::string &msg) {
  g_rejected++;
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), msg.c_str());
  return 1;
}

// Table access events (sql/sql_audit.cc, mysql_event_tracking_table_access_
// notify): SELECT raises READ for every table; UPDATE raises UPDATE for the
// updated tables and READ for the others; DELETE (and TRUNCATE) raise DELETE
// for every table of the statement, including tables read in a subquery;
// INSERT ... SELECT raises INSERT for the target and READ for the others.
// UPDATE and DELETE first read the rows they change (WHERE, join), and that
// read sees live rows only, so under FULL they are stopped like any other
// statement that reads a history table and is not a SELECT. A plain INSERT
// reads nothing and is not checked.
// DWL#17 17d: whether a text names the marker function (a history view's
// definition, or the statement).
bool mentions_marker(const char *text, size_t length) {
  return count_history_markers(text, length) > 0;
}

// The statement reads db.table through a history view (*view: its name),
// or calls the marker itself (*view empty). The offload translator makes
// the exact decision; here we only force DuckDB execution, as under FULL.
// A query we miss here would run the marker in MySQL, which fails.
bool history_view_access(THD *thd, const std::string &db,
                         const std::string &table, std::string *view) {
  for (Table_ref *t = thd->lex->query_tables; t != nullptr;
       t = t->next_global) {
    if (t->referencing_view == nullptr || t->db == nullptr ||
        t->table_name == nullptr || db != t->db || table != t->table_name)
      continue;
    for (Table_ref *v = t->referencing_view; v != nullptr;
         v = v->referencing_view)
      if (mentions_marker(v->view_body_utf8.str, v->view_body_utf8.length)) {
        *view = std::string(v->db) + "." + v->table_name;
        return true;
      }
  }
  view->clear();
  return mentions_marker(thd->query().str, thd->query().length);
}

}  // namespace

bool statement_reads_archived_rows(THD *thd) {
  if (thd == nullptr || thd->lex == nullptr) return false;
  const bool full = history_scope_full(thd);
  for (Table_ref *t = thd->lex->query_tables; t != nullptr;
       t = t->next_global) {
    if (t->is_view_or_derived() || t->db == nullptr ||
        t->table_name == nullptr)
      continue;
    TableState state;
    if (!Registry::instance().snapshot(t->db, t->table_name, &state) ||
        !state.retain_history)
      continue;
    std::string view;
    if (full || history_view_access(thd, t->db, t->table_name, &view))
      return true;
  }
  return false;
}

namespace {

// DWL#17 17d: an INSERT into a history view (or naming the marker) is
// stopped like an UPDATE or DELETE through it. MySQL would evaluate the
// view's CHECK OPTION with the marker, and a history view is read-only.
// Other INSERTs read nothing and are not checked, under FULL too.
int on_history_view_insert(THD *thd, const mysql_event_table_access *ev) {
  if (thd->system_thread != NON_SYSTEM_THREAD) return 0;
  const std::string db(ev->table_database.str, ev->table_database.length);
  const std::string table(ev->table_name.str, ev->table_name.length);
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state) ||
      !state.retain_history)
    return 0;
  std::string hview;
  if (!history_view_access(thd, db, table, &hview)) return 0;
  const std::string what = hview.empty()
                               ? std::string(kHistoryMarker) + "()"
                               : "the history view " + hview;
  return stop(thd, what + " reads the archived rows of " + db + "." + table +
                       " and only a SELECT can read it: change rows through "
                       "the table itself");
}

int on_table_access(THD *thd, const mysql_event_table_access *ev) {
  // Replication applier and other system threads read InnoDB as they must.
  if (thd->system_thread != NON_SYSTEM_THREAD) return 0;
  const std::string db(ev->table_database.str, ev->table_database.length);
  const std::string table(ev->table_name.str, ev->table_name.length);
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state) ||
      !state.retain_history)
    return 0;
  LEX *lex = thd->lex;
  const bool full_scope = history_scope_full(thd);
  std::string hview;
  const bool via_view =
      !full_scope && history_view_access(thd, db, table, &hview);
  if (!full_scope && !via_view) {
    // A statement we marked before (prepared statement) runs under LIVE now.
    std::lock_guard<std::mutex> guard(g_marks_mutex);
    auto it = g_marks.find(thd);
    if (it != g_marks.end() && it->second == lex &&
        lex->can_execute_only_in_secondary_engine()) {
      lex->set_execute_only_in_secondary_engine(false, SUPPORTED_IN_PRIMARY);
      g_marks.erase(it);
    }
    return 0;
  }
  const std::string full = db + "." + table;
  if (via_view) {
    // A history view (DWL#17 17d): the same rules as FULL, for this read.
    const std::string what =
        hview.empty() ? std::string(kHistoryMarker) + "()"
                      : "the history view " + hview;
    if (ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_READ ||
        lex->sql_command != SQLCOM_SELECT)
      return stop(thd, what + " reads the archived rows of " + full +
                           " and only a SELECT can read it: change rows "
                           "through the table itself");
    if (thd->variables.use_secondary_engine == SECONDARY_ENGINE_OFF)
      return stop(thd, what + " requires DuckDB execution, but "
                              "use_secondary_engine=OFF");
    if (!Lake::instance().is_open())
      return stop(thd, what + ": the DuckDB repository is not open "
                              "(duckdb_enable=OFF?)");
    if (state.refreshing) {
      wait_for_refresh(thd, db, table, offload_wait_timeout_ms(thd),
                       "a history view reads the copy");
      if (!Registry::instance().snapshot(db, table, &state))
        return stop(thd, what + ": " + full + " has no DuckDB copy any more");
      if (state.refreshing)
        return stop(thd, what + ": the DuckDB copy of " + full +
                             " is being refreshed after a DDL "
                             "(duckdb_offload_wait_timeout_ms reached)");
    }
    if (!state.usable())
      return stop(thd, what + ": the DuckDB copy of " + full +
                           " is not usable (" +
                           (state.stale ? "stale" : "waiting for a refresh") +
                           ")");
    if (!lex->can_execute_only_in_secondary_engine()) {
      lex->set_execute_only_in_secondary_engine(true, TEMPORARY_TABLE_USAGE);
      g_forced++;
      std::lock_guard<std::mutex> guard(g_marks_mutex);
      g_marks[thd] = lex;
    }
    return 0;
  }
  if (ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_READ)
    return stop(thd, "duckdb_history_scope=FULL: " + full +
                         " is a history table; FULL is a read scope and an "
                         "UPDATE, DELETE or TRUNCATE would act on the live "
                         "rows only: change rows with "
                         "duckdb_history_scope=LIVE");
  // FULL scope reads archived rows: only an offloadable SELECT can.
  if (lex->sql_command != SQLCOM_SELECT)
    return stop(thd, "duckdb_history_scope=FULL: " + full +
                         " is a history table and only a SELECT can read it "
                         "with its archived rows (this statement also "
                         "writes, or is not a SELECT)");
  if (thd->variables.use_secondary_engine == SECONDARY_ENGINE_OFF)
    return stop(thd, "duckdb_history_scope=FULL requires DuckDB execution, "
                     "but use_secondary_engine=OFF (" +
                         full + " is a history table)");
  if (!Lake::instance().is_open())
    return stop(thd, "duckdb_history_scope=FULL: the DuckDB repository is not "
                     "open (duckdb_enable=OFF?): " +
                         full + " cannot be read with its archived rows");
  // Being rebuilt after a DDL (DWL#11 11c-2): FULL waits for it, up to
  // duckdb_offload_wait_timeout_ms (InnoDB has no archived rows to offer).
  if (state.refreshing) {
    const size_t dot = full.find('.');
    wait_for_refresh(thd, full.substr(0, dot), full.substr(dot + 1),
                     offload_wait_timeout_ms(thd),
                     "duckdb_history_scope=FULL reads the copy");
    if (!Registry::instance().snapshot(full.substr(0, dot),
                                       full.substr(dot + 1), &state))
      return stop(thd, "duckdb_history_scope=FULL: " + full +
                           " has no DuckDB copy any more");
    if (state.refreshing)
      return stop(thd, "duckdb_history_scope=FULL: the DuckDB copy of " +
                           full +
                           " is being refreshed after a DDL "
                           "(duckdb_offload_wait_timeout_ms reached): its "
                           "archived rows cannot be read until it is done");
  }
  if (!state.usable())
    return stop(thd, "duckdb_history_scope=FULL: the DuckDB copy of " + full +
                         " is not usable (" +
                         (state.stale ? "stale" : "waiting for a refresh") +
                         "): its archived rows cannot be read");
  // Secondary-only: no cost threshold, no fallback to InnoDB; a refusal is
  // an error with our reason (find_secondary_engine_offload_fail_reason).
  if (!lex->can_execute_only_in_secondary_engine()) {
    lex->set_execute_only_in_secondary_engine(true, TEMPORARY_TABLE_USAGE);
    g_forced++;
    std::lock_guard<std::mutex> guard(g_marks_mutex);
    g_marks[thd] = lex;
  }
  return 0;
}

// T0: a DDL on a table with a DuckDB copy, and the statement after it.
//
// The binlog applier refreshes the copy (an internal SECONDARY_LOAD) when it
// reads the DDL. The DDL's own client thread cannot wait for that: until the
// statement ends it holds the table's metadata lock, which the refresh needs
// (a deadlock), and the server sends the OK right after releasing it, with
// no plugin event in between. So at the end of the DDL we record what to
// wait for, and the session's next statement waits at its start (pre-parse:
// no lock held yet), showing the progress in SHOW PROCESSLIST and the
// Performance Schema stage. Whatever the session runs after the DDL sees the
// refreshed copy (duckdb_ddl_wait_refresh).
struct PendingDdl {
  BinlogPos target;
  std::string copy;  // db.table, for the messages
};
std::mutex g_ddl_mutex;
std::unordered_map<const THD *, PendingDdl> g_pending_ddl;

// End of a statement (QUERY_STATUS_END): a committed DDL on a table with a
// copy is recorded for the next statement.
void on_statement_end(THD *thd, const mysql_event_query *ev) {
  if (ev->event_subclass != MYSQL_AUDIT_QUERY_STATUS_END || ev->status != 0)
    return;
  // The replica applier must not wait (replication would stall), nor our own
  // internal statements (the refresh itself).
  if (thd->system_thread != NON_SYSTEM_THREAD || is_internal_session(thd))
    return;
  LEX *lex = thd->lex;
  if (lex == nullptr ||
      (sql_command_flags[lex->sql_command] & CF_IMPLICIT_COMMIT_END) == 0)
    return;
  // SECONDARY_LOAD / UNLOAD are synchronous already and not in the binlog.
  if (lex->sql_command == SQLCOM_ALTER_TABLE && lex->alter_info != nullptr &&
      (lex->alter_info->flags & (Alter_info::ALTER_SECONDARY_LOAD |
                                 Alter_info::ALTER_SECONDARY_UNLOAD)) != 0)
    return;
  if (!ddl_wait_refresh(thd) || !Lake::instance().is_open()) return;
  // Only DDL on a table with a copy (RENAME lists both names).
  std::string copy;
  for (Table_ref *t = lex->query_tables; t != nullptr && copy.empty();
       t = t->next_global) {
    if (t->db == nullptr || t->table_name == nullptr) continue;
    TableState state;
    if (Registry::instance().snapshot(t->db, t->table_name, &state))
      copy = std::string(t->db) + "." + t->table_name;
  }
  if (copy.empty()) return;
  BinlogPos target;
  if (session_commit_position(thd, &target) || target.empty()) return;
  std::lock_guard<std::mutex> g(g_ddl_mutex);
  g_pending_ddl[thd] = PendingDdl{target, copy};
}

// Start of the session's next statement: wait for the refresh of the copy
// the DDL changed. The result goes to the error log (info level): a note
// pushed here would be cleared when the statement starts executing.
void wait_for_ddl_refresh(THD *thd) {
  PendingDdl p;
  {
    std::lock_guard<std::mutex> g(g_ddl_mutex);
    auto it = g_pending_ddl.find(thd);
    if (it == g_pending_ddl.end()) return;
    p = it->second;
    g_pending_ddl.erase(it);
  }
  if (!ddl_wait_refresh(thd) || thd->locked_tables_mode != LTM_NONE) return;
  double waited = 0;
  std::string refreshed;
  unsigned long long rows = 0;
  const WaitResult r = wait_for_applier(
      thd, p.target, ddl_wait_refresh_timeout(thd) * 1000,
      ("refresh of the DuckDB copy of " + p.copy + " after the last DDL")
          .c_str(),
      &waited, &refreshed, &rows);
  WaitResult r2 = r;
  if (r == WaitResult::APPLIED) {
    // The applier passed the DDL; a rebuild runs on the refresh worker
    // (DWL#11 11c-2): we wait for its end too, within the same timeout.
    const unsigned long long limit = ddl_wait_refresh_timeout(thd) * 1000;
    const unsigned long long spent =
        static_cast<unsigned long long>(waited * 1000);
    const size_t dot = p.copy.find('.');
    double waited_refresh = 0;
    if (dot != std::string::npos) {
      r2 = wait_for_refresh(
          thd, p.copy.substr(0, dot), p.copy.substr(dot + 1),
          limit == 0 ? 0 : (limit > spent ? limit - spent : 1),
          "the statement after a DDL waits (duckdb_ddl_wait_refresh)",
          &waited_refresh);
      waited += waited_refresh;
    }
  }
  if (r2 == WaitResult::APPLIED) {
    if (waited >= 1)
      DUCKDB_LOG_INFO(
          "connection %u waited %.1f s for the DuckDB copy of %s to be "
          "refreshed after its DDL (%llu rows)",
          thd->thread_id(), waited, p.copy.c_str(), rows);
    return;
  }
  DUCKDB_LOG_INFO(
      "connection %u stopped waiting for the refresh of the DuckDB copy of %s "
      "after %.1f s (%s): until it is done, queries on it run on InnoDB "
      "(duckdb_history_scope=FULL: they wait)",
      thd->thread_id(), p.copy.c_str(), waited,
      r2 == WaitResult::KILLED    ? "KILL QUERY"
      : r2 == WaitResult::TIMEOUT ? "duckdb_ddl_wait_refresh_timeout"
                                 : "the binlog applier is not running");
}

// A write to a table with a DuckDB copy that the binary log would not carry
// in full: the copy follows the binary log only (2026-11-26, external
// review). sql_log_bin = 0: not logged at all; binlog_format STATEMENT or
// MIXED: logged as text, which the applier cannot apply; binlog_row_image
// MINIMAL or NOBLOB: rows without all their columns. Refused before
// anything changes, so the copy never silently differs from InnoDB.
// TRUNCATE is logged as a statement in any format: only sql_log_bin
// matters. The replication applier, other system threads and the plugin's
// own sessions are not checked.
int check_logged_write(THD *thd, const mysql_event_table_access *ev) {
  if (thd->system_thread != NON_SYSTEM_THREAD || is_internal_session(thd))
    return 0;
  // The replicated history requests (DWL#8 phase 4) are written by the
  // plugin only: a row added by hand would be applied by every server.
  // Deleting old rows is housekeeping, and allowed.
  if (ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_DELETE &&
      std::string(ev->table_database.str, ev->table_database.length) ==
          kRequestsDb)
    return stop(thd, std::string("the tables of ") + kRequestsDb +
                         " are written by the DuckDB plugin only (use "
                         "duckdb_history_delete / duckdb_history_update with "
                         "replicate TRUE)");
  if (!opt_bin_log) return 0;
  // MTR: lets a write through so the applier's own checks are tested.
  DBUG_EXECUTE_IF("duckdb_guard_skip_write_check", return 0;);
  const std::string db(ev->table_database.str, ev->table_database.length);
  const std::string table(ev->table_name.str, ev->table_name.length);
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state)) return 0;
  LEX *lex = thd->lex;
  const bool truncate = lex != nullptr && lex->sql_command == SQLCOM_TRUNCATE;
  // DELETE events are raised for every table of the statement, also the
  // ones it only reads: we check the tables it writes.
  bool written = truncate;
  for (Table_ref *t = lex != nullptr ? lex->query_tables : nullptr;
       t != nullptr && !written; t = t->next_global) {
    if (t->db == nullptr || t->table_name == nullptr) continue;
    if (db == t->db && table == t->table_name &&
        t->lock_descriptor().type >= TL_WRITE_ALLOW_WRITE)
      written = true;
  }
  if (!written) return 0;
  const std::string full = db + "." + table;
  const std::string tail =
      ": the DuckDB copy of " + full +
      " follows the binary log and would silently differ from InnoDB. Change "
      "it with the session default, or unload the copy first";
  if ((thd->variables.option_bits & OPTION_BIN_LOG) == 0)
    return stop(thd, "sql_log_bin = 0: this change to " + full +
                         " would not be written to the binary log" + tail);
  if (truncate) return 0;
  if (thd->variables.binlog_format != BINLOG_FORMAT_ROW)
    return stop(thd, "binlog_format is not ROW: this change to " + full +
                         " would be logged as a statement" + tail);
  if (thd->variables.binlog_row_image != BINLOG_ROW_IMAGE_FULL)
    return stop(thd, "binlog_row_image is not FULL: this change to " + full +
                         " would be logged without all its columns" + tail);
  return 0;
}

// The first name in single quotes in a server message ('duckdb_x'), as the
// user wrote it; empty if there is none.
std::string quoted_name(const char *message) {
  const std::string text = message != nullptr ? message : "";
  const size_t open = text.find('\'');
  const size_t close =
      open == std::string::npos ? open : text.find('\'', open + 1);
  if (close == std::string::npos) return "";
  return text.substr(open + 1, close - open - 1);
}

bool is_our_variable(const std::string &name) {
  if (name.size() < 7) return false;
  std::string prefix;
  for (size_t i = 0; i < 7; i++)
    prefix += static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
  return prefix == "duckdb_";
}

// Calls f on every condition of the current statement, in the statement's
// diagnostics area and in the one below it (during the post-parse event the
// server has pushed one for the plugin on top of the statement's,
// invoke_post_parse_rewrite_plugins); stops at the first non-zero result.
template <class F>
int for_each_condition(THD *thd, F f) {
  const Diagnostics_area *areas[] = {thd->get_stmt_da(),
                                     thd->get_stacked_da()};
  for (const Diagnostics_area *da : areas) {
    if (da == nullptr) continue;
    Diagnostics_area::Sql_condition_iterator it = da->sql_conditions();
    const Sql_condition *cond;
    while ((cond = it++) != nullptr)
      if (const int r = f(*cond)) return r;
  }
  return 0;
}

// SET_VAR on our variables (DWL#16): a hint on a duckdb_ variable either
// applies or the statement fails. The server never fails a statement for a
// hint: it ignores the hint with a warning and the statement runs with the
// session value, e.g. live rows only where the hint asked for
// duckdb_history_scope=FULL. Two checks, at the two moments a hint can be
// dropped.
//
// 1. At parse (post-parse event, check_ignored_hints). Percona Server lets
// SET_VAR set plugin variables; upstream MySQL does not: it ignores the hint
// (ER_NOT_HINT_UPDATABLE_VARIABLE, sql/parse_tree_hints.cc). A misspelled
// name (ER_UNRESOLVED_HINT_NAME) is ignored the same way on both servers. We
// stop the statement before it runs (dispatch_sql_command and
// Prepared_statement::prepare check for an error after this event), so a
// PREPARE fails as well. The warnings are the parser's: parse_sql() clears
// the statement's diagnostics area, copies them in and sets
// DA_KEEP_PARSE_ERROR. Without that mark the area may still hold the
// previous statement's warnings (kept for SHOW WARNINGS), not ours to judge.
int check_ignored_hints(THD *thd) {
  if (thd->system_thread != NON_SYSTEM_THREAD) return 0;
  if (thd->lex == nullptr || thd->lex->keep_diagnostics != DA_KEEP_PARSE_ERROR)
    return 0;
  return for_each_condition(thd, [thd](const Sql_condition &cond) {
    const uint err = cond.mysql_errno();
    if (err != ER_NOT_HINT_UPDATABLE_VARIABLE && err != ER_UNRESOLVED_HINT_NAME)
      return 0;
    const std::string name = quoted_name(cond.message_text());
    if (!is_our_variable(name)) return 0;
    if (err == ER_UNRESOLVED_HINT_NAME)
      return stop(thd, "SET_VAR names " + name +
                           ", which is not a variable: the hint would be "
                           "ignored and the statement would run with the "
                           "session values");
    return stop(thd, "SET_VAR cannot set " + name +
                         " on this server (MySQL does not let SET_VAR set "
                         "plugin variables): the statement would run with "
                         "the session value; use SET SESSION " +
                         name + " = ... before the statement");
  });
}

// 2. When the hints are applied (Percona Server: Sys_var_hint::update_vars,
// sql/opt_hints.cc, at the start of execution, before the tables are
// opened). A value the variable's check refuses is dropped there, its error
// turned into a warning: duckdb_history_scope=FULL without the
// DUCKDB_HISTORY_READER privilege (ER_SPECIFIC_ACCESS_DENIED_ERROR, which
// names the privilege, not the variable), or a wrong value or type for a
// duckdb_ variable (ER_WRONG_VALUE_FOR_VAR, ER_WRONG_TYPE_FOR_VAR, which
// name it). The list of applied hints is private to the server, so we look
// for these warnings at the statement's first table access. At that point
// the diagnostics area holds only the current statement's conditions
// (mysql_execute_command clears it, except for the parser's own), and the
// statement has not read anything yet.
int check_unapplied_hints(THD *thd) {
  if (thd->system_thread != NON_SYSTEM_THREAD) return 0;
  return for_each_condition(thd, [thd](const Sql_condition &cond) {
    const uint err = cond.mysql_errno();
    if (err == ER_SPECIFIC_ACCESS_DENIED_ERROR) {
      const char *text = cond.message_text();
      if (text == nullptr || strstr(text, "DUCKDB_HISTORY_READER") == nullptr)
        return 0;
      return stop(thd, "SET_VAR(duckdb_history_scope = FULL) needs the "
                       "DUCKDB_HISTORY_READER privilege: without it the hint "
                       "is not applied and the statement would read live "
                       "rows only");
    }
    if (err != ER_WRONG_VALUE_FOR_VAR && err != ER_WRONG_TYPE_FOR_VAR)
      return 0;
    const std::string name = quoted_name(cond.message_text());
    if (!is_our_variable(name)) return 0;
    return stop(thd, "SET_VAR could not set " + name + " (" +
                         cond.message_text() +
                         "): the statement would run with the session value");
  });
}

// DWL#17 17b: a history copy holds rows that exist nowhere else, and a
// crash may only lose what InnoDB and the binary log lose together. While
// history copies exist, SET GLOBAL / PERSIST / PERSIST_ONLY of sync_binlog
// or innodb_flush_log_at_trx_commit must set the constant 1. The event
// carries the text of the value expression (set_var::check), so we accept
// the literal 1 (the server refuses a quoted one for these numeric
// variables before the event) and refuse anything else, expressions and
// variables included: we cannot evaluate them here, and in doubt we keep
// the history safe. SET ... = DEFAULT raises no event (its value is 1).
bool durable_value_text(const MYSQL_LEX_CSTRING &value) {
  std::string text(value.str == nullptr ? "" : value.str,
                   value.str == nullptr ? 0 : value.length);
  const auto first = text.find_first_not_of(" \t");
  if (first == std::string::npos) return false;
  text = text.substr(first, text.find_last_not_of(" \t") - first + 1);
  return text == "1";
}

int on_global_variable_set(THD *thd, const mysql_event_global_variable *ev) {
  if (ev->event_subclass != MYSQL_AUDIT_GLOBAL_VARIABLE_SET) return 0;
  if (ev->variable_name.str == nullptr) return 0;
  const std::string name(ev->variable_name.str, ev->variable_name.length);
  if (native_strcasecmp(name.c_str(), "sync_binlog") != 0 &&
      native_strcasecmp(name.c_str(), "innodb_flush_log_at_trx_commit") != 0)
    return 0;
  if (durable_value_text(ev->variable_value)) return 0;
  const std::string history = Registry::instance().first_history_copy();
  if (history.empty()) return 0;
  return stop(thd, "duckdb_guard: " + name +
                       " must stay 1 while history copies exist (" + history +
                       " is one): with another value a crash can lose "
                       "history that exists only in DuckDB");
}

int guard_notify(MYSQL_THD thd, mysql_event_class_t event_class,
                 const void *event) {
  if (thd == nullptr) return 0;
  if (event_class == MYSQL_AUDIT_GLOBAL_VARIABLE_CLASS) {
    try {
      return on_global_variable_set(
          thd, static_cast<const mysql_event_global_variable *>(event));
    } catch (...) {
      my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
               "duckdb_guard: internal error while checking the statement");
      return 1;
    }
  }
  if (event_class == MYSQL_AUDIT_QUERY_CLASS) {
    try {
      on_statement_end(thd, static_cast<const mysql_event_query *>(event));
    } catch (...) {
      // Never affect the (committed) DDL.
    }
    return 0;
  }
  if (event_class == MYSQL_AUDIT_PARSE_CLASS) {
    // The plugin's internal statements (refresh after DDL) write only to
    // DuckDB and run with sql_log_bin=0: let them pass read_only and
    // super_read_only as the replication applier does
    // (check_readonly(), sql/auth/sql_authorization.cc). The server clears
    // the flag at the start of each statement (THD::reset_for_next_command);
    // pre-parse comes after that and before the check.
    const auto *ev = static_cast<const mysql_event_parse *>(event);
    if (ev->event_subclass == MYSQL_AUDIT_PARSE_POSTPARSE) {
      try {
        return check_ignored_hints(thd);
      } catch (...) {
        my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
                 "duckdb_guard: internal error while checking the statement");
        return 1;
      }
    }
    try {
      if (ev->event_subclass == MYSQL_AUDIT_PARSE_PREPARSE) {
        if (is_internal_session(thd))
          thd->set_skip_readonly_check();
        else if (thd->system_thread == NON_SYSTEM_THREAD)
          wait_for_ddl_refresh(thd);  // T0: the statement after a DDL
      }
    } catch (...) {
    }
    return 0;
  }
  if (event_class != MYSQL_AUDIT_TABLE_ACCESS_CLASS) return 0;
  const auto *ev = static_cast<const mysql_event_table_access *>(event);
  if (ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_READ &&
      ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_INSERT &&
      ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_UPDATE &&
      ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_DELETE)
    return 0;
  try {
    if (check_unapplied_hints(thd)) return 1;
    if (ev->event_subclass != MYSQL_AUDIT_TABLE_ACCESS_READ &&
        check_logged_write(thd, ev))
      return 1;
    if (ev->event_subclass == MYSQL_AUDIT_TABLE_ACCESS_INSERT)
      return on_history_view_insert(thd, ev);
    return on_table_access(thd, ev);
  } catch (...) {
    // Never let an exception reach the server; refuse the statement.
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "duckdb_guard: internal error while checking the statement");
    return 1;
  }
}

}  // namespace

st_mysql_audit guard_descriptor = {
    MYSQL_AUDIT_INTERFACE_VERSION,
    nullptr,
    guard_notify,
    {0, 0,
     static_cast<unsigned long>(MYSQL_AUDIT_PARSE_PREPARSE |
                                MYSQL_AUDIT_PARSE_POSTPARSE),
     0,
     static_cast<unsigned long>(MYSQL_AUDIT_TABLE_ACCESS_READ |
                                MYSQL_AUDIT_TABLE_ACCESS_INSERT |
                                MYSQL_AUDIT_TABLE_ACCESS_UPDATE |
                                MYSQL_AUDIT_TABLE_ACCESS_DELETE),
     static_cast<unsigned long>(MYSQL_AUDIT_GLOBAL_VARIABLE_SET), 0, 0, 0, static_cast<unsigned long>(MYSQL_AUDIT_QUERY_STATUS_END), 0,
     0}};

int guard_init(MYSQL_PLUGIN) {
  g_active = true;
  return 0;
}

int guard_deinit(MYSQL_PLUGIN) {
  g_active = false;
  return 0;
}

bool guard_active() { return g_active; }

void guard_forget(THD *thd) {
  try {
    {
      std::lock_guard<std::mutex> guard(g_marks_mutex);
      g_marks.erase(thd);
    }
    std::lock_guard<std::mutex> guard(g_ddl_mutex);
    g_pending_ddl.erase(thd);
  } catch (...) {
  }
}

GuardStatus guard_status() {
  GuardStatus s;
  s.forced = g_forced;
  s.rejected = g_rejected;
  return s;
}

}  // namespace duckdb_se
