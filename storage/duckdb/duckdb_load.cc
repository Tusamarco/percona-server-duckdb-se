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

#include "storage/duckdb/duckdb_load.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "my_rapidjson_size_t.h"  // must precede the rapidjson headers

#include <rapidjson/document.h>

#include "my_bitmap.h"
#include "my_sys.h"
#include "scope_guard.h"
#include "mysqld_error.h"
#include "sql/derror.h"
#include "sql/field.h"
#include "sql/handler.h"
#include "sql/binlog.h"  // mysql_bin_log, Log_info, opt_binlog_order_commits
#include "sql/mysqld.h"  // opt_bin_log, binlog_row_metadata, global_system_variables
#include "sql/rpl_log_encryption.h"  // rpl_encryption
#include "sql/rpl_gtid.h"
#include "sql/dd/cache/dictionary_client.h"
#include "sql/dd/types/table.h"
#include "sql/key.h"
#include "sql/mdl.h"
#include "sql/sql_alter.h"  // Alter_info
#include "sql/sql_class.h"
#include "sql/sql_error.h"
#include "sql/sql_lex.h"
#include "sql/system_variables.h"
#include "sql/table.h"
#include "storage/duckdb/duckdb_binlog_reader.h"  // expiry_warning
#include "storage/duckdb/duckdb_collation.h"
#include "storage/duckdb/duckdb_crash.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_history_requests.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_offload.h"  // memory_limit_bytes
#include "storage/duckdb/duckdb_session.h"  // is_internal_session
#include "storage/duckdb/duckdb_progress.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_types.h"
#include "storage/duckdb/ha_duckdb.h"

namespace duckdb_se {

namespace {

bool report(const std::string &msg) {
  my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0), msg.c_str());
  return true;
}

void warn(THD *thd, const std::string &msg) {
  push_warning_printf(thd, Sql_condition::SL_WARNING,
                      ER_SECONDARY_ENGINE_PLUGIN,
                      ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN), msg.c_str());
}

// "db.table" or "table" (default database).
bool parse_table_name(const std::string &spec, const std::string &default_db,
                      std::string *db, std::string *table) {
  const size_t dot = spec.find('.');
  if (dot == std::string::npos) {
    *db = default_db;
    *table = spec;
  } else {
    *db = spec.substr(0, dot);
    *table = spec.substr(dot + 1);
  }
  return db->empty() || table->empty() ||
         table->find('.') != std::string::npos;
}

// DWL#17 17b: with innodb_flush_log_at_trx_commit other than 1, a crash
// can lose from InnoDB transactions that the binary log, and so DuckDB,
// already has.
// A value we cannot read counts as not durable: we never guess in favour of
// a setting that can lose history.
bool innodb_durable() {
  unsigned long value = 0;
  return innodb_flush_log_at_trx_commit(&value) && value == 1;
}

// Change propagation (DWL#4) reads the binlog, so the load requires the
// settings it depends on.
bool check_binlog_settings(THD *thd, bool retain_history, std::string *err) {
  if (!opt_bin_log)
    *err = "SECONDARY_LOAD requires log_bin=ON";
  else if (global_system_variables.binlog_format != BINLOG_FORMAT_ROW)
    *err = "SECONDARY_LOAD requires binlog_format=ROW";
  else if (global_system_variables.binlog_row_image != BINLOG_ROW_IMAGE_FULL)
    *err = "SECONDARY_LOAD requires binlog_row_image=FULL";
  else if (binlog_row_metadata != BINLOG_ROW_METADATA_FULL)
    *err = "SECONDARY_LOAD requires binlog_row_metadata=FULL";
  else if (global_gtid_mode.get() != Gtid_mode::ON)
    *err = "SECONDARY_LOAD requires gtid_mode=ON";
  else if (rpl_encryption.is_enabled())
    *err = "SECONDARY_LOAD requires binlog_encryption=OFF in this version";
  // The applier reads a transaction after its InnoDB commit (after_commit);
  // only with binlog_order_commits=ON are commits in binary log order.
  else if (!opt_binlog_order_commits)
    *err = "SECONDARY_LOAD requires binlog_order_commits=ON";
  // With sync_binlog=1 (and innodb_flush_log_at_trx_commit=1) a transaction
  // in the binary log is never lost by InnoDB after a crash, so DuckDB never
  // keeps a transaction InnoDB does not have. History tables hold data that
  // exists nowhere else, so for them it is required.
  else if (sync_binlog_period != 1 && retain_history)
    *err = "SECONDARY_LOAD of a table with retain_history requires "
           "sync_binlog=1";
  else if (retain_history && !innodb_durable())
    *err = "SECONDARY_LOAD of a table with retain_history requires "
           "innodb_flush_log_at_trx_commit=1";
  else {
    const std::string expiry = BinlogReader::expiry_warning();
    if (!expiry.empty())
      push_warning_printf(thd, Sql_condition::SL_WARNING,
                          ER_SECONDARY_ENGINE_PLUGIN,
                          ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN),
                          expiry.c_str());
    if (sync_binlog_period != 1)
      push_warning_printf(thd, Sql_condition::SL_WARNING,
                          ER_SECONDARY_ENGINE_PLUGIN,
                          ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN),
                          "sync_binlog is not 1: after a crash DuckDB may "
                          "contain changes that InnoDB rolled back");
    return false;
  }
  return true;
}

// SECONDARY_ENGINE_ATTRIBUTE: a JSON object with retain_history (boolean),
// adopt_history_from ("db.table" or "table", DWL#3 step 3b) and
// history_undo_days (a positive integer, DWL#8 undo) and cluster_by (a
// column name, DWL#24 24b).
bool parse_attributes(const TABLE_SHARE &share, bool *retain_history,
                      std::string *adopt_from, unsigned *undo_days,
                      std::string *cluster_by, std::string *err) {
  *retain_history = false;
  adopt_from->clear();
  *undo_days = 0;
  cluster_by->clear();
  const LEX_CSTRING &attr = share.secondary_engine_attribute;
  if (attr.length == 0) return false;
  rapidjson::Document doc;
  doc.Parse(attr.str, attr.length);
  if (doc.HasParseError() || !doc.IsObject()) {
    *err = "SECONDARY_ENGINE_ATTRIBUTE must be a JSON object";
    return true;
  }
  for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it) {
    const std::string key = it->name.GetString();
    if (key == "retain_history" && it->value.IsBool()) {
      *retain_history = it->value.GetBool();
    } else if (key == "adopt_history_from" && it->value.IsString() &&
               it->value.GetStringLength() > 0) {
      *adopt_from = it->value.GetString();
    } else if (key == "history_undo_days" && it->value.IsUint() &&
               it->value.GetUint() > 0) {
      *undo_days = it->value.GetUint();
    } else if (key == "cluster_by" && it->value.IsString() &&
               it->value.GetStringLength() > 0) {
      *cluster_by = it->value.GetString();
    } else {
      *err = "unknown or invalid SECONDARY_ENGINE_ATTRIBUTE key '" + key + "'";
      return true;
    }
  }
  return false;
}

std::string executed_gtid_set() {
  char *buf = nullptr;
  // to_string() needs the write lock of global_tsid_lock; with need_lock=true
  // it takes and releases it itself, as the server does for @@gtid_executed.
  gtid_state->get_executed_gtids()->to_string(&buf, true);
  std::string set = buf != nullptr ? buf : "";
  my_free(buf);
  return set;
}

std::string lake_table(const std::string &db, const std::string &table) {
  return "lake." + quote_ident(db) + "." + quote_ident(table);
}

std::string registry_where(const std::string &db, const std::string &table) {
  return " WHERE db = " + quote_literal(db) +
         " AND tbl = " + quote_literal(table);
}

// Drops a copy and its registry row in one DuckDB transaction; the caller
// holds apply_mutex.
bool drop_copy(Lake::Connection &con, const std::string &db,
               const std::string &table, std::string *err) {
  std::string ignored;
  if (con.run("BEGIN TRANSACTION", err) ||
      con.run("DROP TABLE IF EXISTS " + lake_table(db, table), err) ||
      con.run("DELETE FROM lake.__mysql.tables" + registry_where(db, table),
              err) ||
      con.run("COMMIT", err)) {
    con.execute_cleanup(
        [](duckdb_connection c, std::string *e) {
          return run_sql(c, "ROLLBACK", e);
        },
        &ignored);
    return true;
  }
  Registry::instance().remove(db, table);
  return false;
}

// Whether the MySQL table exists, read from the data dictionary under a
// short metadata lock (the dictionary requires one).
bool mysql_table_exists(THD *thd, const std::string &db,
                        const std::string &table, bool *exists,
                        std::string *err) {
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::TABLE, db.c_str(), table.c_str(),
                   MDL_SHARED_HIGH_PRIO, MDL_EXPLICIT);
  if (thd->mdl_context.acquire_lock(&request,
                                    thd->variables.lock_wait_timeout)) {
    *err = "cannot lock " + db + "." + table;
    return true;
  }
  auto release = create_scope_guard(
      [&] { thd->mdl_context.release_lock(request.ticket); });
  const dd::cache::Dictionary_client::Auto_releaser releaser(
      thd->dd_client());
  const dd::Table *found = nullptr;
  if (thd->dd_client()->acquire(dd::String_type(db.c_str()),
                                dd::String_type(table.c_str()), &found)) {
    *err = "cannot read the data dictionary for " + db + "." + table;
    return true;
  }
  *exists = found != nullptr;
  return false;
}

// Suffix of the table a load builds before its swap (T1); a leftover one
// (crash between T1 and T2) is dropped when the lake opens.
constexpr const char *kBuildSuffix = "__duckdb_build";
// DWL#13 step 4: the table duckdb_rewrite_copy() builds.
constexpr const char *kRewriteSuffix = "__duckdb_rewrite";

// Refresh requests from the binlog reader (DWL#4 step 4d).
std::mutex g_refresh_mutex;
struct RefreshRequest {
  ColumnRenames renames;
  RefreshFrom from;  // DWL#11 11c-1
  ColumnOps ops;     // DWL#11 11d: empty, a rebuild
  // DWL#11 11c-2: the reader asks for the change in place only; a rebuild
  // goes to the refresh worker (rebuild_needed()).
  bool in_place_only{false};
};
std::map<std::pair<std::string, std::string>, RefreshRequest> g_refresh;
// Refreshes done in place (DWL#11 11d), until the reader asks.
std::set<std::pair<std::string, std::string>> g_in_place_done;
// In-place-only requests that need a rebuild (DWL#11 11c-2), until the
// reader asks.
std::set<std::pair<std::string, std::string>> g_rebuild_needed;

// Attribute-only changes (DWL#8): ALTER TABLE ... SECONDARY_ENGINE_ATTRIBUTE
// alone, read by the binlog reader; applied without a refresh when
// retain_history does not change.
std::mutex g_attribute_mutex;
std::map<std::pair<std::string, std::string>, RefreshFrom> g_attribute_only;

// Consistency check requests (DWL#10 step 10c, duckdb_check_copy()).
std::mutex g_check_mutex;
std::set<std::pair<std::string, std::string>> g_check;

bool take_check(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_check_mutex);
  return g_check.erase({db, table}) > 0;
}

bool take_attribute_update(const std::string &db, const std::string &table,
                           RefreshFrom *from) {
  std::lock_guard<std::mutex> guard(g_attribute_mutex);
  auto it = g_attribute_only.find({db, table});
  if (it == g_attribute_only.end()) return false;
  *from = std::move(it->second);
  g_attribute_only.erase(it);
  return true;
}

bool take_refresh(const std::string &db, const std::string &table,
                  ColumnRenames *renames, RefreshFrom *from, ColumnOps *ops,
                  bool *in_place_only = nullptr) {
  std::lock_guard<std::mutex> guard(g_refresh_mutex);
  auto it = g_refresh.find({db, table});
  if (it == g_refresh.end()) return false;
  *renames = std::move(it->second.renames);
  *from = std::move(it->second.from);
  *ops = std::move(it->second.ops);
  if (in_place_only != nullptr) *in_place_only = it->second.in_place_only;
  g_refresh.erase(it);
  return true;
}

// Creates the lake schema of a database in a transaction of its own (no
// transaction open on c). Inside a load's T1, loads running at once into a
// database without a schema all created it: DuckDB commits one and fails
// the others ("Catalog write-write conflict on create"). Here a loser of
// that race tries again and finds the schema (IF NOT EXISTS).
bool ensure_lake_schema(duckdb_connection c, const std::string &db,
                        std::string *err) {
  const std::string sql = "CREATE SCHEMA IF NOT EXISTS lake." + quote_ident(db);
  for (int attempt = 0; attempt < 3; attempt++)
    if (!run_sql(c, sql, err)) return false;
  return true;
}

// Column names of a lake table.
bool lake_columns(duckdb_connection c, const std::string &db,
                  const std::string &table, std::set<std::string> *names,
                  std::string *err) {
  duckdb_result res;
  const std::string sql =
      "SELECT column_name FROM duckdb_columns() WHERE database_name = 'lake' "
      "AND schema_name = " +
      quote_literal(db) + " AND table_name = " + quote_literal(table);
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *msg = duckdb_result_error(&res);
    *err = msg != nullptr ? msg : "cannot read the DuckDB table columns";
    duckdb_destroy_result(&res);
    return true;
  }
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    char *v = duckdb_value_varchar(&res, 0, r);
    if (v != nullptr) names->insert(v);
    duckdb_free(v);
  }
  duckdb_destroy_result(&res);
  return false;
}

// Foreign keys. Since 9.x MySQL runs foreign key checks and cascades in the
// SQL layer by default (innodb_native_foreign_keys=OFF,
// sql/sql_foreign_key_constraint.cc): a cascaded DELETE, UPDATE or SET NULL
// changes the child rows through the handler and writes them to the binary
// log as row events (verified), so the applier sees every change and any
// foreign key is fine. With innodb_native_foreign_keys=ON InnoDB applies
// cascades itself and does not log them: a table whose rows a cascade can
// change (the child of a CASCADE / SET NULL / SET DEFAULT key) would miss
// changes. Parent tables and RESTRICT / NO ACTION children are fine either
// way. Returns the reason to refuse, or "".
std::string cascading_foreign_key(const TABLE_SHARE &share) {
  if (!innodb_native_foreign_keys) return "";
  auto cascades = [](dd::Foreign_key::enum_rule r) {
    return r == dd::Foreign_key::RULE_CASCADE ||
           r == dd::Foreign_key::RULE_SET_NULL ||
           r == dd::Foreign_key::RULE_SET_DEFAULT;
  };
  for (uint i = 0; i < share.foreign_keys; i++) {
    const TABLE_SHARE_FOREIGN_KEY_INFO &fk = share.foreign_key[i];
    if (cascades(fk.delete_rule) || cascades(fk.update_rule))
      return std::string("foreign key ") + fk.fk_name.str +
             " has a cascading action (CASCADE / SET NULL / SET DEFAULT) and "
             "innodb_native_foreign_keys=ON: InnoDB does not write cascaded "
             "changes to the binary log, so the DuckDB copy would miss them";
  }
  return "";
}

// Archived rows of the old copy into the new one: columns by name (following
// renames), converted with CAST to the new types; columns new to the table
// are NULL in archived rows (they did not exist then). A value that cannot be
// converted is an error: the refresh fails and nothing changes. The old copy
// may be in another schema (adopt_history_from). order_by: an ORDER BY clause
// over the select list, for a clustered copy (DWL#24 24b), or "". A
// clustered copy is sorted in runs of run_rows rows of the old copy (rowid
// ranges), so no sort needs more than a run of memory; *runs: the runs that
// had archived rows.
bool copy_archived_rows(duckdb_connection c, const std::string &old_db,
                        const std::string &old_table, const std::string &db,
                        const std::string &new_table,
                        const std::vector<std::pair<std::string, std::string>>
                            &new_columns,
                        const ColumnRenames &renames, size_t weight_columns,
                        const std::vector<Field *> &indexed,
                        const std::string &order_by,
                        unsigned long long run_rows, unsigned long long *runs,
                        std::string *err, const std::string &where = "",
                        const std::string &archived_at = "") {
  if (runs != nullptr) *runs = 0;
  // DWL#17 17a: other rows of the old copy (live rows a statement removed),
  // with their archive time.
  const std::string filter =
      where.empty() ? "t.\"__archived_at\" IS NOT NULL" : where;
  std::set<std::string> old_columns;
  if (lake_columns(c, old_db, old_table, &old_columns, err)) return true;
  std::string select;
  std::map<std::string, std::string> value_of;  // new column -> its value SQL
  for (const auto &[column, type] : new_columns) {
    std::string source = column;
    for (const auto &[from, to] : renames)
      if (to == column) source = from;
    if (!select.empty()) select += ", ";
    std::string v =
        old_columns.count(source) > 0
            ? "CAST(t." + quote_ident(source) + " AS " + type + ")"
            : "NULL";
    value_of[column] = v;
    // A SET value written again in the current element order (its bitmask
    // below is computed from the same elements).
    for (Field *f : indexed)
      if (f->real_type() == MYSQL_TYPE_SET && column == f->field_name &&
          set_value_from_value_sql(*f, value_of[column], &v, err))
        return true;
    select += v;
  }
  select += archived_at.empty() ? ", t.\"__archived_at\""
                                : ", " + archived_at;
  // Weights are recomputed after the copy (backfill_archived_weights): the
  // collation may have changed, and older copies have none.
  for (size_t i = 0; i < weight_columns; i++) select += ", NULL";
  // ENUM / SET index from the archived value with the current definition
  // (a value no longer in it gets 0).
  for (Field *f : indexed) {
    std::string idx;
    if (index_from_value_sql(*f, "CAST(" + value_of[f->field_name] +
                                     " AS VARCHAR)",
                             &idx, err))
      return true;
    select += ", " + idx;
  }
  const std::string insert = "INSERT INTO " + lake_table(db, new_table) +
                             " SELECT " + select + " FROM " +
                             lake_table(old_db, old_table) +
                             " AS t WHERE " + filter;
  if (order_by.empty() || run_rows == 0) return run_sql(c, insert, err);
  std::string max_rowid, count;
  const std::string run = "(t.rowid // " + std::to_string(run_rows) + ")";
  if (query_value_sql(c,
                      "SELECT max(rowid) FROM " +
                          lake_table(old_db, old_table),
                      &max_rowid, err) ||
      query_value_sql(c,
                      "SELECT count(DISTINCT " + run + ") FROM " +
                          lake_table(old_db, old_table) +
                          " AS t WHERE " + filter,
                      &count, err))
    return true;
  if (runs != nullptr && !count.empty()) *runs = std::stoull(count);
  if (max_rowid.empty()) return false;  // the old copy is empty
  const unsigned long long last = std::stoull(max_rowid) / run_rows;
  for (unsigned long long r = 0; r <= last; r++)
    if (run_sql(c,
                insert + " AND " + run + " = " + std::to_string(r) + order_by,
                err))
      return true;
  return false;
}

// DWL#17 17a: whether a row that one of the removal statements [lo, hi]
// removed is archived: when one of them was tagged duckdb_avoid_purge, with
// the time of the first tagged one. Tagged and untagged together: we cannot
// tell which removed it, so we keep it (mixed).
struct RemovalDecision {
  bool archive{false};
  bool mixed{false};
  unsigned long long time{0};
};
RemovalDecision decide_removal(const BinlogReader::DdlReplay &replay,
                               size_t lo, size_t hi) {
  RemovalDecision d;
  bool untagged = false;
  for (size_t i = lo; i <= hi && i < replay.removals.size(); i++) {
    if (replay.removals[i].tagged) {
      if (!d.archive) d.time = replay.removals[i].time;
      d.archive = true;
    } else {
      untagged = true;
    }
  }
  d.mixed = d.archive && untagged;
  return d;
}

std::atomic<unsigned long long> g_ddl_mixed_windows{0};

// DWL#17 17a: the rows statements removed without row events (TRUNCATE
// TABLE, DROP / TRUNCATE PARTITION) while the refresh of a history copy
// waited, archived in the build table (the load's T1, before its commit).
// old: the old copy (still in place), build: the build table, filled with
// InnoDB's rows and the purges read back. old_pk / new_pk: the primary key
// columns of each, same order. *archived: rows archived; *mixed: some were
// kept because tagged and untagged statements both may have removed them.
bool archive_ddl_removed(
    duckdb_connection c, const std::string &db, const std::string &old_table,
    const std::string &build, const BinlogReader::DdlReplay &replay,
    const std::vector<std::pair<std::string, std::string>> &column_types,
    const ColumnRenames &renames, size_t weight_columns,
    const std::vector<Field *> &indexed,
    const std::vector<std::string> &old_pk,
    const std::vector<std::string> &new_pk, unsigned long long *archived,
    bool *mixed, std::string *err) {
  *archived = 0;
  *mixed = false;
  if (replay.removals.empty() ||
      std::none_of(replay.removals.begin(), replay.removals.end(),
                   [](const auto &r) { return r.tagged; }))
    return false;
  // The rows are matched by primary key: a key changed in the same refresh
  // cannot be matched, so we refuse; the copy is kept as it is (stale), no
  // archived row lost.
  // The old key's columns under their new names, in the old key's order.
  std::vector<std::string> mapped;
  for (std::string col : old_pk) {
    for (const auto &[from, to] : renames)
      if (from == col) col = to;
    mapped.push_back(col);
  }
  {
    std::vector<std::string> a = mapped, b = new_pk;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b || b.empty()) {
      *err = "rows removed by a statement tagged duckdb_avoid_purge (TRUNCATE "
             "or DROP / TRUNCATE PARTITION) and a primary key change in the "
             "same refresh: the removed rows cannot be told apart, so the "
             "copy is kept as it was, with every archived row; load it again "
             "to follow the table";
      return true;
    }
  }
  const std::string target = lake_table(db, build);
  const std::string touched = build + "__rm_touched";
  const std::string old_keys = build + "__rm_old";
  const std::string present = build + "__rm_present";
  auto match = [&](const std::string &a, const std::vector<std::string> &acols,
                   const std::string &b, const std::vector<std::string> &bcols) {
    std::string on;
    for (size_t i = 0; i < acols.size(); i++)
      on += (on.empty() ? "" : " AND ") + a + "." + quote_ident(acols[i]) +
            " = " + b + "." + quote_ident(bcols[i]);
    return on;
  };
  std::string new_cols;
  for (const std::string &col : new_pk)
    new_cols += (new_cols.empty() ? "" : ", ") + quote_ident(col);
  auto drop_helpers = [&](std::string *e) {
    return run_sql(c, "DROP TABLE IF EXISTS " + lake_table(db, touched), e) ||
           run_sql(c, "DROP TABLE IF EXISTS " + lake_table(db, old_keys), e) ||
           run_sql(c, "DROP TABLE IF EXISTS " + lake_table(db, present), e);
  };
  // Candidates appended through the binlog-row appender, grouped by their
  // Table_map (the columns are mapped by name).
  using Candidates = std::vector<BinlogReader::DdlReplay::Candidate>;
  auto append = [&](const std::string &table, const Candidates &cands,
                    const std::function<bool(const Candidates::value_type &,
                                             unsigned long long *)> &take,
                    unsigned long long *count) {
    size_t i = 0;
    while (i < cands.size()) {
      const TableInfo *info = cands[i].info.get();
      std::vector<ArchivedRow> rows;
      for (; i < cands.size() && cands[i].info.get() == info; i++) {
        unsigned long long time = 0;
        if (take(cands[i], &time)) rows.push_back({cands[i].row, time});
      }
      if (count != nullptr) *count += rows.size();
      if (append_archived_rows(c, *info, db, table, rows, err)) return true;
    }
    return false;
  };
  if (drop_helpers(err) ||
      run_sql(c,
              "CREATE TABLE " + lake_table(db, touched) + " AS SELECT " +
                  new_cols + " FROM " + target + " LIMIT 0",
              err) ||
      run_sql(c,
              "CREATE TABLE " + lake_table(db, old_keys) + " AS SELECT " +
                  new_cols + ", \"__archived_at\" FROM " + target + " LIMIT 0",
              err) ||
      run_sql(c,
              "CREATE TABLE " + lake_table(db, present) + " AS SELECT * FROM " +
                  target + " LIMIT 0",
              err))
    return true;
  auto note = [&](const RemovalDecision &d) {
    if (d.mixed) *mixed = true;
    return d.archive;
  };
  // Keys touched by row events: not compared below.
  if (append(touched, replay.touched,
             [](const auto &, unsigned long long *) { return true; }, nullptr))
    return true;
  // Keys no row event touched: removed if InnoDB no longer has them.
  const size_t last = replay.removals.size() - 1;
  const RemovalDecision all = decide_removal(replay, 0, last);
  if (note(all)) {
    const std::string where =
        "t.\"__archived_at\" IS NULL AND NOT EXISTS (SELECT 1 FROM " + target +
        " AS n WHERE n.\"__archived_at\" IS NULL AND " +
        match("n", mapped, "t", old_pk) + ") AND NOT EXISTS (SELECT 1 FROM " +
        lake_table(db, touched) + " AS k WHERE " +
        match("k", mapped, "t", old_pk) + ")";
    std::string count;
    if (query_value_sql(c,
                        "SELECT count(*) FROM " + lake_table(db, old_table) +
                            " AS t WHERE " + where,
                        &count, err) ||
        copy_archived_rows(c, db, old_table, db, build, column_types, renames,
                           weight_columns, indexed, "", 0, nullptr, err, where,
                           "make_timestamp(" + std::to_string(all.time) +
                               "::BIGINT)"))
      return true;
    if (!count.empty()) *archived += std::stoull(count);
  }
  // Old rows a later insert of their key proves removed: from the old copy.
  unsigned long long n_old = 0;
  if (append(old_keys, replay.removed_old,
             [&](const auto &cand, unsigned long long *time) {
               const RemovalDecision d =
                   decide_removal(replay, cand.lo, cand.hi);
               *time = d.time;
               return note(d);
             },
             &n_old))
    return true;
  if (n_old > 0) {
    const std::string k = lake_table(db, old_keys);
    const std::string where = "t.\"__archived_at\" IS NULL AND EXISTS (SELECT 1 FROM " +
                              k + " AS k WHERE " +
                              match("k", mapped, "t", old_pk) + ")";
    std::string count;
    if (query_value_sql(c,
                        "SELECT count(*) FROM " + lake_table(db, old_table) +
                            " AS t WHERE " + where,
                        &count, err) ||
        copy_archived_rows(c, db, old_table, db, build, column_types, renames,
                           weight_columns, indexed, "", 0, nullptr, err, where,
                           "(SELECT max(k.\"__archived_at\") FROM " + k +
                               " AS k WHERE " +
                               match("k", mapped, "t", old_pk) + ")"))
      return true;
    if (!count.empty()) *archived += std::stoull(count);
  }
  // Rows written in the window and removed by a later statement.
  auto take_decided = [&](const auto &cand, unsigned long long *time) {
    const RemovalDecision d = decide_removal(replay, cand.lo, cand.hi);
    *time = d.time;
    return note(d);
  };
  if (append(build, replay.removed_values, take_decided, archived))
    return true;
  // Rows present at the end of the window: removed if InnoDB does not have
  // their key.
  unsigned long long n_present = 0;
  if (append(present, replay.present_values, take_decided, &n_present))
    return true;
  if (n_present > 0) {
    const std::string p = lake_table(db, present);
    const std::string where =
        " WHERE NOT EXISTS (SELECT 1 FROM " + target +
        " AS n WHERE n.\"__archived_at\" IS NULL AND " +
        match("n", new_pk, "p", new_pk) + ")";
    std::string count;
    if (query_value_sql(c, "SELECT count(*) FROM " + p + " AS p" + where,
                        &count, err) ||
        run_sql(c, "INSERT INTO " + target + " SELECT p.* FROM " + p +
                       " AS p" + where,
                err))
      return true;
    if (!count.empty()) *archived += std::stoull(count);
  }
  if (drop_helpers(err)) return true;
  if (*mixed) g_ddl_mixed_windows++;
  return false;
}

// The weight columns of the archived rows (DWL#6 step A1), from their values:
// a weight depends only on the value and the collation, so we compute it once
// per distinct value and join on the value.
bool backfill_archived_weights(duckdb_connection c, const std::string &db,
                               const std::string &table,
                               const std::vector<Field *> &weighted,
                               std::string *err) {
  const std::string target = lake_table(db, table);
  for (Field *f : weighted) {
    const std::string col = quote_ident(f->field_name);
    const std::string wcol =
        quote_ident(std::string(kWeightPrefix) + f->field_name);
    duckdb_result res;
    const std::string sql = "SELECT DISTINCT " + col + " FROM " + target +
                            " WHERE \"__archived_at\" IS NOT NULL AND " + col +
                            " IS NOT NULL";
    if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
      const char *m = duckdb_result_error(&res);
      *err = m != nullptr ? m : "cannot read archived values";
      duckdb_destroy_result(&res);
      return true;
    }
    const idx_t rows = duckdb_row_count(&res);
    if (rows == 0) {
      duckdb_destroy_result(&res);
      continue;
    }
    if (run_sql(c,
                "CREATE OR REPLACE TEMP TABLE __duckdb_weights (v VARCHAR, w "
                "BLOB)",
                err)) {
      duckdb_destroy_result(&res);
      return true;
    }
    duckdb_appender app = nullptr;
    if (duckdb_appender_create_ext(c, "temp", "main", "__duckdb_weights",
                                   &app) == DuckDBError) {
      *err = duckdb_appender_error(app);
      duckdb_appender_destroy(&app);
      duckdb_destroy_result(&res);
      return true;
    }
    bool failed = false;
    for (idx_t r = 0; r < rows && !failed; r++) {
      char *v = duckdb_value_varchar(&res, 0, r);
      const std::string value = v != nullptr ? v : "";
      duckdb_free(v);
      std::string w;
      if (collation_weight_utf8(f->charset(), value, &w)) {
        *err = std::string("column ") + f->field_name +
               ": an archived value cannot be converted to its character set";
        failed = true;
        break;
      }
      failed = duckdb_append_varchar_length(app, value.data(), value.size()) ==
                   DuckDBError ||
               duckdb_append_blob(app, w.data(), w.size()) == DuckDBError ||
               duckdb_appender_end_row(app) == DuckDBError;
    }
    duckdb_destroy_result(&res);
    if (!failed && duckdb_appender_close(app) == DuckDBError) failed = true;
    if (failed && err->empty()) *err = duckdb_appender_error(app);
    duckdb_appender_destroy(&app);
    if (failed ||
        run_sql(c,
                "UPDATE " + target + " AS t SET " + wcol +
                    " = m.w FROM __duckdb_weights m WHERE t." + col +
                    " = m.v AND t.\"__archived_at\" IS NOT NULL",
                err))
      return true;
  }
  return false;
}

// Primary key column names, stored in lake.__mysql.tables.pk_columns.
constexpr char kNameSep = '\x1f';

std::string join_names(const std::vector<std::string> &names) {
  std::string out;
  for (const std::string &n : names) {
    if (!out.empty()) out += kNameSep;
    out += n;
  }
  return out;
}

std::string show_names(const std::vector<std::string> &names) {
  std::string out;
  for (const std::string &n : names) out += (out.empty() ? "" : ", ") + n;
  return "(" + out + ")";
}

std::vector<std::string> split_names(const std::string &joined) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= joined.size() && !joined.empty()) {
    size_t end = joined.find(kNameSep, start);
    if (end == std::string::npos) end = joined.size();
    out.push_back(joined.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

std::vector<std::string> primary_key_names(const TABLE &table) {
  std::vector<std::string> names;
  const KEY &pk = table.key_info[table.s->primary_key];
  for (unsigned i = 0; i < pk.user_defined_key_parts; i++)
    names.emplace_back(pk.key_part[i].field->field_name);
  return names;
}

// One value of a query, NULL as "".
bool query_text(duckdb_connection c, const std::string &sql, std::string *out,
                bool *is_null, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *msg = duckdb_result_error(&res);
    *err = msg != nullptr ? msg : "DuckDB query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  *is_null = duckdb_row_count(&res) == 0 || duckdb_value_is_null(&res, 0, 0);
  out->clear();
  if (!*is_null) {
    char *v = duckdb_value_varchar(&res, 0, 0);
    *out = v != nullptr ? v : "";
    duckdb_free(v);
  }
  duckdb_destroy_result(&res);
  return false;
}

// DuckDB's own name for a type (DECIMAL(12,2), VARCHAR, ...), so that the
// load's type strings and the stored ones compare equal when they are equal.
bool canonical_type(duckdb_connection c, const std::string &type,
                    std::string *out, std::string *err) {
  bool is_null;
  return query_text(c, "SELECT typeof(CAST(NULL AS " + type + "))", out,
                    &is_null, err);
}

// DWL#3 step 3b: a table takes over a history copy (adopt, reattach, resync)
// only if its structure is the same: the same columns by name, the same
// DuckDB type for each, the same primary key columns. Column order does not
// matter (columns are matched by name everywhere). Every difference is
// reported. true on a DuckDB error.
bool compare_history_structure(
    duckdb_connection c, const std::string &copy_db,
    const std::string &copy_table,
    const std::vector<std::pair<std::string, std::string>> &new_columns,
    const std::vector<std::string> &new_pk, std::vector<std::string> *diffs,
    std::string *err) {
  // Columns of the copy, with their types.
  duckdb_result res;
  const std::string sql =
      "SELECT column_name, data_type FROM duckdb_columns() WHERE "
      "database_name = 'lake' AND schema_name = " +
      quote_literal(copy_db) + " AND table_name = " +
      quote_literal(copy_table) +
      " AND column_name <> '__archived_at' AND column_name <> '__deleted_by' "
      "AND NOT starts_with(column_name, "
      "'__w_') AND NOT starts_with(column_name, '__n_') ORDER BY "
      "column_index";
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *msg = duckdb_result_error(&res);
    *err = msg != nullptr ? msg : "cannot read the history copy columns";
    duckdb_destroy_result(&res);
    return true;
  }
  std::map<std::string, std::string> copy_columns;
  std::vector<std::string> copy_order;
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    char *n = duckdb_value_varchar(&res, 0, r);
    char *t = duckdb_value_varchar(&res, 1, r);
    copy_columns[n != nullptr ? n : ""] = t != nullptr ? t : "";
    copy_order.emplace_back(n != nullptr ? n : "");
    duckdb_free(n);
    duckdb_free(t);
  }
  duckdb_destroy_result(&res);

  std::set<std::string> new_names;
  for (const auto &[name, type] : new_columns) {
    new_names.insert(name);
    auto it = copy_columns.find(name);
    if (it == copy_columns.end()) {
      diffs->push_back("column " + name +
                       ": in the new table, not in the history copy");
      continue;
    }
    std::string a, b;
    if (canonical_type(c, it->second, &a, err) ||
        canonical_type(c, type, &b, err))
      return true;
    if (a != b)
      diffs->push_back("column " + name + ": type " + a +
                       " in the history copy, " + b + " in the new table");
  }
  for (const std::string &name : copy_order) {
    if (new_names.count(name) > 0) continue;
    std::string count;
    bool is_null;
    if (query_text(c,
                   "SELECT count(" + quote_ident(name) + ") FROM " +
                       lake_table(copy_db, copy_table) +
                       " WHERE \"__archived_at\" IS NOT NULL",
                   &count, &is_null, err))
      return true;
    diffs->push_back("column " + name +
                     ": in the history copy, missing in the new table (" +
                     count + " archived values)");
  }

  // Primary key, as recorded at load (copies loaded before step 3b have none
  // until the applier records it).
  std::string stored;
  bool unknown;
  if (query_text(c,
                 "SELECT pk_columns FROM lake.__mysql.tables" +
                     registry_where(copy_db, copy_table),
                 &stored, &unknown, err))
    return true;
  if (unknown || stored.empty())
    diffs->push_back(
        "primary key: unknown for the history copy (loaded before step 3b "
        "and not changed since), cannot be compared with " +
        show_names(new_pk));
  else if (split_names(stored) != new_pk)
    diffs->push_back("primary key: " + show_names(split_names(stored)) +
                     " in the history copy, " + show_names(new_pk) +
                     " in the new table");
  return false;
}

}  // namespace

std::string gtid_executed_set() { return executed_gtid_set(); }

void request_refresh(const std::string &db, const std::string &table,
                     const ColumnRenames &renames, const RefreshFrom &from,
                     const ColumnOps &ops, bool in_place_only) {
  std::lock_guard<std::mutex> guard(g_refresh_mutex);
  g_refresh[{db, table}] = RefreshRequest{renames, from, ops, in_place_only};
}

bool rebuild_needed(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_refresh_mutex);
  return g_rebuild_needed.erase({db, table}) > 0;
}

bool took_in_place(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_refresh_mutex);
  return g_in_place_done.erase({db, table}) > 0;
}

void cancel_refresh(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_refresh_mutex);
  g_refresh.erase({db, table});
}

void request_check(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_check_mutex);
  g_check.insert({db, table});
}

void cancel_check(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_check_mutex);
  g_check.erase({db, table});
}

void request_attribute_update(const std::string &db, const std::string &table,
                              const RefreshFrom &from) {
  std::lock_guard<std::mutex> guard(g_attribute_mutex);
  g_attribute_only[{db, table}] = from;
}

void cancel_attribute_update(const std::string &db, const std::string &table) {
  std::lock_guard<std::mutex> guard(g_attribute_mutex);
  g_attribute_only.erase({db, table});
}

// ALTER TABLE ... SECONDARY_ENGINE_ATTRIBUTE that only changes
// history_undo_days (DWL#8): the registry and the undo column, no rebuild.
// Removing the attribute makes the pending requests final first.
static bool apply_undo_attribute(THD *thd, const std::string &db,
                                 const std::string &name, unsigned old_days,
                                 unsigned new_days) {
  const std::string full = db + "." + name;
  std::string err;
  if (old_days > 0 && new_days == 0 &&
      history_finalize_table(db, name, "undo removed", &err))
    return report("cannot make the pending history requests final: " + err);
  auto con = Lake::instance().connect(thd, &err);
  if (!con) return report(err);
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  const std::string column =
      new_days > 0 ? "ALTER TABLE " + lake_table(db, name) +
                         " ADD COLUMN IF NOT EXISTS \"__deleted_by\" UBIGINT"
                   : "ALTER TABLE " + lake_table(db, name) +
                         " DROP COLUMN IF EXISTS \"__deleted_by\"";
  if (con->run(column, &err) ||
      con->run("UPDATE lake.__mysql.tables SET undo_days = " +
                   std::to_string(new_days) + registry_where(db, name),
               &err))
    return report("cannot change history_undo_days of " + full + ": " + err);
  Registry::instance().set_undo_days(db, name, new_days);
  DUCKDB_LOG_INFO("%s: history_undo_days %u -> %u (no refresh of the copy)",
                  full.c_str(), old_days, new_days);
  return false;
}

namespace {

// The row in the fields' record as the copy holds it, into row `row` of
// chunk: the columns (store_field), NULL for __archived_at, the weights of
// weighted strings (from the value in its own character set), the ENUM
// index / SET bitmask (Field_enum::val_int). Shared by the load, the
// consistency check (DWL#10 10c) and the default of a column added in
// place (DWL#11 11d). true on error, with *err.
bool store_row(duckdb_data_chunk chunk, idx_t row,
               const std::vector<Field *> &fields,
               const std::vector<Field *> &weighted,
               const std::vector<Field *> &indexed, bool retain_history,
               std::string *err) {
  for (size_t i = 0; i < fields.size() && err->empty(); i++)
    store_field(duckdb_data_chunk_get_vector(chunk, i), row, *fields[i], err);
  if (!err->empty()) return true;
  if (retain_history)
    store_null(duckdb_data_chunk_get_vector(chunk, fields.size()), row);
  const size_t first_weight = fields.size() + (retain_history ? 1 : 0);
  for (size_t j = 0; j < weighted.size(); j++) {
    duckdb_vector vec = duckdb_data_chunk_get_vector(chunk, first_weight + j);
    Field *f = weighted[j];
    if (f->is_null()) {
      store_null(vec, row);
      continue;
    }
    String buf;
    const String *s = f->val_str(&buf);
    const std::string w = collation_weight(f->charset(), s->ptr(), s->length());
    duckdb_vector_assign_string_element_len(vec, row, w.data(), w.size());
  }
  const size_t first_index = first_weight + weighted.size();
  for (size_t j = 0; j < indexed.size(); j++) {
    duckdb_vector vec = duckdb_data_chunk_get_vector(chunk, first_index + j);
    Field *f = indexed[j];
    if (f->is_null()) {
      store_null(vec, row);
      continue;
    }
    static_cast<uint64_t *>(duckdb_vector_get_data(vec))[row] =
        static_cast<uint64_t>(f->val_int());
  }
  return false;
}

// Reads every row of the InnoDB table (a full scan of the table the server
// opened) and appends it to `app` with the load's own conversions: the
// columns (store_field), NULL for __archived_at, the weights of weighted
// strings, the ENUM index / SET bitmask. These are the bytes the copy holds
// for the row; the consistency check (DWL#10 10c) compares them with the
// copy. We read on this (session) thread and fill a chunk in memory; each
// full chunk is appended on an executor thread. *err is set on failure.
void append_innodb_rows(THD *thd, const TABLE &table,
                        const std::vector<Field *> &fields,
                        const std::vector<Field *> &weighted,
                        const std::vector<Field *> &indexed,
                        bool retain_history,
                        std::vector<duckdb_logical_type> &types,
                        Lake::Connection &con, duckdb_appender &app,
                        const std::function<void(unsigned long long)> &on_rows,
                        unsigned long long *rows_out, std::string *err_out,
                        unsigned long long run_rows = 0,
                        const std::function<bool(std::string *)> &end_run =
                            nullptr) {
  std::string err;
  duckdb_data_chunk chunk =
      duckdb_create_data_chunk(types.data(), types.size());
  auto free_chunk =
      create_scope_guard([&chunk] { duckdb_destroy_data_chunk(&chunk); });
  const idx_t capacity = duckdb_vector_size();
  idx_t row = 0;
  auto flush = [&]() {
    duckdb_data_chunk_set_size(chunk, row);
    const bool failed = con.execute(
        [&](duckdb_connection, std::string *e) {
          if (duckdb_append_data_chunk(app, chunk) == DuckDBError) {
            *e = duckdb_appender_error(app);
            return true;
          }
          return false;
        },
        &err);
    duckdb_data_chunk_reset(chunk);
    row = 0;
    return failed;
  };
  handler *file = table.file;
  unsigned long long rows = 0;
  unsigned long long run_start = 0;  // DWL#24 24b: first row of the run
  int rc = file->ha_rnd_init(true);
  while (rc == 0 && err.empty()) {
    rc = file->ha_rnd_next(table.record[0]);
    if (rc != 0) break;
    if (thd->is_killed()) {
      err = "interrupted";
      break;
    }
    if (store_row(chunk, row, fields, weighted, indexed, retain_history,
                  &err))
      break;
    row++;
    rows++;
    if (row == capacity) {
      if (flush()) break;
      on_rows(rows);
      // A clustered load: the run is full, the caller sorts it into the
      // copy and gives us a new appender.
      if (run_rows > 0 && rows - run_start >= run_rows) {
        if (end_run(&err)) break;
        run_start = rows;
      }
    }
  }
  file->ha_rnd_end();
  if (rc != 0 && rc != HA_ERR_END_OF_FILE && err.empty())
    err = "error " + std::to_string(rc) + " while reading the InnoDB table";
  if (err.empty() && row > 0) flush();
  *rows_out = rows;
  *err_out = err;
}

}  // namespace

namespace {

// The consistency check (DWL#10 step 10c). Runs inside SECONDARY_LOAD of a
// table with a copy, in the internal session duckdb_check_copy() opened:
// writes on the table are blocked (the load's MDL_SHARED_NO_WRITE). We wait
// until the applier has applied everything written before (the binary log
// end now), read InnoDB with the load's own conversions into a temporary
// DuckDB table, and compare it with the copy's live rows in one DuckDB
// transaction, both ways (EXCEPT ALL: duplicates and NULLs count). Nothing
// is written; the report always ends the statement as an error after
// kCheckReport, so the server records no load.
bool run_consistency_check(THD *thd, const TABLE &table, const std::string &db,
                           const std::string &name,
                           const std::vector<Field *> &fields,
                           const std::vector<Field *> &weighted,
                           const std::vector<Field *> &indexed,
                           const std::string &columns, bool retain_history,
                           const std::vector<std::string> &pk_names) {
  const std::string full = db + "." + name;
  auto done = [&](const std::string &text) {
    return report(std::string(kCheckReport) + text);
  };
  TableState state;
  if (!Registry::instance().snapshot(db, name, &state))
    return done(full + ": no DuckDB copy");
  if (!state.usable())
    return done(full + ": the copy is not in use (" +
                (state.stale        ? std::string("stale")
                 : state.refreshing ? std::string("being refreshed after a DDL")
                                    : std::string("refresh pending")) +
                "): nothing to compare");

  // Everything committed before the write block, applied to the copy.
  Log_info binlog_info;
  if (mysql_bin_log.get_current_log(&binlog_info) != 0)
    return done(full + ": cannot read the current binary log position");
  const BinlogPos at{binlog_base_name(binlog_info.log_file_name),
                     binlog_info.pos};
  // The applier may reach a DDL on this table while we wait: its refresh
  // needs the metadata lock we hold, so we stop (own_table) and release it.
  const WaitResult w = wait_for_applier(thd, at, 600000,
                                        "the consistency check", nullptr,
                                        nullptr, nullptr, &full);
  if (w == WaitResult::REFRESHING)
    return done(full + ": the binlog applier is refreshing the copy after a "
                       "DDL: nothing compared; run the check again when the "
                       "refresh is done");
  if (w != WaitResult::APPLIED)
    return done(full + ": the binlog applier did not reach " + at.file + ":" +
                std::to_string(at.pos) + " (" +
                (w == WaitResult::TIMEOUT    ? "behind after 600 s"
                 : w == WaitResult::KILLED   ? "interrupted"
                                             : "not running") +
                "): nothing compared");

  std::string err;
  auto con = Lake::instance().connect(thd, &err);
  if (!con) return done(full + ": " + err);
  std::vector<duckdb_logical_type> types;
  for (Field *f : fields)
    types.push_back(duckdb_create_logical_type(chunk_type(*f)));
  if (retain_history)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP));
  for (size_t i = 0; i < weighted.size(); i++)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_BLOB));
  for (size_t i = 0; i < indexed.size(); i++)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
  auto free_types = create_scope_guard([&types] {
    for (auto &type : types) duckdb_destroy_logical_type(&type);
  });

  // The columns compared: every stored column but __archived_at.
  std::string cols;
  for (Field *f : fields)
    cols += (cols.empty() ? "" : ", ") + quote_ident(f->field_name);
  for (Field *f : weighted)
    cols += ", " + quote_ident(std::string(kWeightPrefix) + f->field_name);
  for (Field *f : indexed)
    cols += ", " + quote_ident(std::string(kIndexPrefix) + f->field_name);
  std::string pk;
  for (const std::string &p : pk_names)
    pk += (pk.empty() ? "" : " || ', ' || ") + std::string("CAST(") +
          quote_ident(p) + " AS VARCHAR)";
  const std::string check_table = "__duckdb_check";
  const std::string copy = lake_table(db, name) +
                           (retain_history ? " WHERE \"__archived_at\" IS NULL"
                                           : std::string());

  duckdb_appender app = nullptr;
  auto rollback = [&]() {
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          if (app != nullptr) duckdb_appender_destroy(&app);
          return run_sql(c, "ROLLBACK", e);
        },
        &ignored);
  };
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (run_sql(c, "BEGIN TRANSACTION", e) ||
                run_sql(c, "CREATE TEMPORARY TABLE " + quote_ident(check_table) +
                               " (" + columns + ")",
                        e))
              return true;
            if (duckdb_appender_create_ext(c, "temp", "main",
                                           check_table.c_str(),
                                           &app) == DuckDBError) {
              *e = duckdb_appender_error(app);
              return true;
            }
            return false;
          },
          &err)) {
    rollback();
    return done(full + ": " + err);
  }
  unsigned long long rows = 0;
  append_innodb_rows(thd, table, fields, weighted, indexed, retain_history,
                     types, *con, app, [](unsigned long long) {}, &rows, &err);
  std::string copy_rows, archived, missing, extra, first_missing, first_extra;
  if (err.empty() &&
      con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (duckdb_appender_close(app) == DuckDBError) {
              *e = duckdb_appender_error(app);
              return true;
            }
            duckdb_appender_destroy(&app);
            app = nullptr;
            const std::string innodb = "SELECT " + cols + " FROM temp.main." +
                                       quote_ident(check_table);
            const std::string live = "SELECT " + cols + " FROM " + copy;
            return query_value_sql(c, "SELECT count(*) FROM " + copy,
                                   &copy_rows, e) ||
                   (retain_history &&
                    query_value_sql(c,
                                    "SELECT count(*) FROM " +
                                        lake_table(db, name) +
                                        " WHERE \"__archived_at\" IS NOT NULL",
                                    &archived, e)) ||
                   query_value_sql(c,
                                   "SELECT count(*) FROM (" + innodb +
                                       " EXCEPT ALL " + live + ")",
                                   &missing, e) ||
                   query_value_sql(c,
                                   "SELECT count(*) FROM (" + live +
                                       " EXCEPT ALL " + innodb + ")",
                                   &extra, e) ||
                   (missing != "0" &&
                    query_value_sql(c,
                                    "SELECT min(" + pk + ") FROM (" + innodb +
                                        " EXCEPT ALL " + live + ")",
                                    &first_missing, e)) ||
                   (extra != "0" &&
                    query_value_sql(c,
                                    "SELECT min(" + pk + ") FROM (" + live +
                                        " EXCEPT ALL " + innodb + ")",
                                    &first_extra, e));
          },
          &err)) {
  }
  rollback();
  if (!err.empty()) return done(full + ": " + err);
  const std::string where = " at " + at.file + ":" + std::to_string(at.pos);
  const std::string hist =
      retain_history ? " (" + archived + " archived rows not compared)" : "";
  if (missing == "0" && extra == "0")
    return done(full + ": identical, " + std::to_string(rows) +
                " rows in InnoDB and in the copy" + hist + where);
  return done(full + ": DIFFERENT, " + std::to_string(rows) +
              " rows in InnoDB, " + copy_rows + " live rows in the copy; " +
              missing + " InnoDB rows missing or different in the copy" +
              (first_missing.empty() ? "" : " (first key " + first_missing + ")") +
              ", " + extra + " copy rows not in InnoDB" +
              (first_extra.empty() ? "" : " (first key " + first_extra + ")") +
              hist + where);
}

// DWL#11 step 11d: column changes applied to the copy in place.
//
// What a column of the copy depends on, as text: its DuckDB type, the MySQL
// type (length, unsigned, ENUM / SET values), nullability (NULL to NOT NULL
// rewrites NULLs), auto_increment (rewrites zeros), the collation, and the
// expression of a generated column. Two equal signatures: the values of the
// column are the same under both definitions.
std::string column_signature(const Field &f, const std::string &duck_type) {
  char buf[MAX_FIELD_WIDTH];
  // In UTF-8: ENUM / SET values are converted to the string's character set
  // (a latin1 value in a binary string is not valid UTF-8 for DuckDB).
  String sql(buf, sizeof(buf), system_charset_info);
  f.sql_type(sql);
  std::string s = duck_type + "|" + std::string(sql.ptr(), sql.length()) +
                  (f.is_nullable() ? "|null" : "|not null");
  if ((f.auto_flags & Field::NEXT_NUMBER) != 0) s += "|auto_increment";
  if (f.has_charset()) s += std::string("|") + f.charset()->m_coll_name;
  if (f.is_gcol())
    s += std::string(f.is_virtual_gcol() ? "|virtual|" : "|stored|") +
         std::string(f.gcol_info->expr_str.str, f.gcol_info->expr_str.length);
  return s;
}

// The registry's column_defs: name \x1f signature, entries joined by \x1e.
constexpr char kDefSep = '\x1e';

std::string join_column_defs(const std::vector<Field *> &fields,
                             const std::vector<std::string> &signatures) {
  std::string out;
  for (size_t i = 0; i < fields.size(); i++) {
    if (i > 0) out += kDefSep;
    out += std::string(fields[i]->field_name) + kNameSep + signatures[i];
  }
  return out;
}

using ColumnDefs = std::vector<std::pair<std::string, std::string>>;

bool split_column_defs(const std::string &joined, ColumnDefs *defs) {
  size_t start = 0;
  while (start < joined.size()) {
    size_t end = joined.find(kDefSep, start);
    if (end == std::string::npos) end = joined.size();
    const std::string entry = joined.substr(start, end - start);
    const size_t sep = entry.find(kNameSep);
    if (sep == std::string::npos) return true;
    defs->emplace_back(entry.substr(0, sep), entry.substr(sep + 1));
    start = end + 1;
  }
  return false;
}

// Column names compare as MySQL compares them.
bool same_name(const std::string &a, const std::string &b) {
  return my_strcasecmp(system_charset_info, a.c_str(), b.c_str()) == 0;
}

template <class C, class F>
auto find_name(C &list, const std::string &name, F name_of) {
  return std::find_if(list.begin(), list.end(),
                      [&](const auto &x) { return same_name(name_of(x), name); });
}

// The result of change_in_place().
enum class InPlace { DONE, REBUILD, ERROR };

// A column change of one ALTER TABLE (ADD / DROP / RENAME / MODIFY COLUMN,
// parsed by the binlog reader) applied to the copy with ALTER TABLE instead
// of a rebuild. The copy is as of the statement (the reader applies the
// binary log in order), the table as of now (we run under the load's
// metadata lock): we change in place only if the copy's column definitions,
// recorded at its load (column_defs), with this statement's changes give
// exactly the table's columns and primary key now. Anything else (a later
// DDL, a column whose existing rows MySQL computes: auto_increment, an
// expression default, a generated column; a copy loaded before 11d without
// column_defs) is a rebuild, as before 11d. The load position is kept: the
// changes after the statement in the binary log are still to apply.
InPlace change_in_place(THD *thd, const TABLE &table, const std::string &db,
                        const std::string &name, const ColumnOps &ops,
                        const std::vector<Field *> &fields,
                        const std::vector<std::string> &signatures,
                        const std::vector<std::string> &pk_names,
                        const std::string &weight_names, std::string *err) {
  const auto start = std::chrono::steady_clock::now();
  const std::string full = db + "." + name;
  auto con = Lake::instance().connect(thd, err);
  if (!con) return InPlace::ERROR;
  std::string stored_defs, stored_pk;
  const std::string where = registry_where(db, name);
  if (con->query_value("SELECT coalesce(column_defs, '') FROM "
                       "lake.__mysql.tables" + where,
                       &stored_defs, err) ||
      con->query_value("SELECT coalesce(pk_columns, '') FROM "
                       "lake.__mysql.tables" + where,
                       &stored_pk, err))
    return InPlace::ERROR;
  ColumnDefs copy;
  if (stored_defs.empty() || stored_pk.empty() ||
      split_column_defs(stored_defs, &copy))
    return InPlace::REBUILD;
  std::vector<std::string> pk = split_names(stored_pk);
  auto by_first = [](const auto &p) -> const std::string & { return p.first; };
  auto by_name = [](Field *f) { return std::string(f->field_name); };

  // The statement's changes on the copy's definitions.
  std::vector<Field *> added;
  for (const ColumnOp &op : ops) {
    switch (op.kind) {
      case ColumnOp::Kind::ADD: {
        if (find_name(copy, op.name, by_first) != copy.end())
          return InPlace::REBUILD;
        auto f = find_name(fields, op.name, by_name);
        if (f == fields.end()) return InPlace::REBUILD;
        // Values MySQL computes for the existing rows, or an implicit
        // default: rebuilt from InnoDB.
        if ((*f)->is_gcol() || ((*f)->auto_flags & Field::NEXT_NUMBER) != 0 ||
            (*f)->is_flag_set(NO_DEFAULT_VALUE_FLAG) ||
            (*f)->has_insert_default_general_value_expression() ||
            (*f)->has_insert_default_datetime_value_expression())
          return InPlace::REBUILD;
        copy.emplace_back((*f)->field_name,
                          signatures[f - fields.begin()]);
        added.push_back(*f);
        break;
      }
      case ColumnOp::Kind::DROP: {
        auto c = find_name(copy, op.name, by_first);
        if (c == copy.end()) return InPlace::REBUILD;
        copy.erase(c);
        break;
      }
      case ColumnOp::Kind::RENAME: {
        auto c = find_name(copy, op.name, by_first);
        if (c == copy.end()) return InPlace::REBUILD;
        auto clash = find_name(copy, op.new_name, by_first);
        if (clash != copy.end() && clash != c) return InPlace::REBUILD;
        for (std::string &k : pk)
          if (same_name(k, op.name)) k = op.new_name;
        c->first = op.new_name;
        break;
      }
      case ColumnOp::Kind::MODIFY:
        break;  // the comparison below decides
    }
  }
  // The result must be the table now: same names, same signatures, same
  // primary key.
  if (copy.size() != fields.size() || pk.size() != pk_names.size())
    return InPlace::REBUILD;
  for (size_t i = 0; i < fields.size(); i++) {
    auto c = find_name(copy, fields[i]->field_name, by_first);
    if (c == copy.end() || c->second != signatures[i]) return InPlace::REBUILD;
  }
  for (size_t i = 0; i < pk.size(); i++)
    if (!same_name(pk[i], pk_names[i])) return InPlace::REBUILD;

  // Undo marks are not carried through a DDL (DWL#8), as in a rebuild.
  if (history_finalize_table(db, name, "DDL", err)) {
    *err = "cannot make the pending history requests final: " + *err;
    return InPlace::ERROR;
  }

  // The statement on the copy, the weight and index columns with their
  // column.
  std::set<std::string> lake_names;
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            return lake_columns(c, db, name, &lake_names, e);
          },
          err))
    return InPlace::ERROR;
  auto in_lake = [&](const std::string &n) {
    return std::any_of(lake_names.begin(), lake_names.end(),
                       [&](const std::string &l) { return same_name(l, n); });
  };
  const std::string target = lake_table(db, name);
  std::vector<std::string> alters;
  std::vector<Field *> added_weighted, added_indexed;
  for (const ColumnOp &op : ops) {
    const std::string helpers[] = {std::string(kWeightPrefix),
                                   std::string(kIndexPrefix)};
    if (op.kind == ColumnOp::Kind::ADD) {
      Field *f = *find_name(added, op.name, by_name);
      const std::string type = duckdb_column_type(*f, err);
      if (type.empty()) return InPlace::ERROR;
      alters.push_back("ADD COLUMN " + quote_ident(f->field_name) + " " + type);
      if (type == "VARCHAR" && needs_weight(f->charset())) {
        alters.push_back("ADD COLUMN " +
                         quote_ident(helpers[0] + f->field_name) + " BLOB");
        added_weighted.push_back(f);
      }
      if (const std::string it = index_column_type(*f); !it.empty()) {
        alters.push_back("ADD COLUMN " +
                         quote_ident(helpers[1] + f->field_name) + " " + it);
        added_indexed.push_back(f);
      }
    } else if (op.kind == ColumnOp::Kind::DROP) {
      alters.push_back("DROP COLUMN " + quote_ident(op.name));
      for (const std::string &h : helpers)
        if (in_lake(h + op.name))
          alters.push_back("DROP COLUMN " + quote_ident(h + op.name));
    } else if (op.kind == ColumnOp::Kind::RENAME) {
      alters.push_back("RENAME COLUMN " + quote_ident(op.name) + " TO " +
                       quote_ident(op.new_name));
      for (const std::string &h : helpers)
        if (in_lake(h + op.name))
          alters.push_back("RENAME COLUMN " + quote_ident(h + op.name) +
                           " TO " + quote_ident(h + op.new_name));
    }
  }

  // The existing rows get the default of an added column, as InnoDB gives
  // them: the default record converted as the load converts a row (weights
  // and indexes included), into a one-row temporary table. Archived rows of
  // a history copy keep NULL, as a rebuild gives them.
  TABLE &t = const_cast<TABLE &>(table);
  restore_record(&t, s->default_values);
  bool any_default = false;
  for (Field *f : added) any_default = any_default || !f->is_null();
  const std::string defaults = "__duckdb_in_place_defaults";
  std::string set_list;
  if (any_default) {
    std::string cols;
    std::vector<duckdb_logical_type> types;
    auto free_types = create_scope_guard([&types] {
      for (auto &type : types) duckdb_destroy_logical_type(&type);
    });
    auto add_col = [&](const std::string &n, const std::string &type,
                       duckdb_type chunk) {
      cols += (cols.empty() ? "" : ", ") + quote_ident(n) + " " + type;
      set_list += (set_list.empty() ? "" : ", ") + quote_ident(n) + " = d." +
                  quote_ident(n);
      types.push_back(duckdb_create_logical_type(chunk));
    };
    for (Field *f : added)
      add_col(f->field_name, duckdb_column_type(*f, err), chunk_type(*f));
    for (Field *f : added_weighted)
      add_col(std::string(kWeightPrefix) + f->field_name, "BLOB",
              DUCKDB_TYPE_BLOB);
    for (Field *f : added_indexed)
      add_col(std::string(kIndexPrefix) + f->field_name,
              index_column_type(*f), DUCKDB_TYPE_UBIGINT);
    duckdb_data_chunk chunk =
        duckdb_create_data_chunk(types.data(), types.size());
    auto free_chunk =
        create_scope_guard([&chunk] { duckdb_destroy_data_chunk(&chunk); });
    if (store_row(chunk, 0, added, added_weighted, added_indexed, false, err))
      return InPlace::ERROR;
    duckdb_data_chunk_set_size(chunk, 1);
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              if (run_sql(c, "CREATE OR REPLACE TEMPORARY TABLE " +
                                 quote_ident(defaults) + " (" + cols + ")",
                          e))
                return true;
              duckdb_appender app = nullptr;
              const bool failed =
                  duckdb_appender_create_ext(c, "temp", "main",
                                             defaults.c_str(),
                                             &app) == DuckDBError ||
                  duckdb_append_data_chunk(app, chunk) == DuckDBError ||
                  duckdb_appender_close(app) == DuckDBError;
              if (failed) *e = duckdb_appender_error(app);
              duckdb_appender_destroy(&app);
              return failed;
            },
            err))
      return InPlace::ERROR;
  }
  auto drop_defaults = create_scope_guard([&] {
    if (!any_default) return;
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          return run_sql(c, "DROP TABLE IF EXISTS temp.main." +
                                quote_ident(defaults), e);
        },
        &ignored);
  });

  // One DuckDB transaction under apply_mutex, like every registry writer:
  // the statement, the defaults, the registry row. A failure leaves the copy
  // as it was and we rebuild.
  bool history = false;
  std::string cluster_by;  // DWL#24 24b: follows a rename, cleared by a drop
  {
    TableState state;
    if (Registry::instance().snapshot(db, name, &state)) {
      history = state.retain_history;
      cluster_by = state.cluster_by;
    }
  }
  for (const ColumnOp &op : ops) {
    if (cluster_by.empty() ||
        my_strcasecmp(system_charset_info, op.name.c_str(),
                      cluster_by.c_str()) != 0)
      continue;
    if (op.kind == ColumnOp::Kind::RENAME)
      cluster_by = op.new_name;
    else if (op.kind == ColumnOp::Kind::DROP)
      cluster_by.clear();
  }
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  std::string fail;
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
            for (const std::string &a : alters)
              if (run_sql(c, "ALTER TABLE " + target + " " + a, e)) return true;
            if (!set_list.empty() &&
                run_sql(c,
                        "UPDATE " + target + " SET " + set_list +
                            " FROM temp.main." + quote_ident(defaults) +
                            " AS d" +
                            (history ? " WHERE " + target +
                                           ".\"__archived_at\" IS NULL"
                                     : ""),
                        e))
              return true;
            return run_sql(c,
                           "UPDATE lake.__mysql.tables SET column_defs = " +
                               quote_literal(
                                   join_column_defs(fields, signatures)) +
                               ", pk_columns = " +
                               quote_literal(join_names(pk_names)) +
                               ", weight_columns = " +
                               quote_literal(weight_names) +
                               ", cluster_by = " + quote_literal(cluster_by) +
                               (cluster_by.empty() ? ", cluster_runs = 0"
                                                   : "") +
                               where,
                           e) ||
                   crash_point("duckdb_crash_in_place") ||
                   run_sql(c, "COMMIT", e);
          },
          &fail)) {
    std::string ignored;
    con->execute_cleanup(
        [](duckdb_connection c, std::string *e) {
          return run_sql(c, "ROLLBACK", e);
        },
        &ignored);
    if (thd->is_killed()) {
      *err = fail;
      return InPlace::ERROR;
    }
    DUCKDB_LOG_WARNING("%s: the column change cannot be made in place (%s); "
                       "refreshing the copy",
                       full.c_str(), fail.c_str());
    return InPlace::REBUILD;
  }
  Registry::instance().set_pk_columns(db, name, join_names(pk_names));
  Registry::instance().set_weight_columns(db, name, weight_names);
  Registry::instance().set_cluster_by(db, name, cluster_by);
  {
    std::lock_guard<std::mutex> guard(g_refresh_mutex);
    g_in_place_done.insert({db, name});
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  DUCKDB_LOG_INFO("changed %s in place (%zu column change%s) in %.1f s",
                  full.c_str(), ops.size(), ops.size() > 1 ? "s" : "", secs);
  return InPlace::DONE;
}

}  // namespace

std::string copy_column_signature(const Field &f,
                                  const std::string &duck_type) {
  return column_signature(f, duck_type);
}

bool load_table_into_lake(THD *thd, const TABLE &table) {
  const auto start = std::chrono::steady_clock::now();
  const std::string db = table.s->db.str;
  const std::string name = table.s->table_name.str;
  std::string err;

  // Preconditions (DWL#3).
  if (table.s->primary_key == MAX_KEY)
    return report("SECONDARY_LOAD requires a primary key");
  if (const std::string fk = cascading_foreign_key(*table.s); !fk.empty())
    return report(fk);
  bool retain_history;
  std::string adopt_spec;
  unsigned undo_days = 0;
  std::string cluster_spec;  // DWL#24 24b
  if (parse_attributes(*table.s, &retain_history, &adopt_spec, &undo_days,
                       &cluster_spec, &err))
    return report(err);
  if (!adopt_spec.empty() && !retain_history)
    return report("adopt_history_from requires \"retain_history\": true");
  if (undo_days > 0 && !retain_history)
    return report("history_undo_days requires \"retain_history\": true");

  const std::string full = db + "." + name;
  const bool check_only = history_check_only(thd);

  // Columns of the read set, with their DuckDB types; string columns whose
  // collation DuckDB cannot compare get a weight column (DWL#6 step A1).
  std::vector<Field *> weighted;
  std::vector<Field *> indexed;  // ENUM and SET columns
  std::vector<Field *> fields;
  std::vector<std::pair<std::string, std::string>> column_types;
  std::vector<std::string> signatures;  // DWL#11 11d, column_signature()
  std::string columns;
  for (Field **f = table.field; *f != nullptr; ++f) {
    if (!bitmap_is_set(table.read_set, (*f)->field_index())) continue;
    const std::string type = duckdb_column_type(**f, &err);
    if (type.empty()) return report(err);
    signatures.push_back(column_signature(**f, type));
    if (!columns.empty()) columns += ", ";
    columns += quote_ident((*f)->field_name) + " " + type;
    column_types.emplace_back((*f)->field_name, type);
    fields.push_back(*f);
    if (type == "VARCHAR" && needs_weight((*f)->charset()))
      weighted.push_back(*f);
    if (!index_column_type(**f).empty()) indexed.push_back(*f);
  }
  // DWL#24 24b: "cluster_by" sorts the live rows of the copy by one column
  // (then the primary key), so the row groups of a range of its values are
  // few and DuckDB skips the others by their min/max. An explicit
  // SECONDARY_LOAD with a column it cannot use is refused; a refresh after
  // DDL (the applier, which must not fail for a setting) loads the copy in
  // primary key order and says why.
  // MTR (DWL#24 24c): a table without "cluster_by" is clustered by its first
  // non-key column that can be sorted, so the offload tests run on copies
  // whose row order is not the primary key's (a layout never changes a
  // result).
  DBUG_EXECUTE_IF("duckdb_load_cluster_auto", {
    if (cluster_spec.empty())
      for (Field *f : fields) {
        if (f->is_flag_set(PRI_KEY_FLAG) ||
            f->real_type() == MYSQL_TYPE_JSON ||
            f->real_type() == MYSQL_TYPE_GEOMETRY ||
            f->real_type() == MYSQL_TYPE_VECTOR)
          continue;
        cluster_spec = f->field_name;
        break;
      }
  });
  Field *cluster_field = nullptr;
  if (!cluster_spec.empty()) {
    std::string why;
    for (Field *f : fields)
      if (my_strcasecmp(system_charset_info, f->field_name,
                        cluster_spec.c_str()) == 0)
        cluster_field = f;
    if (cluster_field == nullptr) {
      why = "the table has no column '" + cluster_spec + "'";
    } else if (cluster_field->real_type() == MYSQL_TYPE_JSON ||
               cluster_field->real_type() == MYSQL_TYPE_GEOMETRY ||
               cluster_field->real_type() == MYSQL_TYPE_VECTOR) {
      why = "column '" + std::string(cluster_field->field_name) +
            "' is JSON, spatial or VECTOR: its values have no useful order "
            "for the copy";
      cluster_field = nullptr;
    }
    if (!why.empty()) {
      if (!is_internal_session(thd))
        return report("cluster_by: " + why);
      DUCKDB_LOG_WARNING("%s.%s: cluster_by: %s; the copy is loaded in "
                         "primary key order",
                         db.c_str(), name.c_str(), why.c_str());
    }
  }
  const std::string cluster_column =
      cluster_field != nullptr ? cluster_field->field_name : "";
  // JSON columns: partial JSON updates in the binary log (only the changed
  // part of a value) make the copy stale; the global setting is the
  // default of new sessions (a session can still set it).
  for (Field *f : fields) {
    if (f->real_type() != MYSQL_TYPE_JSON) continue;
    if ((global_system_variables.binlog_row_value_options &
         PARTIAL_JSON_UPDATES) != 0)
      push_warning_printf(
          thd, Sql_condition::SL_WARNING, ER_SECONDARY_ENGINE_PLUGIN,
          ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN),
          "binlog_row_value_options = PARTIAL_JSON: a partial JSON update "
          "of this table will make its DuckDB copy stale; keep "
          "binlog_row_value_options empty");
    break;
  }
  if (retain_history) columns += ", \"__archived_at\" TIMESTAMP";
  for (Field *f : weighted)
    columns +=
        ", " + quote_ident(std::string(kWeightPrefix) + f->field_name) + " BLOB";
  // ENUM / SET: the index or bitmask next to the value.
  for (Field *f : indexed)
    columns += ", " + quote_ident(std::string(kIndexPrefix) + f->field_name) +
               " " + index_column_type(*f);
  const std::vector<std::string> pk_names = primary_key_names(table);
  std::vector<std::string> weighted_names;
  for (Field *f : weighted) weighted_names.emplace_back(f->field_name);
  const std::string weight_names = join_names(weighted_names);
  // The sort of a clustered copy: the column (its weight column when its
  // collation is compared by weights, so the min/max DuckDB keeps are those
  // the offloaded comparisons use), then the primary key. Archived rows are
  // copied after the live ones as a second sorted run; their weights are
  // computed after the copy, so they are sorted by the value.
  std::string live_order, archived_order;
  if (cluster_field != nullptr) {
    const bool by_weight =
        std::find(weighted.begin(), weighted.end(), cluster_field) !=
        weighted.end();
    live_order = " ORDER BY " +
                 quote_ident(by_weight ? std::string(kWeightPrefix) +
                                             cluster_column
                                       : cluster_column) +
                 " ASC NULLS LAST";
    for (const std::string &k : pk_names) live_order += ", " + quote_ident(k);
    auto position = [&](const std::string &column) {
      for (size_t i = 0; i < column_types.size(); i++)
        if (column_types[i].first == column) return std::to_string(i + 1);
      return std::string();
    };
    archived_order = " ORDER BY " + position(cluster_column) + " ASC NULLS LAST";
    for (const std::string &k : pk_names) {
      const std::string p = position(k);
      if (!p.empty()) archived_order += ", " + p;
    }
  }

  // A consistency check asked by duckdb_check_copy() (DWL#10 step 10c):
  // compare, never load.
  if (take_check(db, name))
    return run_consistency_check(thd, table, db, name, fields, weighted,
                                 indexed, columns, retain_history, pk_names);

  // Which existing copy this load replaces:
  // - a refresh after DDL, requested by the binlog reader (DWL#4 step 4d);
  // - the table's own history copy: reattach (stale) or resync (DWL#3 3b);
  // - another table's stale history copy: adopt_history_from (DWL#3 3b).
  // A classic copy is never replaced: SECONDARY_UNLOAD first.
  LoadedTable *existing = Registry::instance().find(db, name);
  ColumnRenames column_renames;
  // An attribute-only change that keeps retain_history: metadata only
  // (DWL#8: history_undo_days), the copy is not rebuilt.
  RefreshFrom refresh_from;  // DWL#11 11c-1
  const bool attribute_only =
      existing != nullptr && take_attribute_update(db, name, &refresh_from);
  // Above the global maximum: an explicit SECONDARY_LOAD is refused; through
  // DDL (the applier) the value is capped, never a stale copy for a setting.
  if (undo_days > history_undo_max_days()) {
    const bool from_ddl = attribute_only || (existing != nullptr &&
                                             is_internal_session(thd));
    if (!from_ddl)
      return report("history_undo_days " + std::to_string(undo_days) +
                    " is above duckdb_history_undo_max_retention_days (" +
                    std::to_string(history_undo_max_days()) + ")");
    DUCKDB_LOG_WARNING(
        "%s: history_undo_days %u is above "
        "duckdb_history_undo_max_retention_days; using %u",
        full.c_str(), undo_days, history_undo_max_days());
    undo_days = history_undo_max_days();
  }
  if (attribute_only && existing->retain_history == retain_history)
    return apply_undo_attribute(thd, db, name, existing->undo_days,
                                undo_days);
  ColumnOps column_ops;  // DWL#11 11d
  bool in_place_only = false;  // DWL#11 11c-2
  // DWL#11 11c-2: a refresh queued on the applier's worker for a copy that
  // was unloaded (or dropped) meanwhile must not load the table again.
  if (existing == nullptr &&
      take_refresh(db, name, &column_renames, &refresh_from, &column_ops))
    return report("table " + full +
                  ": its DuckDB copy was unloaded while its refresh after "
                  "DDL was queued; nothing loaded");
  const bool ddl_refresh =
      existing != nullptr &&
      (take_refresh(db, name, &column_renames, &refresh_from, &column_ops,
                    &in_place_only) ||
       attribute_only);
  std::string src_db = db, src_table = name;  // the copy replaced
  bool takeover = false;  // reattach, resync or adopt: structure must match
  bool resync = false;
  bool adopt = false;
  if (ddl_refresh) {
    if (existing->retain_history && !retain_history)
      return report("table " + full +
                    ": retain_history cannot be removed by DDL, the archived "
                    "rows would be lost");
    // DWL#11 11d: a column change made in place when the copy allows it.
    if (!column_ops.empty() && !attribute_only && !check_only &&
        !existing->diverged && !existing->stale &&
        existing->retain_history == retain_history) {
      switch (change_in_place(thd, table, db, name, column_ops, fields,
                              signatures, pk_names, weight_names, &err)) {
        case InPlace::DONE:
          return false;
        case InPlace::ERROR:
          return report("changing " + full + " in place failed: " + err);
        case InPlace::REBUILD:
          break;
      }
    }
    // The reader asked for the change in place only (DWL#11 11c-2): a
    // rebuild goes to its refresh worker, nothing is changed here.
    if (in_place_only) {
      std::lock_guard<std::mutex> guard(g_refresh_mutex);
      g_rebuild_needed.insert({db, name});
      return false;
    }
  } else if (existing != nullptr) {
    // A table with its own copy: adopt_history_from no longer applies.
    if (!existing->retain_history)
      return report("table " + full +
                    " is already in the lake: run ALTER TABLE ... "
                    "SECONDARY_UNLOAD first");
    if (!retain_history)
      return report("table " + full +
                    ": its copy has retain_history, the table must keep "
                    "\"retain_history\": true");
    takeover = true;
    resync = !existing->stale && !existing->refresh_pending;
  } else if (!adopt_spec.empty()) {
    if (parse_table_name(adopt_spec, db, &src_db, &src_table))
      return report("adopt_history_from must be \"db.table\" or \"table\"");
    const std::string src = src_db + "." + src_table;
    TableState state;
    if (!Registry::instance().snapshot(src_db, src_table, &state))
      return report("adopt_history_from: there is no copy named " + src +
                    " in the lake");
    if (!state.retain_history)
      return report("adopt_history_from: " + src +
                    " is not a history copy (no retain_history)");
    if (!state.stale)
      return report("adopt_history_from: the copy " + src +
                    " is still used by its table (not stale): rename the "
                    "table with RENAME TABLE instead");
    takeover = true;
    adopt = true;
  }
  const bool keep_archived =
      takeover || (ddl_refresh && existing->retain_history);
  const bool replace = ddl_refresh || takeover;
  const std::string src_full = src_db + "." + src_table;

  // Check only (duckdb_history_check_only): the checks above and the
  // structure, nothing written. It always ends with an error: a successful
  // SECONDARY_LOAD would make the server record the table as loaded.
  if (check_only && !takeover)
    return report("structure check: " + full +
                  " has no history copy to take over (no copy of its own, no "
                  "adopt_history_from); nothing loaded "
                  "(duckdb_history_check_only=ON)");

  // Every load builds its copy under a build name in a first DuckDB
  // transaction (T1: the data, no registry write), then renames it and writes
  // the registry in a short second one under apply_mutex (T2). The registry
  // is written by other transactions too (unload, stale marking, renames, the
  // applier); a long transaction writing it would conflict with them at its
  // commit. Until T2 the old copy, if any, stays as it was. A crash between
  // T1 and T2 leaves only a build table, dropped when the lake opens.
  const std::string build_name = name + kBuildSuffix;
  if (!check_only &&
      check_binlog_settings(thd, retain_history, &err))
    return report(err);

  // Undo marks are never carried through a rebuild (DWL#8): the pending
  // requests on the copies replaced become final first.
  if (!check_only && replace) {
    std::string fe;
    if (history_finalize_table(db, name, ddl_refresh ? "DDL" : "reload",
                               &fe) ||
        (adopt && history_finalize_table(src_db, src_table, "reload", &fe)))
      return report("cannot make the pending history requests final: " + fe);
  }

  auto con = Lake::instance().connect(thd, &err);
  if (!con) return report(err);
  if (takeover) {
    std::vector<std::string> diffs;
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              return compare_history_structure(c, src_db, src_table,
                                               column_types, pk_names, &diffs,
                                               e);
            },
            &err))
      return report("structure check of " + full + " failed: " + err);
    if (!diffs.empty()) {
      for (const std::string &d : diffs) warn(thd, d);
      return report(full + ": the structure does not match the history copy " +
                    src_full + " (" + std::to_string(diffs.size()) +
                    " difference" + (diffs.size() > 1 ? "s" : "") +
                    ", see SHOW WARNINGS); nothing loaded");
    }
    if (check_only)
      return report("structure check passed: " + full + " can " +
                    (adopt ? "adopt the history copy " + src_full
                           : std::string(resync ? "resync" : "reattach") +
                                 " its history copy") +
                    "; nothing loaded (duckdb_history_check_only=ON)");
  }
  if (resync)
    warn(thd, "the live rows of " + full +
                  " are replaced with the InnoDB rows and its archived rows "
                  "are kept; purges in a binary log range the applier did "
                  "not read cannot be recovered");

  // One vector per loaded column (+ __archived_at); the appender casts each to
  // the table type.
  std::vector<duckdb_logical_type> types;
  for (Field *f : fields)
    types.push_back(duckdb_create_logical_type(chunk_type(*f)));
  if (retain_history)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP));
  for (size_t i = 0; i < weighted.size(); i++)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_BLOB));
  for (size_t i = 0; i < indexed.size(); i++)
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
  auto free_types = create_scope_guard([&types] {
    for (auto &type : types) duckdb_destroy_logical_type(&type);
  });

  // Writes on the table are blocked during the load, so every transaction that
  // touched it before is in this set.
  const std::string gtids = executed_gtid_set();
  Log_info binlog_info;
  if (mysql_bin_log.get_current_log(&binlog_info) != 0)
    return report("cannot read the current binary log position");
  const BinlogPos load_position{binlog_base_name(binlog_info.log_file_name),
                                binlog_info.pos};

  duckdb_appender app = nullptr;
  const std::string target = lake_table(db, build_name);
  // A clustered copy (DWL#24 24b) is sorted in runs: the rows of a run are
  // appended to a temporary table, then written to the build table sorted,
  // and the run is committed. A run holds at most a quarter of
  // duckdb_memory_limit (estimated from InnoDB's mean row length, at least
  // the in-memory size of the copy's values), so its sort never spills and
  // the temporary directory never holds the table: DuckDB keeps a temporary
  // table dropped inside a transaction until the commit, so each run is a
  // transaction of its own. Runs are whole row groups (122,880 rows): a row
  // group holds rows of one run only. The build table is private until T2,
  // and a leftover is dropped when the lake opens, so committing it in
  // pieces changes nothing for readers or after a crash.
  const bool clustered = cluster_field != nullptr;
  const std::string stage = "temp.main." + quote_ident(build_name);
  handler *file = table.file;
  file->info(HA_STATUS_VARIABLE | HA_STATUS_NO_LOCK);
  unsigned long long run_rows = 0;
  if (clustered) {
    constexpr unsigned long long kRowGroup = 122880;
    const unsigned long long row_bytes = std::max<unsigned long long>(
        file->stats.mean_rec_length, 16ULL * types.size());
    run_rows = memory_limit_bytes() / 4 / row_bytes / kRowGroup * kRowGroup;
    if (run_rows < kRowGroup) run_rows = kRowGroup;
    // MTR (DWL#24 24b): runs of one vector, to test several runs on a small
    // table.
    DBUG_EXECUTE_IF("duckdb_load_small_runs", run_rows = duckdb_vector_size(););
  }
  unsigned long long archived_runs = 0;
  // The rollback must run even after a KILL: otherwise the appender keeps the
  // DuckDB transaction alive. Runs already committed are dropped with the
  // build table.
  auto rollback = [&](const std::string &msg) {
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          if (app != nullptr) duckdb_appender_destroy(&app);
          run_sql(c, "ROLLBACK", e);
          if (!clustered) return false;
          run_sql(c, "DROP TABLE IF EXISTS " + stage, e);
          return run_sql(c, "DROP TABLE IF EXISTS " + target, e);
        },
        &ignored);
    return report("SECONDARY_LOAD of " + db + "." + name + " failed: " + msg);
  };
  // Clustered: a new run (stage table and its appender).
  auto open_run = [&](duckdb_connection c, std::string *e) {
    if (run_sql(c,
                "CREATE TEMP TABLE " + quote_ident(build_name) + " (" +
                    columns + ")",
                e))
      return true;
    if (duckdb_appender_create_ext(c, "temp", "main", build_name.c_str(),
                                   &app) == DuckDBError) {
      *e = duckdb_appender_error(app);
      return true;
    }
    return false;
  };
  // Clustered: the run's rows into the build table, sorted.
  auto close_run = [&](duckdb_connection c, std::string *e) {
    if (duckdb_appender_close(app) == DuckDBError) {
      *e = duckdb_appender_error(app);
      return true;
    }
    duckdb_appender_destroy(&app);
    app = nullptr;
    return run_sql(c,
                   "INSERT INTO " + target + " SELECT * FROM " + stage +
                       live_order,
                   e) ||
           run_sql(c, "DROP TABLE " + stage, e);
  };

  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (ensure_lake_schema(c, db, e) ||
                run_sql(c, "BEGIN TRANSACTION", e) ||
                // A leftover of a load interrupted between T1 and T2.
                run_sql(c, "DROP TABLE IF EXISTS " + target, e) ||
                run_sql(c, "CREATE TABLE " + target + " (" + columns + ")", e))
              return true;
            if (clustered)
              return run_sql(c, "DROP TABLE IF EXISTS " + stage, e) ||
                     open_run(c, e);
            if (duckdb_appender_create_ext(c, "lake", db.c_str(),
                                           build_name.c_str(),
                                           &app) == DuckDBError) {
              *e = duckdb_appender_error(app);
              return true;
            }
            return false;
          },
          &err))
    return rollback(err);

  // Full scan of the primary (InnoDB) table, opened by the server; each row
  // converted as the copy stores it (append_innodb_rows()).
  unsigned long long rows = 0;
  // Progress (SHOW PROCESSLIST, Performance Schema stage, error log; a DDL
  // waiting for this refresh shows it too), against InnoDB's estimate.
  LoadTracker progress(thd, db, name, ddl_refresh, file->stats.records);
  append_innodb_rows(
      thd, table, fields, weighted, indexed, retain_history, types, *con, app,
      [&](unsigned long long n) { progress.rows(n); }, &rows, &err, run_rows,
      [&](std::string *e) {
        return con->execute(
            [&](duckdb_connection c, std::string *e2) {
              return close_run(c, e2) || run_sql(c, "COMMIT", e2) ||
                     run_sql(c, "BEGIN TRANSACTION", e2) || open_run(c, e2);
            },
            e);
      });
  if (!err.empty()) return rollback(err);

  // DWL#11 11c-1: a refresh after DDL of a history copy. Rows purged after
  // the copy stopped being applied (the DDL) and before this load are no
  // longer in InnoDB, and the old copy never received the purges: we read
  // them back from the binary log and keep them as archived rows, with their
  // last values (the full row image of the purge). Writes on the table are
  // blocked during the load, so nothing after load_position concerns it.
  std::vector<BinlogReader::PurgedRows> purged;
  size_t purged_count = 0;
  // DWL#17 17a: rows removed by TRUNCATE / DROP / TRUNCATE PARTITION in the
  // same window, archived when tagged duckdb_avoid_purge.
  BinlogReader::DdlReplay replay;
  unsigned long long ddl_archived = 0;
  bool ddl_mixed = false;
  // Sorted runs in the copy (DWL#24 24b): live runs, the purged rows read
  // back from the binary log (appended as they come: one run), the archived
  // runs.
  auto cluster_runs = [&]() -> unsigned long long {
    if (!clustered) return 0;
    const unsigned long long live =
        rows == 0 ? 0 : (rows + run_rows - 1) / run_rows;
    return std::max<unsigned long long>(
        1, live + (purged_count > 0 ? 1 : 0) + (ddl_archived > 0 ? 1 : 0) +
               archived_runs);
  };
  if (ddl_refresh && retain_history && !refresh_from.empty()) {
    progress.phase("reading purges from the binary log");
    std::vector<TableName> names = refresh_from.names;
    if (names.empty()) names.push_back(TableName{db, name});
    if (refresh_from.first_removes)
      replay.removals.push_back(
          {refresh_from.first_tagged, refresh_from.first_time});
    if (BinlogReader::purged_rows(
            BinlogPos{refresh_from.file, refresh_from.pos}, load_position,
            names, &purged, &err, &replay))
      return rollback("cannot read the purges of the table since the DDL "
                      "from the binary log (their rows would be lost from "
                      "the history): " +
                      err);
    for (const auto &p : purged) purged_count += p.rows.size();
  }

  progress.rows(rows);
  progress.phase("committing");
  // T1: close the appender (clustered: sort the last run), check the
  // count, commit the build table.
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (clustered) {
              if (close_run(c, e)) return true;
            } else {
              if (duckdb_appender_close(app) == DuckDBError) {
                *e = duckdb_appender_error(app);
                return true;
              }
              duckdb_appender_destroy(&app);
              app = nullptr;
            }
            std::string count;
            if (query_value_sql(c, "SELECT count(*) FROM " + target, &count,
                                e))
              return true;
            if (count != std::to_string(rows)) {
              *e = "row count mismatch: InnoDB " + std::to_string(rows) +
                   ", DuckDB " + count;
              return true;
            }
            for (const auto &p : purged)
              if (append_archived_rows(c, p.info, db, build_name, p.rows, e))
                return true;
            // Only a refresh after DDL has removals (and an old copy).
            if (!replay.removals.empty() && existing != nullptr &&
                archive_ddl_removed(c, db, src_table, build_name, replay,
                                    column_types, column_renames,
                                    weighted.size(), indexed,
                                    split_names(existing->pk_columns),
                                    pk_names, &ddl_archived, &ddl_mixed, e))
              return true;
            // MTR (DWL#10 10c): a copy that differs from InnoDB, for the
            // consistency check to find: one value of the first non-key
            // column of one row set to NULL.
            DBUG_EXECUTE_IF("duckdb_load_plant_difference", {
              for (Field *f : fields) {
                if (std::find(pk_names.begin(), pk_names.end(),
                              std::string(f->field_name)) != pk_names.end())
                  continue;
                if (run_sql(c,
                            "UPDATE " + target + " SET " +
                                quote_ident(f->field_name) +
                                " = NULL WHERE rowid = (SELECT min(rowid) "
                                "FROM " + target + ")",
                            e))
                  return true;
                break;
              }
            });
            return crash_point("duckdb_crash_load_t1") ||
                   run_sql(c, "COMMIT", e);
          },
          &err))
    return rollback(err);
  crash_point("duckdb_crash_load_between");
  if (ddl_mixed)
    DUCKDB_LOG_WARNING(
        "%s: rows removed by TRUNCATE or DROP / TRUNCATE PARTITION while its "
        "copy waited for its refresh, by statements tagged duckdb_avoid_purge "
        "and untagged ones: which removed which rows is unknown, so they are "
        "all kept as archived rows (duckdb_history_ddl_mixed_windows); "
        "duckdb_history_delete removes those that should be gone",
        full.c_str());
  if (ddl_archived > 0)
    DUCKDB_LOG_INFO(
        "%s: %llu rows removed by TRUNCATE or DROP / TRUNCATE PARTITION "
        "tagged duckdb_avoid_purge kept as archived rows",
        full.c_str(), ddl_archived);

  // From here a failure rolls back T2 and drops the build table.
  auto fail_t2 = [&](const std::string &msg) {
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          run_sql(c, "ROLLBACK", e);
          return run_sql(c, "DROP TABLE IF EXISTS " + target, e);
        },
        &ignored);
    return report("SECONDARY_LOAD of " + full + " failed: " + msg);
  };

  // Resync of a loaded history table: the archived rows are taken from the
  // old copy in T2, so every purge the applier read before the load position
  // must be committed there first (later it would be skipped as a change of
  // the old copy). Writes on the table are blocked during the load, so
  // nothing after the load position concerns it.
  // A DDL on the table before the load position: the applier's refresh
  // needs the metadata lock we hold, so we stop instead of both waiting.
  if (resync) {
    switch (wait_for_applier(thd, load_position, 60000, "the resync", nullptr,
                             nullptr, nullptr, &full)) {
      case WaitResult::APPLIED:
        break;
      case WaitResult::NOT_RUNNING:
        warn(thd, "the binlog applier is not running: changes of " + full +
                      " it has not applied are not in the archived rows");
        break;
      case WaitResult::REFRESHING:
        return fail_t2("the binlog applier is refreshing the copy after a "
                       "DDL on the table; run the statement again when the "
                       "refresh is done");
      case WaitResult::KILLED:
        return fail_t2("interrupted while waiting for the binlog applier");
      case WaitResult::TIMEOUT:
        return fail_t2("the binlog applier has not reached the load position " +
                       load_position.file + ":" +
                       std::to_string(load_position.pos) +
                       " within 60 s; try again");
    }
  }

  progress.phase(retain_history || takeover ? "copying archived rows, swapping"
                                            : "swapping the copy");
  // T2, under apply_mutex like every registry writer: archived rows, swap,
  // registry row.
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
            if (replace) {
              // Archived rows kept, then the new copy replaces the old one
              // (for adopt_history_from, the other table's copy).
              if ((keep_archived &&
                   (copy_archived_rows(c, src_db, src_table, db, build_name,
                                       column_types, column_renames,
                                       weighted.size(), indexed,
                                       archived_order, run_rows,
                                       &archived_runs, e) ||
                    backfill_archived_weights(c, db, build_name, weighted,
                                              e))) ||
                  run_sql(c, "DROP TABLE " + lake_table(src_db, src_table),
                          e) ||
                  (adopt && run_sql(c,
                                    "DELETE FROM lake.__mysql.tables" +
                                        registry_where(src_db, src_table),
                                    e)))
                return true;
            }
            if (run_sql(c,
                        "ALTER TABLE " + target + " RENAME TO " +
                            quote_ident(name),
                        e))
              return true;
            // The DELETE is a safety net: a leftover registry row is replaced.
            return run_sql(c,
                           "DELETE FROM lake.__mysql.tables" +
                               registry_where(db, name),
                           e) ||
                   run_sql(c,
                           "INSERT INTO lake.__mysql.tables (db, tbl, "
                           "retain_history, state, load_gtid_set, loaded_at, "
                           "load_binlog_file, load_binlog_pos, pk_columns, "
                           "weight_columns, undo_days, column_defs, "
                           "cluster_by, cluster_runs) VALUES (" +
                               quote_literal(db) + ", " + quote_literal(name) +
                               ", " + (retain_history ? "true" : "false") +
                               ", 'loaded', " + quote_literal(gtids) +
                               ", now(), " +
                               quote_literal(load_position.file) + ", " +
                               std::to_string(load_position.pos) + ", " +
                               quote_literal(join_names(pk_names)) + ", " +
                               quote_literal(weight_names) + ", " +
                               std::to_string(undo_days) + ", " +
                               quote_literal(
                                   join_column_defs(fields, signatures)) +
                               ", " + quote_literal(cluster_column) + ", " +
                               std::to_string(cluster_runs()) + ")",
                           e) ||
                   crash_point("duckdb_crash_load_t2") ||
                   run_sql(c, "COMMIT", e);
          },
          &err))
    return fail_t2(err);

  // A refresh updates the entry in place: handlers keep its lock.
  if (adopt) Registry::instance().remove(src_db, src_table);
  Registry::instance().add(db, name, retain_history, gtids, load_position,
                           join_names(pk_names), weight_names, undo_days,
                           cluster_column, cluster_runs());
  // DWL#8 undo: the column of the rows marked by an undoable delete, added
  // after the swap (the load appends whole chunks of the other columns;
  // adding a column is metadata only in DuckDB).
  if (undo_days > 0) {
    std::string ue;
    if (con->run("ALTER TABLE " + lake_table(db, name) +
                     " ADD COLUMN IF NOT EXISTS \"__deleted_by\" UBIGINT",
                 &ue))
      DUCKDB_LOG_WARNING(
          "%s: cannot add the undo column (__deleted_by): %s; history "
          "requests on it keep no undo until it is loaded again",
          full.c_str(), ue.c_str());
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  const std::string action =
      ddl_refresh ? "refreshed"
                  : adopt ? "loaded (adopting the history copy " + src_full +
                                ")"
                          : resync ? "resynced" : takeover ? "reattached"
                                                           : "loaded";
  DUCKDB_LOG_INFO("%s %s %s the lake: %llu rows in %.1f s%s%s%s",
                  action.c_str(), full.c_str(), replace ? "in" : "into", rows,
                  secs, retain_history ? " (retain_history)" : "",
                  clustered ? (", sorted by " + cluster_column + " in " +
                               std::to_string(cluster_runs()) + " run" +
                               (cluster_runs() > 1 ? "s" : ""))
                                  .c_str()
                            : "",
                  purged_count > 0
                      ? (", " + std::to_string(purged_count) +
                         " rows purged since the DDL kept as archived rows")
                            .c_str()
                      : "");
  return false;
}

bool unload_table_from_lake(THD *thd, const char *db, const char *table,
                            bool explicit_unload) {
  LoadedTable *t = Registry::instance().find(db, table);
  if (t == nullptr) {
    if (!explicit_unload) return false;
    return report(std::string("Table ") + db + "." + table +
                  " is not loaded in secondary engine.");
  }
  // ALTER TABLE ... DROP PARTITION calls the unload (sql/sql_table.cc) like
  // DROP TABLE does. The table stays: the binlog applier refreshes its copy
  // when it reads the statement (DWL#4 step 4d), so we keep it.
  if (!explicit_unload && thd != nullptr &&
      thd->lex->sql_command == SQLCOM_ALTER_TABLE &&
      thd->lex->alter_info != nullptr &&
      (thd->lex->alter_info->flags & Alter_info::ALTER_DROP_PARTITION) != 0)
    return false;

  std::string err;
  // Pending history requests become final before the copy goes (DWL#8).
  if (history_finalize_table(db, table, "unload", &err))
    return report("cannot make the pending history requests final: " + err);
  auto con = Lake::instance().connect(thd, &err);
  if (!con) return report(err);
  // The binlog applier must not write the table while we drop it or mark it
  // stale: it commits under the same mutex and checks the registry under it.
  // It may wait here for one batch commit, or until a large source
  // transaction applied in pieces is committed (DWL#4 step 4c-2).
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());

  // History is never deleted implicitly (DWL#3 step 3b): SECONDARY_UNLOAD of
  // a history table drops it only with the session confirmation; DDL that
  // unloads (DROP TABLE, SECONDARY_ENGINE=NULL) keeps it, stale.
  const bool drop_history =
      t->retain_history && explicit_unload && unload_history_confirmed(thd);
  if (t->retain_history && explicit_unload && !drop_history)
    return report(std::string("SECONDARY_UNLOAD of ") + db + "." + table +
                  " would delete its archived rows, which exist only in the "
                  "lake: SET SESSION duckdb_unload_history_confirm = ON "
                  "first");
  if (t->retain_history && !drop_history) {
    // DDL on a history table: we keep the data and mark the copy stale.
    if (con->run("UPDATE lake.__mysql.tables SET state = 'stale'" +
                     registry_where(db, table),
                 &err))
      return report(err);
    Registry::instance().mark_stale(db, table);
    const std::string msg = std::string("DuckDB copy of ") + db + "." + table +
                            " kept and marked stale: it holds archived rows";
    push_warning_printf(thd, Sql_condition::SL_WARNING,
                        ER_SECONDARY_ENGINE_PLUGIN,
                        ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN), msg.c_str());
    DUCKDB_LOG_WARNING("%s", msg.c_str());
    return false;
  }

  // Classic copy, or a history copy with the confirmation: we drop it.
  // DuckDB reuses its space in repository.duckdb after the next checkpoint.
  if (drop_copy(*con, db, table, &err)) return report(err);
  if (drop_history) {
    DUCKDB_LOG_WARNING(
        "unloaded %s.%s from the lake with its archived rows "
        "(duckdb_unload_history_confirm=ON)",
        db, table);
  } else {
    DUCKDB_LOG_INFO("unloaded %s.%s from the lake", db, table);
  }
  return false;
}

bool discard_stale_copy(THD *thd, const std::string &spec) {
  std::string db, table, err;
  if (parse_table_name(spec, "", &db, &table))
    return report("duckdb_discard_stale_copy must be \"db.table\"");
  const std::string full = db + "." + table;
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state))
    return report("there is no copy named " + full + " in the lake");
  if (!state.stale)
    return report("the copy " + full +
                  " is not stale: unload it with ALTER TABLE ... "
                  "SECONDARY_UNLOAD");
  if (state.retain_history && !unload_history_confirmed(thd))
    return report("the copy " + full +
                  " holds archived rows, which exist only in the lake: SET "
                  "SESSION duckdb_unload_history_confirm = ON first");
  // A stale copy is no longer applied, so it can go whether the MySQL table
  // exists or not: dropped, detached with SECONDARY_ENGINE = NULL (then
  // SECONDARY_UNLOAD is not possible), or after a refresh that failed. A
  // table that still has SECONDARY_ENGINE = duckdb is then simply not loaded:
  // its next SECONDARY_LOAD makes a new copy.
  bool exists = false;
  if (mysql_table_exists(thd, db, table, &exists, &err)) return report(err);
  auto con = Lake::instance().connect(thd, &err);
  if (!con) return report(err);
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  if (drop_copy(*con, db, table, &err)) return report(err);
  DUCKDB_LOG_WARNING("discarded the stale copy %s from the lake%s%s",
                     full.c_str(),
                     state.retain_history ? " with its archived rows" : "",
                     exists ? " (the MySQL table exists and is not loaded "
                              "now)"
                            : "");
  return false;
}

bool rename_in_lake(Lake::Connection &con, const std::string &db,
                    const std::string &table, const std::string &new_db,
                    const std::string &new_table, std::string *err) {
  // An unload holds the same mutex.
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state)) return false;
  TableState other;
  if (Registry::instance().snapshot(new_db, new_table, &other)) {
    *err = "the lake already has a copy named " + new_db + "." + new_table;
    return true;
  }
  // A refresh waiting for this RENAME reads the purges since its DDL under
  // every name the table had (DWL#11 11c-1).
  std::string pending_from = state.pending_from;
  if (state.refresh_pending) {
    RefreshFrom from = decode_refresh_from(state.pending_from);
    if (!from.empty()) {
      from.names.push_back(TableName{new_db, new_table});
      pending_from = encode_refresh_from(from);
    }
  }
  const bool failed = con.execute(
      [&](duckdb_connection c, std::string *e) {
        bool f = (db != new_db && ensure_lake_schema(c, new_db, e)) ||
                 run_sql(c, "BEGIN TRANSACTION", e);
        if (!f && db == new_db) {
          f = run_sql(c,
                      "ALTER TABLE " + lake_table(db, table) + " RENAME TO " +
                          quote_ident(new_table),
                      e);
        } else if (!f) {
          // DuckDB renames within a schema only: we copy the table (all its
          // rows, archived ones included) and drop the old one.
          f = run_sql(c,
                      "CREATE TABLE " + lake_table(new_db, new_table) +
                          " AS SELECT * FROM " + lake_table(db, table),
                      e) ||
              run_sql(c, "DROP TABLE " + lake_table(db, table), e);
        }
        f = f ||
            run_sql(c,
                    "UPDATE lake.__mysql.tables SET db = " +
                        quote_literal(new_db) + ", tbl = " +
                        quote_literal(new_table) + ", pending_from = " +
                        quote_literal(pending_from) +
                        registry_where(db, table),
                    e) ||
            run_sql(c, "COMMIT", e);
        if (f) {
          std::string ignored;
          run_sql(c, "ROLLBACK", &ignored);
        }
        return f;
      },
      err);
  if (failed) return true;
  Registry::instance().rename(db, table, new_db, new_table);
  if (state.refresh_pending)
    Registry::instance().mark_refresh_pending(new_db, new_table,
                                              state.pending_renames,
                                              pending_from);
  return false;
}

bool mark_refresh_pending_in_lake(Lake::Connection &con, const std::string &db,
                                  const std::string &table,
                                  const ColumnRenames &renames,
                                  const RefreshFrom &from, std::string *err,
                                  bool refreshing) {
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  const std::string encoded = encode_renames(renames);
  const std::string encoded_from = encode_refresh_from(from);
  Registry::instance().mark_refresh_pending(db, table, encoded, encoded_from,
                                            refreshing);
  return con.run(std::string("UPDATE lake.__mysql.tables SET state = ") +
                     (refreshing ? "'refreshing'" : "'refresh_pending'") +
                     ", pending_renames = " +
                     quote_literal(encoded) +
                     ", pending_from = " + quote_literal(encoded_from) +
                     registry_where(db, table),
                 err);
}

bool mark_stale_in_lake(Lake::Connection &con, const std::string &db,
                        const std::string &table, std::string *err) {
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  // The registry first: the reader stops applying changes to it even if the
  // lake cannot be written now.
  Registry::instance().mark_stale(db, table);
  return con.run("UPDATE lake.__mysql.tables SET state = 'stale'" +
                     registry_where(db, table),
                 err);
}

// DWL#13 step 4: duckdb_rewrite_copy(). The copy is rebuilt from itself
// (DuckDB to DuckDB: every hidden column, weights and __archived_at included,
// is already there, so the rows stay exactly as they are) in the order a load
// gives: the live rows by cluster_by (its weight column when it has one) or
// by the primary key, then for a history copy the archived rows, by
// cluster_by or else by __archived_at, so LIVE queries skip them again. We
// hold apply_mutex from the start: the applier waits (its binary logs are
// held) and no change can be missed; writes on InnoDB never wait. Sorted
// runs of at most a quarter of duckdb_memory_limit, one transaction each, as
// the clustered load (DWL#24 24b: a temporary table dropped inside a
// transaction keeps its space until COMMIT); the swap is one more
// transaction. A crash leaves a <table>__duckdb_rewrite table, dropped when
// the lake opens.
bool rewrite_copy(THD *thd, const std::string &db, const std::string &name,
                  std::string *summary, std::string *err) {
  const std::string full = db + "." + name;
  TableState state;
  if (!Registry::instance().snapshot(db, name, &state)) {
    *err = full + " has no DuckDB copy";
    return true;
  }
  if (state.stale || state.refresh_pending || state.refreshing) {
    *err = "the copy of " + full +
           " is stale or waiting for its refresh after DDL: nothing to "
           "rewrite";
    return true;
  }
  // Undo marks are never carried through a rebuild (DWL#8), as for a load.
  if (history_finalize_table(db, name, "rewrite", err)) {
    *err = "cannot make the pending history requests final: " + *err;
    return true;
  }
  auto con = Lake::instance().connect(thd, err);
  if (!con) return true;

  const std::vector<std::string> pk = split_names(state.pk_columns);
  const std::vector<std::string> weighted = split_names(state.weight_columns);
  const std::string &cluster = state.cluster_by;
  // A column with a weight string sorts by its weights, as in the load.
  std::string cluster_key;
  if (!cluster.empty()) {
    const bool by_weight =
        std::find(weighted.begin(), weighted.end(), cluster) != weighted.end();
    cluster_key = quote_ident(
        by_weight ? std::string(kWeightPrefix) + cluster : cluster);
  }
  std::string live_order = " ORDER BY ";
  if (!cluster.empty()) live_order += cluster_key + " ASC NULLS LAST";
  std::string keys;
  for (const std::string &k : pk) keys += (keys.empty() ? "" : ", ") + quote_ident(k);
  if (keys.empty()) keys = "rowid";  // never: every copy has a primary key
  live_order += cluster.empty() ? keys : ", " + keys;
  const std::string archived_order =
      " ORDER BY " +
      (cluster.empty() ? std::string("\"__archived_at\" ASC")
                       : cluster_key + " ASC NULLS LAST") +
      ", " + keys;

  const std::string source = lake_table(db, name);
  const std::string build = lake_table(db, name + kRewriteSuffix);
  LoadTracker progress(thd, db, name, false, 0, "duckdb_rewrite_copy");
  progress.phase("waiting for the binlog applier");
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());

  unsigned long long live_runs = 0, archived_runs = 0, rows = 0;
  const auto start = std::chrono::steady_clock::now();
  auto drop_build = [&]() {
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          run_sql(c, "ROLLBACK", e);
          return run_sql(c, "DROP TABLE IF EXISTS " + build, e);
        },
        &ignored);
  };
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            std::string max_rowid, ncols, before;
            if (run_sql(c, "DROP TABLE IF EXISTS " + build, e) ||
                run_sql(c,
                        "CREATE TABLE " + build + " AS SELECT * FROM " +
                            source + " LIMIT 0",
                        e) ||
                query_value_sql(c,
                                "SELECT COALESCE(max(rowid), -1) FROM " +
                                    source,
                                &max_rowid, e) ||
                query_value_sql(c,
                                "SELECT count(*) FROM duckdb_columns() WHERE "
                                "database_name = 'lake' AND schema_name = " +
                                    quote_literal(db) + " AND table_name = " +
                                    quote_literal(name),
                                &ncols, e) ||
                query_value_sql(c, "SELECT count(*) FROM " + source, &before,
                                e))
              return true;
            // The run: a quarter of the memory limit, 32 bytes a column as
            // the estimate of a row in memory, whole row groups.
            const unsigned long long row_bytes =
                std::max<unsigned long long>(32ULL * std::stoull(ncols), 64);
            const unsigned long long group = 122880;
            unsigned long long run_rows = memory_limit_bytes() / 4 / row_bytes;
            run_rows = std::max<unsigned long long>(run_rows / group, 1) * group;
            DBUG_EXECUTE_IF("duckdb_load_small_runs",
                            run_rows = duckdb_vector_size(););
            const long long last = std::stoll(max_rowid);
            auto pass = [&](const std::string &where, const std::string &order,
                            unsigned long long *runs) {
              for (long long from = 0; from <= last;
                   from += static_cast<long long>(run_rows)) {
                std::string n;
                const std::string range =
                    "rowid >= " + std::to_string(from) + " AND rowid < " +
                    std::to_string(from + static_cast<long long>(run_rows));
                if (run_sql(c, "BEGIN TRANSACTION", e) ||
                    // An INSERT returns the rows it inserted.
                    query_value_sql(c,
                                    "INSERT INTO " + build + " SELECT * FROM " +
                                        source + " WHERE " + where + range +
                                        order,
                                    &n, e) ||
                    run_sql(c, "COMMIT", e))
                  return true;
                if (n != "0") {
                  ++*runs;
                  rows += std::stoull(n);
                  progress.rows(rows);
                }
              }
              return false;
            };
            progress.phase("rewriting the live rows");
            if (pass(state.retain_history ? "\"__archived_at\" IS NULL AND " : "",
                     live_order, &live_runs))
              return true;
            if (state.retain_history) {
              progress.phase("rewriting the archived rows");
              if (pass("\"__archived_at\" IS NOT NULL AND ", archived_order,
                       &archived_runs))
                return true;
            }
            if (std::to_string(rows) != before) {
              *e = "row count mismatch: " + before + " in the copy, " +
                   std::to_string(rows) + " rewritten";
              return true;
            }
            crash_point("duckdb_crash_rewrite_between");
            progress.phase("swapping the copy");
            const unsigned long long runs =
                cluster.empty() ? 0
                                : std::max<unsigned long long>(
                                      live_runs + archived_runs, 1);
            return run_sql(c, "BEGIN TRANSACTION", e) ||
                   run_sql(c, "DROP TABLE " + source, e) ||
                   run_sql(c,
                           "ALTER TABLE " + build + " RENAME TO " +
                               quote_ident(name),
                           e) ||
                   run_sql(c,
                           "UPDATE lake.__mysql.tables SET cluster_runs = " +
                               std::to_string(runs) + registry_where(db, name),
                           e) ||
                   run_sql(c, "COMMIT", e);
          },
          err)) {
    drop_build();
    *err = "rewriting the copy of " + full + " failed: " + *err;
    return true;
  }
  if (!cluster.empty())
    Registry::instance().set_cluster_runs(
        db, name, std::max<unsigned long long>(live_runs + archived_runs, 1));
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  char text[512];
  snprintf(text, sizeof(text),
           "rewrote %s: %llu rows in %.1f s, live rows in %llu run(s) by %s%s",
           full.c_str(), rows, secs, live_runs,
           cluster.empty() ? "primary key" : cluster.c_str(),
           state.retain_history
               ? (", archived rows in " + std::to_string(archived_runs) +
                  " run(s) by " +
                  (cluster.empty() ? std::string("__archived_at") : cluster))
                     .c_str()
               : "");
  *summary = text;
  DUCKDB_LOG_INFO("%s", text);
  return false;
}

unsigned long long ddl_mixed_windows() { return g_ddl_mixed_windows.load(); }

}  // namespace duckdb_se
