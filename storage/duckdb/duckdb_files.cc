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

#include "storage/duckdb/duckdb_files.h"

#include <openssl/evp.h>

#include <cctype>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "duckdb.h"
#include "m_string.h"  // STRING_WITH_LEN
#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"    // FILE_ACL, SELECT_ACL
#include "sql/auth/auth_common.h"  // check_table_access
#include "sql/auth/sql_security_ctx.h"
#include "sql/binlog.h"  // mysql_bin_log
#include "sql/debug_sync.h"  // DEBUG_SYNC (MTR)
#include "sql/derror.h"  // ER_THD
#include "sql/mysqld.h"  // opt_bin_log, server_uuid
#include "sql/sql_class.h"
#include "sql/table.h"  // Table_ref
#include "storage/duckdb/duckdb_applier.h"  // read_applied_position
#include "storage/duckdb/duckdb_backup.h"   // gtids_at_position
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_live_import.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_udf.h"
#include "storage/duckdb/duckdb_offload.h"   // offload_wait_timeout_ms
#include "storage/duckdb/duckdb_progress.h"  // wait_for_applier
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_types.h"  // quote_ident, quote_literal

namespace duckdb_se {

namespace {

namespace fs = std::filesystem;

constexpr const char *kExport = "duckdb_export";
constexpr const char *kImport = "duckdb_import";
constexpr const char *kManifestFile = "manifest.json";
constexpr char kReaderPrivilege[] = "DUCKDB_HISTORY_READER";

// One export at a time: they read whole tables and write large files.
std::mutex g_export_mutex;

struct UdfState {
  bool done{false};
  bool failed{false};
  std::string text;
};

// ------------------------------------------------------------- helpers

// One row of text values (NULL as ""); *found false if there is no row.
bool query_row(duckdb_connection c, const std::string &sql,
               std::vector<std::string> *row, bool *found, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  *found = duckdb_row_count(&res) > 0;
  row->clear();
  if (*found)
    for (idx_t col = 0; col < duckdb_column_count(&res); col++) {
      char *v = duckdb_value_varchar(&res, col, 0);
      row->emplace_back(v != nullptr ? v : "");
      duckdb_free(v);
    }
  duckdb_destroy_result(&res);
  return false;
}

// The first column of every row, as text.
bool query_list(duckdb_connection c, const std::string &sql,
                std::vector<std::string> *out, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  out->clear();
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    char *v = duckdb_value_varchar(&res, 0, r);
    out->emplace_back(v != nullptr ? v : "");
    duckdb_free(v);
  }
  duckdb_destroy_result(&res);
  return false;
}

// A statement's changed-row count (COPY ... TO returns the rows written).
bool query_changed(duckdb_connection c, const std::string &sql,
                   unsigned long long *n, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  *n = duckdb_rows_changed(&res);
  duckdb_destroy_result(&res);
  return false;
}

std::string json_string(const std::string &s) {
  std::string o = "\"";
  for (unsigned char ch : s) {
    switch (ch) {
      case '"':
        o += "\\\"";
        break;
      case '\\':
        o += "\\\\";
        break;
      case '\n':
        o += "\\n";
        break;
      case '\r':
        o += "\\r";
        break;
      case '\t':
        o += "\\t";
        break;
      default:
        if (ch < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", ch);
          o += buf;
        } else {
          o += static_cast<char>(ch);
        }
    }
  }
  return o + "\"";
}


// "db.table", or "table" in the session's database; backquotes ignored.
bool parse_table(THD *thd, const std::string &spec, std::string *db,
                 std::string *table) {
  std::string clean;
  for (char ch : spec)
    if (ch != '`') clean += ch;
  const size_t dot = clean.find('.');
  if (dot == std::string::npos) {
    if (thd->db().str == nullptr) return true;
    *db = std::string(thd->db().str, thd->db().length);
    *table = clean;
  } else {
    *db = clean.substr(0, dot);
    *table = clean.substr(dot + 1);
  }
  return db->empty() || table->empty() ||
         table->find('.') != std::string::npos;
}

// A file name from a table name: letters, digits, '_', '-' and '$' kept,
// every other byte as %XX (names are UTF-8 and may hold any character).
std::string file_part(const std::string &name) {
  static const char digits[] = "0123456789ABCDEF";
  std::string o;
  for (unsigned char ch : name) {
    if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '$') {
      o += static_cast<char>(ch);
    } else {
      o += '%';
      o += digits[ch >> 4];
      o += digits[ch & 15];
    }
  }
  return o;
}

// name \x1f signature entries joined by \x1e (duckdb_load.cc column_defs);
// the signature starts with "<duckdb type>|<MySQL type>|...".
struct ColumnDef {
  std::string name, mysql_type;
};

bool split_defs(const std::string &joined, std::vector<ColumnDef> *out) {
  size_t start = 0;
  while (start < joined.size()) {
    size_t end = joined.find('\x1e', start);
    if (end == std::string::npos) end = joined.size();
    const std::string entry = joined.substr(start, end - start);
    const size_t sep = entry.find('\x1f');
    if (sep == std::string::npos) return true;
    ColumnDef d;
    d.name = entry.substr(0, sep);
    const std::string sig = entry.substr(sep + 1);
    const size_t a = sig.find('|');
    if (a == std::string::npos) return true;
    // The MySQL type ends at the next "|null" / "|not null" (ENUM values may
    // hold '|').
    size_t b = sig.rfind("|not null");
    if (b == std::string::npos || b < a) b = sig.rfind("|null");
    if (b == std::string::npos || b < a) return true;
    d.mysql_type = sig.substr(a + 1, b - a - 1);
    out->push_back(std::move(d));
    start = end + 1;
  }
  return false;
}

// Fractional digits of "time(3)", "timestamp(6)": 0 without.
unsigned fsp_of(const std::string &mysql_type) {
  const size_t open = mysql_type.find('(');
  if (open == std::string::npos) return 0;
  return static_cast<unsigned>(std::atoi(mysql_type.c_str() + open + 1));
}

bool starts_with(const std::string &s, const char *prefix) {
  return s.rfind(prefix, 0) == 0;
}

// Two digits at least: lpad would cut longer numbers (838 hours).
std::string two_digits(const std::string &expr) {
  return "(CASE WHEN " + expr + " < 10 THEN '0' ELSE '' END || CAST(" + expr +
         " AS VARCHAR))";
}

// MySQL TIME, kept as signed microseconds, as MySQL prints it.
std::string time_text(const std::string &col, unsigned fsp) {
  const std::string a = "abs(" + col + ")";
  std::string s = "CASE WHEN " + col + " IS NULL THEN NULL ELSE (CASE WHEN " +
                  col + " < 0 THEN '-' ELSE '' END) || " +
                  two_digits(a + " // 3600000000") + " || ':' || " +
                  two_digits(a + " // 60000000 % 60") + " || ':' || " +
                  two_digits(a + " // 1000000 % 60");
  if (fsp > 0)
    s += " || '.' || substr(lpad(CAST(" + a + " % 1000000 AS VARCHAR), 6, " +
         "'0'), 1, " + std::to_string(fsp) + ")";
  return s + " END";
}

// A TIMESTAMP kept in UTC: Parquet marks it as UTC, text says +00:00.
std::string utc_value(const std::string &col, unsigned fsp,
                      const std::string &format) {
  if (format == "parquet") return "timezone('UTC', " + col + ")";
  std::string s = "strftime(" + col + ", '%Y-%m-%d %H:%M:%S')";
  if (fsp > 0)
    s += " || '.' || substr(strftime(" + col + ", '%f'), 1, " +
         std::to_string(fsp) + ")";
  return s + " || '+00:00'";
}

// ------------------------------------------------------------- export

struct ExportTable {
  std::string db, tbl;
  bool history{false};  // FULL scope on a history table
  std::string select;   // the query COPY writes
  std::string file;     // the file name in the directory
  std::vector<ColumnDef> columns;
  unsigned long long rows{0};
  std::string sha256;
};

bool export_options(duckdb_connection c, const std::string &json,
                    std::string *dir, std::vector<std::string> *tables,
                    std::string *format, std::string *scope,
                    std::string *refusal) {
  const std::string j = "CAST(" + quote_literal(json) + " AS JSON)";
  std::string e;
  std::vector<std::string> row;
  bool found = false;
  if (query_row(c, "SELECT json_type(" + j + ")", &row, &found, &e) ||
      !found || row[0] != "OBJECT") {
    *refusal = "a JSON object is expected, for example "
               "'{\"dir\": \"exp1\", \"tables\": [\"shop.orders\"]}'";
    return false;
  }
  std::vector<std::string> keys;
  if (query_list(c, "SELECT unnest(json_keys(" + j + "))", &keys, &e)) {
    *refusal = e;
    return false;
  }
  for (const std::string &k : keys)
    if (k != "dir" && k != "tables" && k != "format" && k != "scope") {
      *refusal = "unknown key \"" + k + "\" (dir, tables, format, scope)";
      return false;
    }
  if (query_row(c,
                "SELECT coalesce(json_extract_string(" + j +
                    ", '$.dir'), ''), coalesce(lower(json_extract_string(" +
                    j + ", '$.format')), 'parquet'), coalesce(upper("
                        "json_extract_string(" +
                    j + ", '$.scope')), 'LIVE'), coalesce(json_type(" + j +
                    ", '$.tables'), '')",
                &row, &found, &e)) {
    *refusal = e;
    return false;
  }
  *dir = row[0];
  *format = row[1];
  *scope = row[2];
  if (dir->empty()) {
    *refusal = "\"dir\" is required: a new directory under duckdb_files_path";
    return false;
  }
  if (*format != "parquet" && *format != "csv" && *format != "json") {
    *refusal = "format is \"parquet\" (the default), \"csv\" or \"json\"";
    return false;
  }
  if (*scope != "LIVE" && *scope != "FULL") {
    *refusal = "scope is \"LIVE\" (the default) or \"FULL\"";
    return false;
  }
  if (row[3] != "ARRAY") {
    *refusal = "\"tables\" is required: a list of table names, for example "
               "[\"shop.orders\", \"shop.customers\"]";
    return false;
  }
  std::vector<std::string> types;
  if (query_list(c,
                 "SELECT json_type(x) FROM (SELECT unnest(CAST(json_extract(" +
                     j + ", '$.tables') AS JSON[])) AS x)",
                 &types, &e) ||
      query_list(c,
                 "SELECT x ->> '$' FROM (SELECT unnest(CAST(json_extract(" +
                     j + ", '$.tables') AS JSON[])) AS x)",
                 tables, &e)) {
    *refusal = e;
    return false;
  }
  for (const std::string &t : types)
    if (t != "VARCHAR") {
      *refusal = "\"tables\" lists table names as strings";
      return false;
    }
  if (tables->empty()) {
    *refusal = "\"tables\" is empty";
    return false;
  }
  return false;
}

bool run_export(THD *thd, const std::string &spec, std::string *text,
                std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
    return true;
  }
  Lake &lake = Lake::instance();
  if (!lake.is_open()) {
    *err = "the DuckDB repository is not open (duckdb_enable)";
    return true;
  }
  if (!thd->security_context()->check_access(FILE_ACL)) {
    *err = "the FILE privilege is required";
    return true;
  }
  const std::string &files_path = lake.files_path();
  if (files_path.empty()) {
    *err = "duckdb_files_path is not set: imports and exports use only that "
           "directory (set it in the configuration and restart)";
    return true;
  }
  {
    std::error_code ec;
    if (!fs::is_directory(files_path, ec)) {
      *err = "duckdb_files_path " + files_path + " is not a directory";
      return true;
    }
  }
  std::string lake_err;
  std::unique_ptr<Lake::Connection> con = lake.connect(thd, &lake_err);
  if (con == nullptr) {
    *err = lake_err;
    return true;
  }
  std::string dir_arg, format, scope, refusal;
  std::vector<std::string> names;
  if (con->execute(
          [&](duckdb_connection c, std::string *) {
            export_options(c, spec, &dir_arg, &names, &format, &scope,
                           &refusal);
            return false;
          },
          &lake_err)) {
    *err = lake_err;
    return true;
  }
  if (!refusal.empty()) {
    *err = refusal;
    return true;
  }
  if (dir_arg[0] == '/' || dir_arg.find("..") != std::string::npos ||
      dir_arg.find('\'') != std::string::npos) {
    *err = "\"dir\" must be a path relative to duckdb_files_path, without "
           "'..' or quotes: '" +
           dir_arg + "'";
    return true;
  }
  const fs::path dir = fs::path(files_path) / dir_arg;
  {
    std::error_code ec;
    if (fs::exists(dir, ec)) {
      *err = dir_arg + " exists: an export writes a new directory";
      return true;
    }
  }
  const char *ext = format == "parquet" ? ".parquet"
                    : format == "csv"   ? ".csv"
                                        : ".json";

  // The tables: privileges, copies, columns.
  std::vector<ExportTable> tables;
  std::set<std::pair<std::string, std::string>> seen;
  for (const std::string &n : names) {
    ExportTable t;
    if (parse_table(thd, n, &t.db, &t.tbl)) {
      *err = "a table must be given as db.table (or table, with a default "
             "database): '" +
             n + "'";
      return true;
    }
    if (!seen.insert({t.db, t.tbl}).second) {
      *err = t.db + "." + t.tbl + " is listed twice";
      return true;
    }
    Table_ref tl(t.db.c_str(), t.db.size(), t.tbl.c_str(), t.tbl.size(),
                 t.tbl.c_str(), TL_READ);
    if (check_table_access(thd, SELECT_ACL, &tl, false, 1, true)) {
      *err = "SELECT privilege on " + t.db + "." + t.tbl + " is required";
      return true;
    }
    TableState state;
    if (!Registry::instance().snapshot(t.db, t.tbl, &state)) {
      *err = t.db + "." + t.tbl +
             " has no DuckDB copy: an export reads the copies (InnoDB and "
             "the copies are not at one point while writes go on)";
      return true;
    }
    if (!state.usable() || state.refreshing) {
      *err = "the DuckDB copy of " + t.db + "." + t.tbl +
             " is not usable now (stale, or being refreshed after a DDL)";
      return true;
    }
    t.history = scope == "FULL" && state.retain_history;
    t.file = file_part(t.db) + "." + file_part(t.tbl) + ext;
    tables.push_back(std::move(t));
  }
  bool any_history = false;
  for (const ExportTable &t : tables) any_history = any_history || t.history;
  if (any_history &&
      !thd->security_context()
           ->has_global_grant(STRING_WITH_LEN(kReaderPrivilege))
           .first) {
    *err = std::string("scope FULL reads archived rows: the ") +
           kReaderPrivilege + " privilege is required";
    return true;
  }

  std::unique_lock<std::mutex> one_at_a_time(g_export_mutex, std::try_to_lock);
  if (!one_at_a_time.owns_lock()) {
    *err = "another export is running";
    return true;
  }

  // Everything already in the binary log is in the copies first, as for an
  // offloaded query.
  if (opt_bin_log) {
    Log_info info;
    if (mysql_bin_log.get_current_log(&info) != 0) {
      *err = "cannot read the binary log position";
      return true;
    }
    const BinlogPos end{binlog_base_name(info.log_file_name),
                        static_cast<unsigned long long>(info.pos)};
    const WaitResult w =
        wait_for_applier(thd, end, offload_wait_timeout_ms(thd),
                         "an export waits for the binlog applier", nullptr,
                         nullptr, nullptr);
    if (w == WaitResult::KILLED) {
      *err = "interrupted while waiting for the binlog applier";
      return true;
    }
    if (w == WaitResult::TIMEOUT) {
      *err = "the binlog applier did not reach the binary log end within "
             "duckdb_offload_wait_timeout_ms: nothing exported, try again";
      return true;
    }
    if (w != WaitResult::APPLIED) {
      *err = "the binlog applier is not running: nothing exported";
      return true;
    }
  }

  std::error_code ec;
  if (!fs::create_directories(dir, ec) || ec) {
    *err = "cannot create " + dir_arg + ": " + ec.message();
    return true;
  }
  bool keep_dir = false;
  struct DirGuard {
    const fs::path &d;
    bool &keep;
    ~DirGuard() {
      if (!keep) {
        std::error_code ignored;
        fs::remove_all(d, ignored);  // the directory we created, and only it
      }
    }
  } dir_guard{dir, keep_dir};

  // MTR: a transaction can commit after the wait above and before the
  // snapshot; the export is then at a position before the binary log end.
  DEBUG_SYNC(thd, "duckdb_export_before_snapshot");
  std::string applied_file, applied_gtid;
  unsigned long long applied_pos = 0;
  bool began = false;
  const bool failed = con->execute(
      [&](duckdb_connection c, std::string *e) {
        {
          // One DuckDB transaction for every table, begun while no batch
          // commits: all files hold the copies at the same applied
          // position, the one recorded. Its first read fixes the snapshot.
          std::lock_guard<std::mutex> apply(lake.apply_mutex());
          if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
          began = true;
          std::vector<std::string> row;
          bool found = false;
          if (query_row(c,
                        "SELECT binlog_file, binlog_pos, coalesce(gtid, '') "
                        "FROM lake.__mysql.applied_position LIMIT 1",
                        &row, &found, e))
            return true;
          if (found) {
            applied_file = row[0];
            applied_pos = std::strtoull(row[1].c_str(), nullptr, 10);
            applied_gtid = row[2];
          }
          for (ExportTable &t : tables) {
            TableState state;
            if (!Registry::instance().snapshot(t.db, t.tbl, &state) ||
                !state.usable()) {
              *e = "the DuckDB copy of " + t.db + "." + t.tbl +
                   " changed meanwhile (unloaded or stale): nothing exported";
              return true;
            }
            if (query_row(c,
                          "SELECT coalesce(column_defs, '') FROM "
                          "lake.__mysql.tables WHERE db = " +
                              quote_literal(t.db) +
                              " AND tbl = " + quote_literal(t.tbl),
                          &row, &found, e))
              return true;
            if (!found || row[0].empty()) {
              *e = "the structure of " + t.db + "." + t.tbl +
                   " is not recorded (a copy loaded before 2026-12-13 and "
                   "not changed since): reload it to export it";
              return true;
            }
            if (split_defs(row[0], &t.columns)) {
              *e = "cannot read the recorded columns of " + t.db + "." + t.tbl;
              return true;
            }
            std::vector<std::string> cols;
            if (query_list(c,
                           "SELECT column_name FROM duckdb_columns() WHERE "
                           "database_name = 'lake' AND schema_name = " +
                               quote_literal(t.db) + " AND table_name = " +
                               quote_literal(t.tbl),
                           &cols, e))
              return true;
            const std::set<std::string> have(cols.begin(), cols.end());
            std::string select;
            for (const ColumnDef &d : t.columns) {
              const std::string q = quote_ident(d.name);
              std::string v = q;
              if (starts_with(d.mysql_type, "timestamp"))
                v = utc_value(q, fsp_of(d.mysql_type), format) + " AS " + q;
              else if (starts_with(d.mysql_type, "time"))
                v = time_text(q, fsp_of(d.mysql_type)) + " AS " + q;
              select += (select.empty() ? "" : ", ") + v;
            }
            const bool has_archive = have.count("__archived_at") > 0;
            if (t.history)
              select += ", " + utc_value("\"__archived_at\"", 6, format) +
                        " AS \"__archived_at\"";
            std::string where;
            if (has_archive && !t.history)
              where = "\"__archived_at\" IS NULL";
            if (have.count("__deleted_by") > 0)
              where += std::string(where.empty() ? "" : " AND ") +
                       "\"__deleted_by\" IS NULL";
            t.select = "SELECT " + select + " FROM lake." + quote_ident(t.db) +
                       "." + quote_ident(t.tbl) +
                       (where.empty() ? "" : " WHERE " + where);
          }
        }
        // The apply lock is released: the snapshot stays, batches go on.
        for (ExportTable &t : tables) {
          const std::string path = (dir / t.file).string();
          const std::string opts = format == "parquet"
                                       ? "(FORMAT parquet)"
                                   : format == "csv" ? "(FORMAT csv, HEADER)"
                                                     : "(FORMAT json)";
          if (query_changed(c,
                            "COPY (" + t.select + ") TO " +
                                quote_literal(path) + " " + opts,
                            &t.rows, e))
            return true;
        }
        if (run_sql(c, "COMMIT", e)) return true;
        began = false;
        // Each file read back: the rows it holds are the rows written.
        for (ExportTable &t : tables) {
          const std::string path = quote_literal((dir / t.file).string());
          const std::string reader =
              format == "parquet" ? "read_parquet(" + path + ")"
              : format == "csv"
                  ? "read_csv(" + path +
                        ", header = true, all_varchar = true, "
                        "allow_quoted_nulls = false)"
                  : "read_json(" + path + ", format = 'newline_delimited')";
          unsigned long long back = 0;
          std::vector<std::string> row;
          bool found = false;
          if (query_row(c, "SELECT count(*) FROM " + reader, &row, &found, e))
            return true;
          back = found ? std::strtoull(row[0].c_str(), nullptr, 10) : 0;
          if (back != t.rows) {
            *e = t.file + ": " + std::to_string(t.rows) + " rows written, " +
                 std::to_string(back) + " read back";
            return true;
          }
        }
        return false;
      },
      &lake_err);
  if (began) {
    std::string ignored;
    con->execute_cleanup(
        [](duckdb_connection c, std::string *e) {
          return run_sql(c, "ROLLBACK", e);
        },
        &ignored);
  }
  if (failed) {
    *err = lake_err;
    return true;
  }
  for (ExportTable &t : tables)
    if (file_sha256((dir / t.file).string(), &t.sha256, err)) return true;

  // The GTIDs in the files: a server provisioned from them sets gtid_purged
  // to this set and replicates from this server with SOURCE_AUTO_POSITION.
  std::string gtid_set;
  if (gtids_at_position(BinlogPos{applied_file, applied_pos}, applied_gtid,
                        &gtid_set, err)) {
    *err = "cannot compute the GTID set of the applied position: " + *err;
    return true;
  }

  // The manifest: what the directory holds, for an import or another tool.
  char when[32];
  const std::time_t now = std::time(nullptr);
  std::tm tm_utc;
  gmtime_r(&now, &tm_utc);
  std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
  unsigned long long total = 0;
  std::string m = "{\n  \"duckdb_se_export\": 1,\n  \"created\": " +
                  json_string(when) +
                  ",\n  \"server_uuid\": " + json_string(server_uuid) +
                  ",\n  \"applied_position\": {\"file\": " +
                  json_string(applied_file) +
                  ", \"pos\": " + std::to_string(applied_pos) +
                  ", \"gtid\": " + json_string(applied_gtid) +
                  ",\n                       \"gtid_set\": " +
                  json_string(gtid_set) +
                  "},\n  \"format\": " + json_string(format) +
                  ",\n  \"scope\": " + json_string(scope) + ",\n";
  if (format == "csv")
    m += "  \"csv\": {\"header\": true, \"delimiter\": \",\", \"quote\": "
         "\"\\\"\", \"null\": \"an unquoted empty field\", "
         "\"empty_string\": \"\\\"\\\"\"},\n";
  m += "  \"timestamps\": \"TIMESTAMP and __archived_at in UTC\",\n";
  m += "  \"tables\": [";
  for (size_t i = 0; i < tables.size(); i++) {
    const ExportTable &t = tables[i];
    total += t.rows;
    m += std::string(i == 0 ? "\n" : ",\n") +
         "    {\"table\": " + json_string(t.db + "." + t.tbl) +
         ", \"file\": " + json_string(t.file) + ", \"scope\": " +
         json_string(t.history ? "FULL" : "LIVE") +
         ", \"rows\": " + std::to_string(t.rows) +
         ", \"sha256\": " + json_string(t.sha256) + ",\n     \"columns\": [";
    for (size_t k = 0; k < t.columns.size(); k++)
      m += std::string(k == 0 ? "" : ", ") + "{\"name\": " +
           json_string(t.columns[k].name) +
           ", \"mysql_type\": " + json_string(t.columns[k].mysql_type) + "}";
    if (t.history)
      m += ", {\"name\": \"__archived_at\", \"mysql_type\": \"timestamp(6)\"}";
    m += "]}";
  }
  m += "\n  ]\n}\n";
  {
    std::ofstream out(dir / kManifestFile, std::ios::binary | std::ios::trunc);
    out << m;
    out.close();
    if (!out) {
      *err = "cannot write " + (dir / kManifestFile).string();
      return true;
    }
  }
  keep_dir = true;
  DUCKDB_LOG_INFO("export by %s: %zu table(s), %llu rows, %s, scope %s, to %s "
                  "(applied position %s:%llu)",
                  (std::string(thd->security_context()->priv_user().str) +
                   "@" + thd->security_context()->priv_host().str)
                      .c_str(),
                  tables.size(), total, format.c_str(), scope.c_str(),
                  dir.c_str(), applied_file.c_str(), applied_pos);
  *text = "exported " + std::to_string(tables.size()) + " table(s), " +
          std::to_string(total) + " rows (" + format + ", scope " + scope +
          ") to " + dir_arg + ": " + kManifestFile;
  return false;
}

// ------------------------------------------------------ loadable function

bool export_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  udf_result_text(initid);
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('{\"dir\": ..., \"tables\": [...]}'): one constant argument",
             kExport);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  initid->max_length = 512;
  try {
    initid->ptr = reinterpret_cast<char *>(new UdfState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", kExport);
    return true;
  }
  return false;
}

void export_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<UdfState *>(initid->ptr);
  initid->ptr = nullptr;
}

char *export_main(UDF_INIT *initid, UDF_ARGS *args, char *,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed = run_export(
          thd, std::string(args->args[0], args->lengths[0]), &st->text, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), kExport, udf_error_text(err).c_str());
  }
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  *is_null = 0;
  *length = st->text.size();
  return const_cast<char *>(st->text.data());
}

// duckdb_import('{"dir": ...}') (DWL#14 14g-3): live rows into InnoDB.
bool import_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  udf_result_text(initid);
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('{\"dir\": ...}'): one constant argument", kImport);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;
  initid->max_length = 65535;
  try {
    initid->ptr = reinterpret_cast<char *>(new UdfState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", kImport);
    return true;
  }
  return false;
}

char *import_main(UDF_INIT *initid, UDF_ARGS *args, char *,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    std::vector<std::string> warnings, notes;
    try {
      st->failed =
          run_live_import(thd, std::string(args->args[0], args->lengths[0]),
                          &st->text, &warnings, &notes, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    for (const std::string &w : warnings)
      push_warning_printf(thd, Sql_condition::SL_WARNING,
                          ER_SECONDARY_ENGINE_PLUGIN,
                          ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN), w.c_str());
    for (const std::string &n : notes)
      push_warning_printf(thd, Sql_condition::SL_NOTE,
                          ER_SECONDARY_ENGINE_PLUGIN,
                          ER_THD(thd, ER_SECONDARY_ENGINE_PLUGIN), n.c_str());
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), kImport, udf_error_text(err).c_str());
  }
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  *is_null = 0;
  *length = st->text.size();
  return const_cast<char *>(st->text.data());
}

bool registered_export = false;
bool registered_import = false;

}  // namespace

// SHA-256 of a file, in hex.
bool file_sha256(const std::string &path, std::string *hex, std::string *err) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    *err = "cannot read " + path;
    return true;
  }
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                             EVP_MD_CTX_free);
  if (ctx == nullptr || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
    *err = "cannot start SHA-256";
    return true;
  }
  std::vector<char> buf(1 << 20);
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize got = in.gcount();
    if (got > 0 &&
        EVP_DigestUpdate(ctx.get(), buf.data(), static_cast<size_t>(got)) != 1) {
      *err = "SHA-256 failed";
      return true;
    }
  }
  if (in.bad()) {
    *err = "cannot read " + path;
    return true;
  }
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), md, &len) != 1) {
    *err = "SHA-256 failed";
    return true;
  }
  static const char digits[] = "0123456789abcdef";
  hex->clear();
  for (unsigned int i = 0; i < len; i++) {
    *hex += digits[md[i] >> 4];
    *hex += digits[md[i] & 15];
  }
  return false;
}

bool register_files_functions(SERVICE_TYPE(registry) * reg) {
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kExport, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(export_main),
                        export_init, export_deinit))
    return true;
  registered_export = true;
  // export_deinit frees the state of either function.
  if (udf->udf_register(kImport, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(import_main),
                        import_init, export_deinit))
    return true;
  registered_import = true;
  return false;
}

void unregister_files_functions(SERVICE_TYPE(registry) * reg) {
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  int was_present = 0;
  if (registered_export && udf.is_valid())
    udf->udf_unregister(kExport, &was_present);
  registered_export = false;
  if (registered_import && udf.is_valid())
    udf->udf_unregister(kImport, &was_present);
  registered_import = false;
}

}  // namespace duckdb_se
