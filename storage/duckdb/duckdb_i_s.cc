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

#include "storage/duckdb/duckdb_i_s.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "mysql/plugin.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"  // PROCESS_ACL
#include "sql/auth/sql_security_ctx.h"
#include "sql/field.h"
#include "sql/sql_class.h"
#include "sql/sql_show.h"  // schema_table_store_record
#include "sql/table.h"     // ST_FIELD_INFO, ST_SCHEMA_TABLE
#include "storage/duckdb/duckdb_binlog_reader.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_progress.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_types.h"  // quote_ident, quote_literal

namespace duckdb_se {

namespace {

// Column positions in fields[].
enum Column {
  TABLE_SCHEMA,
  TABLE_NAME,
  STATE,
  RETAIN_HISTORY,
  PRIMARY_KEY,
  WEIGHT_COLUMNS,
  CLUSTER_BY,
  CLUSTER_RUNS,
  LOAD_BINLOG_FILE,
  LOAD_BINLOG_POSITION,
  LOAD_GTID_SET,
  REFRESH_ROWS_DONE,
  REFRESH_ROWS_TOTAL,
  HISTORY_UNDO_DAYS,
  APPLY_LAG_SECONDS,
  APPLIED_ROWS,
  DATA_BYTES
};

ST_FIELD_INFO fields[] = {
    {"TABLE_SCHEMA", NAME_CHAR_LEN, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"TABLE_NAME", NAME_CHAR_LEN, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"STATE", 16, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"RETAIN_HISTORY", 3, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"PRIMARY_KEY", 2048, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr, 0},
    {"WEIGHT_COLUMNS", 2048, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr,
     0},
    // DWL#24 24b: the column the live rows were sorted by at the load
    // ("cluster_by"); NULL: primary key order.
    {"CLUSTER_BY", NAME_CHAR_LEN, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL,
     nullptr, 0},
    // Sorted runs the load wrote (1: fully sorted); NULL when not clustered.
    {"CLUSTER_RUNS", 21, MYSQL_TYPE_LONGLONG, 0,
     MY_I_S_MAYBE_NULL | MY_I_S_UNSIGNED, nullptr, 0},
    {"LOAD_BINLOG_FILE", FN_REFLEN, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL,
     nullptr, 0},
    {"LOAD_BINLOG_POSITION", 21, MYSQL_TYPE_LONGLONG, 0,
     MY_I_S_MAYBE_NULL | MY_I_S_UNSIGNED, nullptr, 0},
    {"LOAD_GTID_SET", 65535, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr,
     0},
    // While the applier refreshes the copy after DDL (STATE REFRESHING):
    // rows copied so far and InnoDB's estimate of the total.
    {"REFRESH_ROWS_DONE", 21, MYSQL_TYPE_LONGLONG, 0,
     MY_I_S_MAYBE_NULL | MY_I_S_UNSIGNED, nullptr, 0},
    {"REFRESH_ROWS_TOTAL", 21, MYSQL_TYPE_LONGLONG, 0,
     MY_I_S_MAYBE_NULL | MY_I_S_UNSIGNED, nullptr, 0},
    // DWL#8: days history requests on it can be undone (0: none).
    {"HISTORY_UNDO_DAYS", 11, MYSQL_TYPE_LONG, 0, MY_I_S_UNSIGNED, nullptr, 0},
    // DWL#11 11f: age of the oldest change not yet in the copy (NULL:
    // applier stopped or in error, stale, refresh queued at the start); rows
    // written in it since the server started.
    {"APPLY_LAG_SECONDS", 12, MYSQL_TYPE_DOUBLE, 0, MY_I_S_MAYBE_NULL, nullptr,
     0},
    {"APPLIED_ROWS", 21, MYSQL_TYPE_LONGLONG, 0, MY_I_S_UNSIGNED, nullptr, 0},
    // DWL#13 step 2: bytes of the storage blocks holding the copy (history
    // rows included), computed only when the query reads the column.
    {"DATA_BYTES", 21, MYSQL_TYPE_LONGLONG, 0,
     MY_I_S_MAYBE_NULL | MY_I_S_UNSIGNED, nullptr, 0},
    {nullptr, 0, MYSQL_TYPE_NULL, 0, 0, nullptr, 0}};

void store(TABLE *table, Column c, const std::string &s) {
  Field *f = table->field[c];
  f->set_notnull();
  f->store(s.data(), s.size(), system_charset_info);
}

// NULL for an empty value (copies loaded before the column was recorded).
void store_or_null(TABLE *table, Column c, const std::string &s) {
  if (s.empty())
    table->field[c]->set_null();
  else
    store(table, c, s);
}

// Registry lists are \x1f separated: shown as "a, b".
std::string list_text(const std::string &s) {
  std::string out;
  for (char ch : s) {
    if (ch == '\x1f')
      out += ", ";
    else
      out += ch;
  }
  return out;
}

// DWL#13 step 2: the distinct persistent blocks of the copy times the block
// size. It reads the copy's storage metadata, which grows with the table, so
// fill_rows() asks only when the query reads DATA_BYTES. Rows not yet
// checkpointed (in the WAL) are not counted; small copies can share a block,
// which then counts in each. true on error.
bool copy_bytes(Lake::Connection *con, const std::string &db,
                const std::string &table, unsigned long long *bytes,
                std::string *err) {
  const std::string name =
      quote_literal("lake." + quote_ident(db) + "." + quote_ident(table));
  const std::string sql =
      "WITH s AS (SELECT block_id, additional_block_ids FROM "
      "pragma_storage_info(" +
      name +
      ") WHERE persistent) "
      "SELECT (count(DISTINCT b) * (SELECT block_size FROM "
      "pragma_database_size() WHERE database_name = 'lake'))::UBIGINT "
      "FROM (SELECT block_id AS b FROM s WHERE block_id IS NOT NULL "
      "UNION ALL SELECT unnest(additional_block_ids) FROM s) blocks";
  std::string value;
  if (con->query_value(sql, &value, err)) return true;
  *bytes = value.empty() ? 0 : std::strtoull(value.c_str(), nullptr, 10);
  return false;
}

int fill_rows(THD *thd, TABLE *table) {
  // The server marks in read_set the columns the query uses (SELECT * marks
  // all; COUNT(*) none): DATA_BYTES costs a scan of each copy's storage
  // metadata, so we compute it only when it is read.
  const bool want_bytes = bitmap_is_set(table->read_set, DATA_BYTES);
  std::unique_ptr<Lake::Connection> con;
  bool con_failed = false;
  for (const Registry::Listed &l : Registry::instance().list()) {
    store(table, TABLE_SCHEMA, l.db);
    store(table, TABLE_NAME, l.table);
    LoadProgress p;
    // Queued on the refresh worker (DWL#11 11c-2) or being refreshed.
    const bool refreshing =
        l.state.refreshing || (load_progress(l.db, l.table, &p) && p.refresh);
    store(table, STATE,
          l.state.stale             ? "STALE"
          : refreshing              ? "REFRESHING"
          : l.state.refresh_pending ? "REFRESH_PENDING"
          : l.state.diverged        ? "DIVERGED"
                                    : "LOADED");
    store(table, RETAIN_HISTORY, l.state.retain_history ? "YES" : "NO");
    store_or_null(table, PRIMARY_KEY, list_text(l.state.pk_columns));
    store_or_null(table, WEIGHT_COLUMNS, list_text(l.state.weight_columns));
    store_or_null(table, CLUSTER_BY, l.state.cluster_by);
    if (l.state.cluster_by.empty()) {
      table->field[CLUSTER_RUNS]->set_null();
    } else {
      table->field[CLUSTER_RUNS]->set_notnull();
      table->field[CLUSTER_RUNS]->store(
          static_cast<longlong>(l.state.cluster_runs), true);
    }
    if (l.state.load_position.empty()) {
      table->field[LOAD_BINLOG_FILE]->set_null();
      table->field[LOAD_BINLOG_POSITION]->set_null();
    } else {
      store(table, LOAD_BINLOG_FILE, l.state.load_position.file);
      table->field[LOAD_BINLOG_POSITION]->set_notnull();
      table->field[LOAD_BINLOG_POSITION]->store(
          static_cast<longlong>(l.state.load_position.pos), true);
    }
    store_or_null(table, LOAD_GTID_SET, l.load_gtid_set);
    if (refreshing) {
      table->field[REFRESH_ROWS_DONE]->set_notnull();
      table->field[REFRESH_ROWS_DONE]->store(
          static_cast<longlong>(p.rows_done), true);
      table->field[REFRESH_ROWS_TOTAL]->set_notnull();
      table->field[REFRESH_ROWS_TOTAL]->store(
          static_cast<longlong>(p.rows_total), true);
    } else {
      table->field[REFRESH_ROWS_DONE]->set_null();
      table->field[REFRESH_ROWS_TOTAL]->set_null();
    }
    table->field[HISTORY_UNDO_DAYS]->set_notnull();
    table->field[HISTORY_UNDO_DAYS]->store(
        static_cast<longlong>(l.state.undo_days), true);
    const BinlogReader::TableApply ta = BinlogReader::instance().table_apply(
        l.db, l.table, refreshing || l.state.refresh_pending);
    if (l.state.stale || !ta.lag_known) {
      table->field[APPLY_LAG_SECONDS]->set_null();
    } else {
      table->field[APPLY_LAG_SECONDS]->set_notnull();
      // Milliseconds are enough: as duckdb_apply_lag_seconds (%.3f).
      table->field[APPLY_LAG_SECONDS]->store(
          static_cast<double>(static_cast<long long>(ta.lag_seconds * 1000)) /
          1000);
    }
    table->field[APPLIED_ROWS]->set_notnull();
    table->field[APPLIED_ROWS]->store(
        static_cast<longlong>(ta.applied_rows), true);
    unsigned long long bytes = 0;
    std::string err;
    if (want_bytes && !con && !con_failed) {
      con = Lake::instance().connect(thd, &err);
      con_failed = !con;
    }
    // NULL when not read, or when the size cannot be read (lake closing).
    if (con && !copy_bytes(con.get(), l.db, l.table, &bytes, &err)) {
      table->field[DATA_BYTES]->set_notnull();
      table->field[DATA_BYTES]->store(static_cast<longlong>(bytes), true);
    } else {
      table->field[DATA_BYTES]->set_null();
    }
    if (schema_table_store_record(thd, table)) return 1;
  }
  return 0;
}

int fill(THD *thd, Table_ref *tables, Item *) {
  // As InnoDB's INFORMATION_SCHEMA tables: names of every table in the lake.
  if (!thd->security_context()->check_access(PROCESS_ACL)) return 0;
  if (!Lake::instance().is_open()) return 0;
  try {
    return fill_rows(thd, tables->table);
  } catch (...) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "INFORMATION_SCHEMA.DUCKDB_TABLES: internal error");
    return 1;
  }
}

}  // namespace

st_mysql_information_schema i_s_tables_descriptor = {
    MYSQL_INFORMATION_SCHEMA_INTERFACE_VERSION};

int i_s_tables_init(void *p) {
  auto *schema = static_cast<ST_SCHEMA_TABLE *>(p);
  schema->fields_info = fields;
  schema->fill_table = fill;
  return 0;
}

}  // namespace duckdb_se
