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

#include "storage/duckdb/duckdb_history_import.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "m_string.h"
#include "mysql/strings/m_ctype.h"
#include "scope_guard.h"
#include "sql/auth/auth_acls.h"    // INSERT_ACL, UPDATE_ACL, SELECT_ACL
#include "sql/auth/auth_common.h"  // check_table_access
#include "sql/field.h"
#include "sql/mdl.h"
#include "sql/sql_base.h"  // get_table_share, LOCK_open
#include "sql/sql_class.h"
#include "sql/table.h"
#include "storage/duckdb/duckdb_collation.h"  // kWeightPrefix
#include "storage/duckdb/duckdb_files.h"      // file_sha256
#include "storage/duckdb/duckdb_json.h"       // json_text_to_mysql_text
#include "storage/duckdb/duckdb_lake.h"       // run_sql
#include "storage/duckdb/duckdb_load.h"       // copy_column_signature
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_types.h"

namespace duckdb_se {

namespace {

namespace fs = std::filesystem;

constexpr const char *kManifestFile = "manifest.json";
constexpr size_t kManifestMax = 16 * 1024 * 1024;
constexpr size_t kProblemsShown = 10;

// ------------------------------------------------------------- helpers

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

// Every row, every column as text (NULL as "").
bool query_rows(duckdb_connection c, const std::string &sql,
                std::vector<std::vector<std::string>> *rows,
                std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  rows->clear();
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    std::vector<std::string> row;
    for (idx_t col = 0; col < duckdb_column_count(&res); col++) {
      char *v = duckdb_value_varchar(&res, col, r);
      row.emplace_back(v != nullptr ? v : "");
      duckdb_free(v);
    }
    rows->push_back(std::move(row));
  }
  duckdb_destroy_result(&res);
  return false;
}

unsigned long long to_count(const std::string &s) {
  return std::strtoull(s.c_str(), nullptr, 10);
}

// Registry lists are \x1f separated.
std::vector<std::string> split_names(const std::string &list) {
  std::vector<std::string> out;
  std::string cur;
  for (char ch : list) {
    if (ch == '\x1f') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += ch;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// column_defs: name \x1f signature, entries joined by \x1e.
bool split_defs(const std::string &joined,
                std::vector<std::pair<std::string, std::string>> *out) {
  size_t start = 0;
  while (start < joined.size()) {
    size_t end = joined.find('\x1e', start);
    if (end == std::string::npos) end = joined.size();
    const std::string entry = joined.substr(start, end - start);
    const size_t sep = entry.find('\x1f');
    if (sep == std::string::npos) return true;
    out->emplace_back(entry.substr(0, sep), entry.substr(sep + 1));
    start = end + 1;
  }
  return false;
}

std::string mysql_type_text(const Field &f) {
  char buf[MAX_FIELD_WIDTH];
  String sql(buf, sizeof(buf), system_charset_info);
  f.sql_type(sql);
  return std::string(sql.ptr(), sql.length());
}

bool same_name(const std::string &a, const std::string &b) {
  return my_strcasecmp(system_charset_info, a.c_str(), b.c_str()) == 0;
}

// "db.table" (a manifest), or "table" in the session's database (options).
bool parse_table(THD *thd, const std::string &spec, bool qualified,
                 std::string *db, std::string *table) {
  std::string clean;
  for (char ch : spec)
    if (ch != '`') clean += ch;
  const size_t dot = clean.find('.');
  if (dot == std::string::npos) {
    if (qualified || thd->db().str == nullptr) return true;
    *db = std::string(thd->db().str, thd->db().length);
    *table = clean;
  } else {
    *db = clean.substr(0, dot);
    *table = clean.substr(dot + 1);
  }
  return db->empty() || table->empty() ||
         table->find('.') != std::string::npos;
}

bool safe_relative(const std::string &p) {
  return !p.empty() && p[0] != '/' && p.find("..") == std::string::npos &&
         p.find('\'') == std::string::npos;
}

// The table's definition from its share, under a short metadata lock (the
// dictionary needs one); fn sees the fields.
bool with_share(THD *thd, const std::string &db, const std::string &tbl,
                const std::function<void(const TABLE_SHARE &)> &fn,
                std::string *refusal) {
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::TABLE, db.c_str(), tbl.c_str(),
                   MDL_SHARED_READ, MDL_EXPLICIT);
  if (thd->mdl_context.acquire_lock(&request,
                                    thd->variables.lock_wait_timeout)) {
    thd->clear_error();
    *refusal = "cannot lock " + db + "." + tbl + " to read its definition";
    return true;
  }
  auto release = create_scope_guard(
      [&] { thd->mdl_context.release_lock(request.ticket); });
  char key[MAX_DBKEY_LENGTH];
  const size_t key_length = create_table_def_key(db.c_str(), tbl.c_str(), key);
  mysql_mutex_lock(&LOCK_open);
  TABLE_SHARE *share =
      get_table_share(thd, db.c_str(), tbl.c_str(), key, key_length, false);
  mysql_mutex_unlock(&LOCK_open);
  if (share == nullptr) {
    thd->clear_error();
    *refusal = db + "." + tbl + ": the table cannot be opened";
    return true;
  }
  fn(*share);
  mysql_mutex_lock(&LOCK_open);
  release_table_share(share);
  mysql_mutex_unlock(&LOCK_open);
  return false;
}

// --------------------------------------------- value conversion as SQL

// The value of a TIME text ('-838:59:59.000000', MySQL's form; also what
// DuckDB prints for its TIME) as signed microseconds; NULL when it is not
// a valid MySQL TIME (minutes or seconds above 59, hours above 838, more
// than six fractional digits).
const char *kTimeMacro =
    "CREATE OR REPLACE TEMP MACRO __duckdb_time_us(t) AS (CASE WHEN "
    "regexp_full_match(t, '(-)?([0-9]{1,3}):([0-5][0-9]):([0-5][0-9])"
    "(\\.([0-9]{1,6}))?') THEN (CASE WHEN regexp_extract(t, '^(-)', 1) = '-' "
    "THEN -1 ELSE 1 END) * ((CAST(regexp_extract(t, '([0-9]+):', 1) AS "
    "BIGINT) * 3600 + CAST(regexp_extract(t, ':([0-9]+):', 1) AS BIGINT) * "
    "60 + CAST(regexp_extract(t, ':([0-9]+)(\\.|$)', 1) AS BIGINT)) * "
    "1000000 + CAST(rpad(regexp_extract(t, '\\.([0-9]+)$', 1), 6, '0') AS "
    "BIGINT) * (CASE WHEN regexp_extract(t, '\\.([0-9]+)$', 1) = '' THEN 0 "
    "ELSE 1 END)) END)";

// rpad('', 6, '0') is '000000', fine; the CASE keeps it explicit.

struct ColumnSql {
  std::string conv;  // the copy's value, from r (the file's value)
  std::string bad;   // true when the row cannot be imported exactly
  std::string why;   // the reason, for the warning
  std::string bad2, why2;  // a second check, after the first (optional)
};

// A number given as text is exact in DuckDB type `type`: the value read
// with a wide scale is the value converted.
std::string inexact(const std::string &text, const std::string &conv,
                    const std::string &wide) {
  return "TRY_CAST(" + text + " AS " + wide + ") IS DISTINCT FROM CAST(" +
         conv + " AS " + wide + ")";
}

std::string fraction_beyond(const std::string &micros, unsigned fsp) {
  if (fsp >= 6) return "false";
  unsigned long long m = 1;
  for (unsigned i = fsp; i < 6; i++) m *= 10;
  return "(" + micros + ") % " + std::to_string(m) + " <> 0";
}

// SQL for one column of the table. r: the file's column; ftype: its DuckDB
// type. Returns a refusal text for a column we cannot import.
std::string column_sql(const Field &f, const std::string &duck_type,
                       const std::string &r, const std::string &ftype,
                       ColumnSql *out) {
  const std::string text =
      ftype == "VARCHAR" ? r : "CAST(" + r + " AS VARCHAR)";
  const bool same = ftype == duck_type;
  switch (f.real_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG: {
      out->conv = same ? r : "TRY_CAST(" + text + " AS " + duck_type + ")";
      out->bad = out->conv + " IS NULL";
      if (!same)
        out->bad += " OR " + inexact(text, out->conv, "DECIMAL(38,10)");
      if (f.real_type() == MYSQL_TYPE_INT24)
        out->bad += f.is_unsigned()
                        ? " OR " + out->conv + " > 16777215"
                        : " OR " + out->conv + " NOT BETWEEN -8388608 AND "
                                               "8388607";
      out->why = "not an integer in the column's range";
      return "";
    }
    case MYSQL_TYPE_NEWDECIMAL: {
      const auto &d = down_cast<const Field_new_decimal &>(f);
      const unsigned int_digits = d.precision - f.decimals();
      const std::string wide =
          "DECIMAL(38," + std::to_string(38 - int_digits) + ")";
      out->conv = same ? r : "TRY_CAST(" + text + " AS " + duck_type + ")";
      out->bad = out->conv + " IS NULL";
      if (!same) out->bad += " OR " + inexact(text, out->conv, wide);
      if (f.is_unsigned()) out->bad += " OR " + out->conv + " < 0";
      out->why = "not exact in " + mysql_type_text(f) +
                 " (rounding or overflow)";
      return "";
    }
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE: {
      out->conv = same ? r : "TRY_CAST(" + text + " AS " + duck_type + ")";
      out->bad = out->conv + " IS NULL OR isnan(" + out->conv +
                 ") OR isinf(" + out->conv + ")";
      if (f.is_unsigned()) out->bad += " OR " + out->conv + " < 0";
      if (f.decimals() < DECIMAL_NOT_SPECIFIED) {
        // FLOAT(M,D): MySQL rounds to D decimals and bounds the value.
        const std::string d = std::to_string(f.decimals());
        out->bad += " OR CAST(round(CAST(" + out->conv + " AS DOUBLE), " + d +
                    ") AS " + duck_type + ") <> " + out->conv +
                    " OR abs(" + out->conv + ") >= pow(10, " +
                    std::to_string(f.field_length - f.decimals()) + ")";
      }
      out->why = "not a number the column can hold as it is";
      return "";
    }
    case MYSQL_TYPE_YEAR:
      out->conv = "TRY_CAST(" + text + " AS USMALLINT)";
      out->bad = out->conv + " IS NULL OR " +
                 inexact(text, out->conv, "DECIMAL(38,10)") + " OR NOT (" +
                 out->conv + " = 0 OR " + out->conv + " BETWEEN 1901 AND 2155)";
      out->why = "not a YEAR (0, or 1901 to 2155)";
      return "";
    case MYSQL_TYPE_BIT: {
      out->conv = "TRY_CAST(" + text + " AS UBIGINT)";
      out->bad = out->conv + " IS NULL OR " +
                 inexact(text, out->conv, "DECIMAL(38,10)");
      if (f.field_length < 64)
        out->bad += " OR " + out->conv + " >= " +
                    std::to_string(1ULL << f.field_length) + "::UBIGINT";
      out->why = "not a value of " + mysql_type_text(f);
      return "";
    }
    case MYSQL_TYPE_TIME2:
      out->conv = "__duckdb_time_us(" + text + ")";
      out->bad = out->conv + " IS NULL OR abs(" + out->conv +
                 ") > 3020399000000 OR " +
                 fraction_beyond(out->conv, f.decimals());
      out->why = "not a TIME of " + mysql_type_text(f) +
                 " (-838:59:59 to 838:59:59, its fractional digits)";
      return "";
    case MYSQL_TYPE_NEWDATE:
      out->conv = ftype == "DATE" ? r : "TRY_CAST(" + text + " AS DATE)";
      out->bad = out->conv + " IS NULL OR year(" + out->conv +
                 ") NOT BETWEEN 1 AND 9999";
      out->why = "not a DATE (zero dates are not kept in a copy)";
      return "";
    case MYSQL_TYPE_DATETIME2:
      out->conv =
          ftype == "TIMESTAMP" ? r : "TRY_CAST(" + text + " AS TIMESTAMP)";
      out->bad = out->conv + " IS NULL OR year(" + out->conv +
                 ") NOT BETWEEN 1 AND 9999 OR " +
                 fraction_beyond("epoch_us(" + out->conv + ")", f.decimals());
      out->why = "not a " + mysql_type_text(f) +
                 " (its fractional digits; zero dates are not kept)";
      return "";
    case MYSQL_TYPE_TIMESTAMP2: {
      // In UTC: a value with an offset is converted; one without is UTC.
      if (ftype == "TIMESTAMP WITH TIME ZONE")
        out->conv = "timezone('UTC', " + r + ")";
      else if (ftype == "TIMESTAMP")
        out->conv = r;
      else
        out->conv = "(CASE WHEN regexp_matches(" + text +
                    ", '(Z|[+-][0-9]{2}(:?[0-9]{2})?)$') THEN timezone('UTC', "
                    "TRY_CAST(" + text + " AS TIMESTAMPTZ)) ELSE TRY_CAST(" +
                    text + " AS TIMESTAMP) END)";
      out->bad = out->conv + " IS NULL OR " + out->conv +
                 " NOT BETWEEN TIMESTAMP '1970-01-01 00:00:01' AND TIMESTAMP "
                 "'2038-01-19 03:14:07.999999' OR " +
                 fraction_beyond("epoch_us(" + out->conv + ")", f.decimals());
      out->why = "not a " + mysql_type_text(f) +
                 " (1970-01-01 00:00:01 to 2038-01-19 03:14:07 UTC, its "
                 "fractional digits)";
      return "";
    }
    case MYSQL_TYPE_JSON:
      // Valid JSON here; MySQL's text after the staging (import_stage).
      out->conv = "(CASE WHEN json_valid(" + text + ") THEN CAST(" + text +
                  " AS JSON) END)";
      out->bad = out->conv + " IS NULL";
      out->why = "not valid JSON";
      return "";
    case MYSQL_TYPE_ENUM: {
      out->conv = text;
      std::string idx, e;
      if (index_from_value_sql(f, text, &idx, &e)) return e;
      out->bad = "(" + idx + ") = 0 AND " + text + " <> ''";
      out->why = "not a value of " + mysql_type_text(f);
      return "";
    }
    case MYSQL_TYPE_SET: {
      std::string v, e;
      if (set_value_from_value_sql(f, text, &v, &e)) return e;
      out->conv = v;
      out->bad = "len(list_distinct(list_filter(string_split(" + text +
                 ", ','), lambda x: x <> ''))) <> len(list_filter(string_split(" +
                 v + ", ','), lambda x: x <> ''))";
      out->why = "an element not in " + mysql_type_text(f);
      return "";
    }
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_BLOB: {
      const bool bin = f.charset() == &my_charset_bin;
      if (bin) {
        out->conv = ftype == "BLOB" ? r : "TRY_CAST(" + text + " AS BLOB)";
        const std::string n = std::to_string(f.field_length);
        out->bad = out->conv + " IS NULL OR octet_length(" + out->conv + ")" +
                   (f.real_type() == MYSQL_TYPE_STRING ? " <> " : " > ") + n;
        out->why = f.real_type() == MYSQL_TYPE_STRING
                       ? "not " + n + " bytes, as " + mysql_type_text(f) +
                             " holds"
                       : "longer than " + mysql_type_text(f) + " holds";
        return "";
      }
      // CHAR values are kept without trailing spaces, as MySQL returns them.
      out->conv = f.real_type() == MYSQL_TYPE_STRING
                      ? "rtrim(" + text + ", ' ')"
                      : text;
      const std::string cs = std::to_string(f.charset()->number);
      const std::string bytes =
          "mysql_charset_length(" + out->conv + ", " + cs + ")";
      out->bad = bytes + " IS NULL";
      out->why = std::string("a character with no conversion to ") +
                 f.charset()->csname;
      out->bad2 = f.real_type() == MYSQL_TYPE_BLOB
                      ? bytes + " > " + std::to_string(f.field_length)
                      : "length(" + out->conv + ") > " +
                            std::to_string(f.char_length());
      out->why2 = "longer than " + mysql_type_text(f) + " holds";
      return "";
    }
    case MYSQL_TYPE_GEOMETRY:
      return "geometry columns cannot be imported yet: we cannot check their "
             "values against MySQL's";
    default:
      return "its type cannot be imported";
  }
}

// The MySQL literal of a staged value v (a column of the stage, of the type
// column_sql converted it to), for the live import's INSERT: exact text for
// numbers and times (TIMESTAMP in UTC, the session runs with time_zone
// '+00:00'), the bytes of strings in hex with their character set (the
// conversion to the column's was checked), NULL as NULL.
std::string literal_sql(const Field &f, const std::string &v) {
  const std::string q = "''''";  // a quote, inside a DuckDB string
  std::string lit;
  switch (f.real_type()) {
    case MYSQL_TYPE_TIME2: {
      const std::string a = "abs(" + v + ")";
      lit = q + " || (CASE WHEN " + v + " < 0 THEN '-' ELSE '' END) || CAST(" +
            a + " // 3600000000 AS VARCHAR) || ':' || lpad(CAST((" + a +
            " // 60000000) % 60 AS VARCHAR), 2, '0') || ':' || lpad(CAST((" +
            a + " // 1000000) % 60 AS VARCHAR), 2, '0') || '.' || lpad(CAST(" +
            a + " % 1000000 AS VARCHAR), 6, '0') || " + q;
      break;
    }
    case MYSQL_TYPE_NEWDATE:
    case MYSQL_TYPE_DATETIME2:
    case MYSQL_TYPE_TIMESTAMP2:
      lit = q + " || CAST(" + v + " AS VARCHAR) || " + q;
      break;
    case MYSQL_TYPE_JSON:
      lit = "'_utf8mb4 X' || " + q + " || hex(encode(CAST(" + v +
            " AS VARCHAR))) || " + q;
      break;
    case MYSQL_TYPE_ENUM:
    case MYSQL_TYPE_SET:
      lit = "'_utf8mb4 X' || " + q + " || hex(encode(" + v + ")) || " + q;
      break;
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_BLOB:
      lit = f.charset() == &my_charset_bin
                ? "'X' || " + q + " || hex(" + v + ") || " + q
                : "'_utf8mb4 X' || " + q + " || hex(encode(" + v + ")) || " +
                      q;
      break;
    default:  // integers, DECIMAL, FLOAT, DOUBLE, YEAR, BIT (as a number)
      lit = "CAST(" + v + " AS VARCHAR)";
      break;
  }
  return "(CASE WHEN " + v + " IS NULL THEN 'NULL' ELSE " + lit + " END)";
}

// ------------------------------------------------------------ options

bool parse_options(const DuckRunner &run, const std::string &json,
                   ImportOptions *opt, std::string *refusal,
                   std::string *err) {
  return run(
      [&](duckdb_connection c, std::string *e) {
        const std::string j = "CAST(" + quote_literal(json) + " AS JSON)";
        std::vector<std::string> row;
        bool found = false;
        std::string q;
        if (query_row(c, "SELECT json_type(" + j + ")", &row, &found, &q) ||
            !found || row[0] != "OBJECT") {
          *refusal = "a JSON object is expected, for example "
                     "'{\"dir\": \"exp1\"}'";
          return false;
        }
        std::vector<std::vector<std::string>> keys;
        if (query_rows(c, "SELECT unnest(json_keys(" + j + "))", &keys, &q)) {
          *refusal = q;
          return false;
        }
        // The live import (duckdb_import) and the history import take
        // different keys.
        for (const auto &k : keys) {
          const bool known =
              k[0] == "dir" || k[0] == "tables" || k[0] == "mode" ||
              (opt->live ? (k[0] == "skip" || k[0] == "chunk_rows")
                         : (k[0] == "archived_from" ||
                            k[0] == "archived_to" || k[0] == "replicate"));
          if (!known) {
            *refusal = "unknown key \"" + k[0] + "\" (" +
                       (opt->live ? "dir, tables, mode, skip, chunk_rows"
                                  : "dir, tables, mode, archived_from, "
                                    "archived_to, replicate") +
                       ")";
            return false;
          }
        }
        if (query_row(c,
                      "SELECT coalesce(json_extract_string(" + j +
                          ", '$.dir'), ''), coalesce(json_extract_string(" + j +
                          ", '$.mode'), " +
                          (opt->live ? "'insert'" : "'missing'") +
                          "), coalesce("
                          "json_extract_string(" + j +
                          ", '$.archived_from'), ''), coalesce("
                          "json_extract_string(" + j +
                          ", '$.archived_to'), ''), coalesce(CAST("
                          "json_extract(" + j +
                          ", '$.replicate') AS VARCHAR), 'false'), coalesce("
                          "json_type(" + j + ", '$.tables'), '')",
                      &row, &found, e))
          return true;
        opt->dir = row[0];
        opt->mode = row[1];
        opt->from = row[2];
        opt->to = row[3];
        if (opt->dir.empty()) {
          *refusal = "\"dir\" is required: a directory under "
                     "duckdb_files_path holding a manifest.json";
          return false;
        }
        if (opt->live) {
          if (opt->mode != "insert" && opt->mode != "missing" &&
              opt->mode != "replace") {
            *refusal = "mode is \"insert\" (the default), \"missing\" or "
                       "\"replace\"";
            return false;
          }
        } else if (opt->mode != "missing" && opt->mode != "replace") {
          *refusal = "mode is \"missing\" (the default) or \"replace\"";
          return false;
        }
        if (opt->live) {
          // "chunk_rows": rows per InnoDB transaction; "skip": rows of a
          // table already imported (a resume), by table name.
          std::vector<std::vector<std::string>> kv;
          std::vector<std::string> lrow;  // row is read again below
          if (query_row(c,
                        "SELECT coalesce(json_type(" + j +
                            ", '$.chunk_rows'), ''), coalesce(json_extract_"
                            "string(" + j + ", '$.chunk_rows'), ''), "
                            "coalesce(json_type(" + j + ", '$.skip'), '')",
                        &lrow, &found, e))
            return true;
          if (!lrow[0].empty()) {
            if ((lrow[0] != "UBIGINT" && lrow[0] != "BIGINT") ||
                std::atoll(lrow[1].c_str()) < 1 ||
                std::atoll(lrow[1].c_str()) > kMaxChunkRows) {
              *refusal = "chunk_rows is a number of rows from 1 to " +
                         std::to_string(kMaxChunkRows);
              return false;
            }
            opt->chunk_rows = std::atoll(lrow[1].c_str());
          }
          if (!lrow[2].empty()) {
            if (lrow[2] != "OBJECT") {
              *refusal = "\"skip\" is an object: {\"db.table\": rows}";
              return false;
            }
            if (query_rows(c,
                           "SELECT k, json_type(" + j +
                               ", '$.skip.\"' || k || '\"'), json_extract_"
                               "string(" + j + ", '$.skip.\"' || k || '\"') "
                               "FROM (SELECT unnest(json_keys(" + j +
                               ", '$.skip')) AS k)",
                           &kv, &q)) {
              *refusal = q;
              return false;
            }
            for (const auto &r : kv) {
              if ((r[1] != "UBIGINT" && r[1] != "BIGINT") ||
                  std::atoll(r[2].c_str()) < 0) {
                *refusal = "\"skip\" gives each table a number of rows: '" +
                           r[0] + "'";
                return false;
              }
              opt->skip.emplace_back(r[0], std::atoll(r[2].c_str()));
            }
          }
        }
        if (row[4] != "true" && row[4] != "false") {
          *refusal = "replicate is true or false";
          return false;
        }
        opt->replicate = row[4] == "true";
        if (!row[5].empty()) {
          if (row[5] != "ARRAY") {
            *refusal = "\"tables\" is a list of table names";
            return false;
          }
          std::vector<std::vector<std::string>> names;
          if (query_rows(c,
                         "SELECT json_type(x), x ->> '$' FROM (SELECT "
                         "unnest(CAST(json_extract(" + j +
                             ", '$.tables') AS JSON[])) AS x)",
                         &names, &q)) {
            *refusal = q;
            return false;
          }
          for (const auto &n : names) {
            if (n[0] != "VARCHAR") {
              *refusal = "\"tables\" lists table names as strings";
              return false;
            }
            opt->tables.push_back(n[1]);
          }
        }
        for (const std::string *t : {&opt->from, &opt->to})
          if (!t->empty() &&
              query_row(c,
                        "SELECT CAST(" + quote_literal(*t) + " AS TIMESTAMP)",
                        &row, &found, &q)) {
            *refusal = "\"" + *t +
                       "\" is not a time (YYYY-MM-DD hh:mm:ss, UTC, as the "
                       "archive times are kept)";
            return false;
          }
        return false;
      },
      err);
}

// ----------------------------------------------------------- manifest

struct ManifestTable {
  std::string name, file, rows, sha256, archived_at, format, columns;
};

struct Manifest {
  std::string format, delimiter{","}, quote{"\""};
  std::vector<ManifestTable> tables;
};

// shown: the manifest's name relative to duckdb_files_path, for messages.
bool read_manifest(const DuckRunner &run, const fs::path &path,
                   const std::string &shown, Manifest *m,
                   std::string *refusal, std::string *err) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    *refusal = shown + " is not a file: a batch directory holds a "
                               "manifest.json (duckdb_export writes one)";
    return false;
  }
  const auto size = fs::file_size(path, ec);
  if (ec || size > kManifestMax) {
    *refusal = shown + " is too large for a manifest (16 MiB)";
    return false;
  }
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  if (!in && !in.eof()) {
    *refusal = "cannot read " + shown;
    return false;
  }
  const std::string text = ss.str();
  return run(
      [&](duckdb_connection c, std::string *e) {
        const std::string j = "CAST(" + quote_literal(text) + " AS JSON)";
        std::vector<std::string> row;
        bool found = false;
        std::string q;
        if (query_row(c,
                      "SELECT json_type(" + j + "), coalesce(json_type(" + j +
                          ", '$.tables'), ''), coalesce(lower("
                          "json_extract_string(" + j +
                          ", '$.format')), ''), coalesce(json_extract_string(" +
                          j + ", '$.csv.delimiter'), ','), coalesce("
                              "json_extract_string(" + j +
                          ", '$.csv.quote'), '\"')",
                      &row, &found, &q) ||
            !found || row[0] != "OBJECT" || row[1] != "ARRAY") {
          *refusal = shown +
                     " is not a manifest: a JSON object with a \"tables\" "
                     "list is expected" +
                     (q.empty() ? "" : " (" + q + ")");
          return false;
        }
        m->format = row[2];
        m->delimiter = row[3];
        m->quote = row[4];
        std::vector<std::vector<std::string>> rows;
        if (query_rows(c,
                       "SELECT coalesce(x ->> 'table', ''), coalesce(x ->> "
                       "'file', ''), coalesce(x ->> 'rows', ''), coalesce(x "
                       "->> 'sha256', ''), coalesce(x ->> 'archived_at', ''), "
                       "coalesce(lower(x ->> 'format'), ''), coalesce(CAST(x "
                       "-> 'columns' AS VARCHAR), '') FROM (SELECT "
                       "unnest(CAST(json_extract(" + j +
                           ", '$.tables') AS JSON[])) AS x)",
                       &rows, e))
          return true;
        for (const auto &r : rows) {
          ManifestTable t{r[0], r[1], r[2], r[3], r[4], r[5], r[6]};
          if (t.name.empty() || t.file.empty()) {
            *refusal = "every table of the manifest needs \"table\" and "
                       "\"file\"";
            return false;
          }
          m->tables.push_back(std::move(t));
        }
        return false;
      },
      err);
}

std::string format_of(const Manifest &m, const ManifestTable &t) {
  if (!t.format.empty()) return t.format;
  if (!m.format.empty()) return m.format;
  const std::string ext = fs::path(t.file).extension().string();
  if (ext == ".parquet") return "parquet";
  if (ext == ".csv") return "csv";
  if (ext == ".json" || ext == ".ndjson" || ext == ".jsonl") return "json";
  return "";
}

// The DuckDB reader of a file. JSON: explicit column types (inference
// would turn objects into structs and DECIMAL into DOUBLE).
std::string reader_sql(const std::string &format, const std::string &path,
                       const Manifest &m,
                       const std::vector<std::pair<std::string, std::string>>
                           *json_columns) {
  const std::string p = quote_literal(path);
  if (format == "parquet") return "read_parquet(" + p + ")";
  if (format == "csv")
    return "read_csv(" + p + ", header = true, all_varchar = true, "
           "allow_quoted_nulls = false, delim = " +
           quote_literal(m.delimiter) + ", quote = " + quote_literal(m.quote) +
           ")";
  std::string s = "read_json(" + p + ", format = 'auto'";
  if (json_columns != nullptr) {
    std::string cols;
    for (const auto &[name, type] : *json_columns)
      cols += (cols.empty() ? "" : ", ") + quote_literal(name) + ": " +
              quote_literal(type);
    s += ", columns = {" + cols + "}";
  }
  return s + ")";
}

struct Resolved {
  std::string db, tbl;
  const ManifestTable *mt{nullptr};
};

}  // namespace

// --------------------------------------------------------------- API

bool import_prepare(THD *thd, const DuckRunner &run, const std::string &json,
                    bool check_only, ImportOptions *opt,
                    std::vector<ImportTable> *tables,
                    std::vector<std::string> *warnings, std::string *refusal,
                    std::string *err) {
  if (parse_options(run, json, opt, refusal, err) || !refusal->empty())
    return !refusal->empty() ? false : true;
  if (!safe_relative(opt->dir)) {
    *refusal = "\"dir\" must be a path relative to duckdb_files_path, "
               "without '..' or quotes: '" + opt->dir + "'";
    return false;
  }
  const std::string &files_path = Lake::instance().files_path();
  const fs::path dir = fs::path(files_path) / opt->dir;
  Manifest m;
  if (read_manifest(run, dir / kManifestFile,
                    (fs::path(opt->dir) / kManifestFile).string(), &m,
                    refusal, err) ||
      !refusal->empty())
    return !refusal->empty() ? false : true;

  // The tables of the batch: the manifest's, or the subset named.
  std::vector<Resolved> chosen;
  std::set<std::pair<std::string, std::string>> seen;
  for (const ManifestTable &mt : m.tables) {
    Resolved r;
    if (parse_table(thd, mt.name, true, &r.db, &r.tbl)) {
      *refusal = "the manifest names a table as db.table: '" + mt.name + "'";
      return false;
    }
    if (!seen.insert({r.db, r.tbl}).second) {
      *refusal = "the manifest lists " + r.db + "." + r.tbl + " twice";
      return false;
    }
    r.mt = &mt;
    chosen.push_back(r);
  }
  if (!opt->tables.empty()) {
    std::vector<Resolved> subset;
    std::set<std::pair<std::string, std::string>> asked;
    for (const std::string &n : opt->tables) {
      std::string db, tbl;
      if (parse_table(thd, n, false, &db, &tbl)) {
        *refusal = "a table must be given as db.table (or table, with a "
                   "default database): '" + n + "'";
        return false;
      }
      if (!asked.insert({db, tbl}).second) {
        *refusal = db + "." + tbl + " is listed twice";
        return false;
      }
      bool in_manifest = false;
      for (const Resolved &r : chosen)
        if (r.db == db && r.tbl == tbl) {
          subset.push_back(r);
          in_manifest = true;
        }
      if (!in_manifest) {
        *refusal = db + "." + tbl + " is not in the batch's manifest";
        return false;
      }
    }
    chosen = std::move(subset);
  }
  if (chosen.empty()) {
    *refusal = "the manifest lists no table";
    return false;
  }
  // "skip" (live import): each name must be a table of the batch.
  std::map<std::pair<std::string, std::string>, long long> skip_of;
  for (const auto &[n, rows] : opt->skip) {
    std::string db, tbl;
    if (parse_table(thd, n, false, &db, &tbl)) {
      *refusal = "\"skip\" names a table as db.table (or table, with a "
                 "default database): '" + n + "'";
      return false;
    }
    bool in_batch = false;
    for (const Resolved &r : chosen)
      if (r.db == db && r.tbl == tbl) in_batch = true;
    if (!in_batch) {
      *refusal = "\"skip\" names " + db + "." + tbl +
                 ", which is not a table of this import";
      return false;
    }
    skip_of[{db, tbl}] = rows;
  }

  for (const Resolved &r : chosen) {
    const std::string name = r.db + "." + r.tbl;
    // The privileges the change needs (as for a restore).
    Table_ref tl(r.db.c_str(), r.db.size(), r.tbl.c_str(), r.tbl.size(),
                 r.tbl.c_str(), TL_READ);
    // The live import's modes missing and replace run INSERT ... ON
    // DUPLICATE KEY UPDATE, which MySQL allows only with UPDATE.
    const bool with_update =
        opt->mode == "replace" || (opt->live && opt->mode == "missing");
    const Access_bitmask need =
        check_only ? SELECT_ACL
                   : (with_update ? INSERT_ACL | UPDATE_ACL : INSERT_ACL);
    if (check_table_access(thd, need, &tl, false, 1, true)) {
      *refusal = std::string(check_only    ? "SELECT"
                             : with_update ? "INSERT and UPDATE"
                                           : "INSERT") +
                 " privilege on " + name + " is required";
      return false;
    }
    TableState state;
    if (opt->live) {
      // Rows go to InnoDB: a copy is not needed.
    } else if (!Registry::instance().snapshot(r.db, r.tbl, &state) ||
        !state.usable()) {
      *refusal = name + " has no loaded DuckDB copy";
      return false;
    }
    if (!opt->live && !state.retain_history) {
      *refusal = name + " does not keep history: archived rows go only into "
                        "a history copy";
      return false;
    }
    if (!opt->live && state.refreshing) {
      *refusal = "the DuckDB copy of " + name +
                 " is being refreshed after a DDL: try again";
      return false;
    }
    const ManifestTable &mt = *r.mt;
    if (!safe_relative(mt.file) || mt.file.find('/') != std::string::npos) {
      *refusal = name + ": the file must be a name in the batch directory, "
                        "without '/', '..' or quotes: '" + mt.file + "'";
      return false;
    }
    const std::string format = format_of(m, mt);
    if (format != "parquet" && format != "csv" && format != "json") {
      *refusal = name + ": the format is \"parquet\", \"csv\" or \"json\" "
                        "(the manifest's \"format\", or the file's "
                        "extension)";
      return false;
    }
    const fs::path file = dir / mt.file;
    // Messages name the file relative to duckdb_files_path.
    const std::string shown = (fs::path(opt->dir) / mt.file).string();
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
      *refusal = shown + " is not a file";
      return false;
    }

    ImportTable t;
    t.db = r.db;
    t.tbl = r.tbl;
    t.file = shown;
    t.sha256 = mt.sha256;
    t.pk_columns = state.pk_columns;
    t.live = opt->live;
    if (auto it = skip_of.find({r.db, r.tbl}); it != skip_of.end())
      t.skip = it->second;
    if (!mt.rows.empty()) t.manifest_rows = std::atoll(mt.rows.c_str());

    // The copy: its recorded structure and its columns.
    std::vector<std::vector<std::string>> lcols, fcols, mcols;
    std::string defs_text;
    const std::string probe = reader_sql(format, file.string(), m, nullptr);
    std::string read_err;
    if (run(
            [&](duckdb_connection c, std::string *e) {
              std::vector<std::string> row;
              bool found = false;
              if (!opt->live && query_row(c,
                            "SELECT coalesce(column_defs, '') FROM "
                            "lake.__mysql.tables WHERE db = " +
                                quote_literal(t.db) +
                                " AND tbl = " + quote_literal(t.tbl),
                            &row, &found, e))
                return true;
              defs_text = found ? row[0] : "";
              if (!opt->live && query_rows(c,
                             "SELECT column_name FROM duckdb_columns() WHERE "
                             "database_name = 'lake' AND schema_name = " +
                                 quote_literal(t.db) + " AND table_name = " +
                                 quote_literal(t.tbl) +
                                 " ORDER BY column_index",
                             &lcols, e))
                return true;
              // The file's columns: a file DuckDB cannot read is refused.
              if (query_rows(c,
                             "SELECT column_name, column_type FROM (DESCRIBE "
                             "SELECT * FROM " + probe + ")",
                             &fcols, &read_err))
                return false;
              if (!mt.columns.empty() &&
                  query_rows(c,
                             "SELECT coalesce(x ->> 'name', ''), coalesce(x "
                             "->> 'mysql_type', '') FROM (SELECT unnest(CAST(" +
                                 quote_literal(mt.columns) +
                                 " AS JSON[])) AS x)",
                             &mcols, &read_err))
                return false;
              return false;
            },
            err))
      return true;
    if (!read_err.empty()) {
      *refusal = shown + " cannot be read as " + format + ": " +
                 read_err;
      return false;
    }
    // The columns to stage, with a signature ("|not null" is what the
    // checks read): the copy's recorded ones (history), or the table's
    // stored columns with the primary key (live; generated columns are
    // computed by InnoDB, their values in the file ignored).
    std::vector<std::pair<std::string, std::string>> defs;
    std::set<std::string> generated;
    if (opt->live) {
      if (with_share(
              thd, t.db, t.tbl,
              [&](const TABLE_SHARE &share) {
                for (Field **p = share.field; *p != nullptr; ++p) {
                  if ((*p)->is_gcol()) {
                    generated.insert((*p)->field_name);
                    continue;
                  }
                  defs.emplace_back((*p)->field_name,
                                    (*p)->is_nullable() ? "" : "|not null");
                  t.columns.push_back((*p)->field_name);
                }
                if (share.primary_key < MAX_KEY) {
                  const KEY &k = share.key_info[share.primary_key];
                  std::string pk;
                  for (uint i = 0; i < k.user_defined_key_parts; i++)
                    pk += (pk.empty() ? "" : "\x1f") +
                          std::string(k.key_part[i].field->field_name);
                  t.pk_columns = pk;
                }
              },
              refusal))
        return false;
    } else {
      if (defs_text.empty()) {
        *refusal = "the structure of " + name +
                   " is not recorded (a copy loaded before 2026-12-13 and "
                   "not changed since): reload it to import into it";
        return false;
      }
      if (split_defs(defs_text, &defs)) {
        *err = "cannot read the recorded columns of " + name;
        return true;
      }
      t.column_defs = defs_text;
    }
    const char *holder = opt->live ? "table" : "copy";

    // The table's fields, by the copy's column names; checks that the copy
    // and the table agree (no DDL in between) and that we can import them.
    std::map<std::string, ColumnSql> sql_of;  // copy column -> its SQL
    std::map<std::string, std::string> file_col, file_type;  // by copy column
    std::map<std::string, std::string> weight_sql, index_sql;
    bool archive_in_file = false;
    std::string archive_type;
    for (const auto &fc : fcols) {
      if (fc[0] == "__archived_at") {
        archive_in_file = true;
        archive_type = fc[1];
        continue;
      }
      bool known = false;
      for (const auto &[n, sig] : defs)
        if (same_name(n, fc[0])) {
          file_col[n] = fc[0];
          file_type[n] = fc[1];
          known = true;
        }
      for (const std::string &g : generated)
        if (!known && same_name(g, fc[0])) {
          t.notes.push_back(name + ": column " + g +
                            " is generated: InnoDB computes it, the file's "
                            "values are not used");
          known = true;
        }
      if (!known)
        warnings->push_back(name + ": column " + fc[0] +
                            " is in the file, not in the " + holder);
    }
    for (const auto &[n, sig] : defs)
      if (file_col.count(n) == 0)
        warnings->push_back(name + ": column " + n + " is in the " + holder +
                            ", not in the file");
    if (!warnings->empty()) {
      *refusal = "the columns of " + shown + " are not the columns of " +
                 name + (opt->live ? "" : "'s copy") + " (see SHOW WARNINGS)";
      return false;
    }
    if (!opt->live && !archive_in_file && mt.archived_at.empty()) {
      *refusal = shown +
                 " has no __archived_at column and the manifest gives no "
                 "\"archived_at\" for " + name +
                 ": archived rows need their archive time";
      return false;
    }
    // The manifest's column types, when it has them: they must be the
    // table's now (a file exported before a DDL).
    if (format == "json") archive_type = "VARCHAR";
    std::string column_refusal;
    const std::set<std::string> weighted_set = [&] {
      std::set<std::string> s;
      for (const std::string &w : split_names(state.weight_columns))
        s.insert(w);
      return s;
    }();
    if (with_share(
            thd, t.db, t.tbl,
            [&](const TABLE_SHARE &share) {
              for (const auto &[n, sig] : defs) {
                const Field *f = nullptr;
                for (Field **p = share.field; *p != nullptr; ++p)
                  if (same_name((*p)->field_name, n)) f = *p;
                if (f == nullptr) {
                  column_refusal =
                      opt->live ? name + ": column " + n +
                                      " is no longer in the table: try again"
                                : name + ": column " + n +
                                      " of the copy is not in the table (a "
                                      "DDL not applied yet): try again";
                  return;
                }
                // Generated first: its signature never matches the copy's
                // (the copy records it as a plain column).
                if (f->is_gcol()) {
                  column_refusal =
                      name + ": column " + n +
                      " is generated: its values in the file cannot be "
                      "checked against MySQL's expression";
                  return;
                }
                std::string type_err;
                const std::string duck = duckdb_column_type(*f, &type_err);
                if (duck.empty() ||
                    (!opt->live && copy_column_signature(*f, duck) != sig)) {
                  column_refusal = name + ": column " + n +
                                   " differs between the table and its copy "
                                   "(a DDL not applied yet): try again";
                  return;
                }
                for (const auto &mc : mcols)
                  if (same_name(mc[0], n) && !mc[1].empty() &&
                      mc[1] != mysql_type_text(*f))
                    warnings->push_back(name + ": column " + n + " is " +
                                        mc[1] + " in the manifest, " +
                                        mysql_type_text(*f) +
                                        " in the table");
                // A JSON file is read with every column as text, JSON ones
                // as JSON (reader_sql).
                if (format == "json")
                  file_type[n] =
                      f->real_type() == MYSQL_TYPE_JSON ? "JSON" : "VARCHAR";
                ColumnSql cs;
                const std::string r = "f." + quote_ident(file_col[n]);
                const std::string why =
                    column_sql(*f, duck, r, file_type[n], &cs);
                if (!why.empty()) {
                  column_refusal = name + ": column " + n + ": " + why;
                  return;
                }
                if (opt->live) {
                  // Strict mode refuses the empty ENUM value (MySQL writes
                  // it only outside strict mode, with a warning).
                  if (f->real_type() == MYSQL_TYPE_ENUM) {
                    cs.bad = "(" + cs.bad + ") OR " + cs.conv + " = ''";
                    cs.why += " (the empty value is refused in strict mode)";
                  }
                  t.literal_sql.push_back(literal_sql(*f, quote_ident(n)));
                }
                sql_of[n] = cs;
                if (f->real_type() == MYSQL_TYPE_JSON)
                  t.json_columns.push_back(n);
                if (!opt->live && weighted_set.count(n) > 0) {
                  // Only for values the character set holds: the others are
                  // refused with their reason (mysql_weight would fail).
                  const std::string cq = quote_ident("c:" + n);
                  const std::string cs_num =
                      std::to_string(f->charset()->number);
                  weight_sql[n] = "(CASE WHEN mysql_charset_length(" + cq +
                                  ", " + cs_num + ") IS NOT NULL THEN "
                                  "mysql_weight(" + cq + ", " + cs_num +
                                  ") END)";
                }
                if (!opt->live && !index_column_type(*f).empty()) {
                  std::string idx, e;
                  if (index_from_value_sql(*f,
                                           "CAST(" + quote_ident("c:" + n) +
                                               " AS VARCHAR)",
                                           &idx, &e)) {
                    column_refusal = name + ": column " + n + ": " + e;
                    return;
                  }
                  index_sql[n] = idx;
                }
              }
            },
            refusal))
      return false;
    if (!column_refusal.empty()) {
      *refusal = column_refusal;
      return false;
    }
    if (!warnings->empty()) {
      *refusal = "the manifest's column types for " + name +
                 " are not the table's (see SHOW WARNINGS)";
      return false;
    }

    // The archive time: the file's column (UTC; with an offset converted),
    // or the manifest's fixed one.
    std::string archive;
    if (archive_in_file) {
      const std::string r = "f.\"__archived_at\"";
      const std::string text =
          archive_type == "VARCHAR" ? r : "CAST(" + r + " AS VARCHAR)";
      archive =
          archive_type == "TIMESTAMP WITH TIME ZONE" ? "timezone('UTC', " + r +
                                                           ")"
          : archive_type == "TIMESTAMP"
              ? r
              : "(CASE WHEN regexp_matches(" + text +
                    ", '(Z|[+-][0-9]{2}(:?[0-9]{2})?)$') THEN timezone('UTC', "
                    "TRY_CAST(" + text + " AS TIMESTAMPTZ)) ELSE TRY_CAST(" +
                    text + " AS TIMESTAMP) END)";
    } else if (!mt.archived_at.empty()) {
      archive = "TRY_CAST(" + quote_literal(mt.archived_at) + " AS TIMESTAMP)";
    } else {
      archive = "CAST(NULL AS TIMESTAMP)";  // live import: every row is live
    }

    // The staging query: layer 1 converts (columns "c:<name>", the file's
    // value as "r:<name>"), layer 2 computes the hidden columns and the
    // first reason a row cannot be imported.
    std::string l1 = archive + " AS \"__a\"";
    if (archive_in_file) l1 += ", f.\"__archived_at\" AS \"__ar\"";
    for (const auto &[n, sig] : defs) {
      l1 += ", " + sql_of[n].conv + " AS " + quote_ident("c:" + n) + ", f." +
            quote_ident(file_col[n]) + " AS " + quote_ident("r:" + n);
    }
    // The archive time first, when it does not read as a time. A row
    // without one (a live row) goes on to the value checks: a CASE branch
    // that matched every live row would skip them.
    std::string bad = "CASE";
    if (archive_in_file)
      bad += " WHEN \"__a\" IS NULL AND \"__ar\" IS NOT NULL THEN "
             "'__archived_at: not a time'";
    else if (!mt.archived_at.empty())
      bad += " WHEN \"__a\" IS NULL THEN 'archived_at of the manifest: not "
             "a time'";
    // NOT NULL columns, then each column's own check (on the converted
    // value, with "f." standing for the layer's raw value).
    for (const auto &[n, sig] : defs) {
      const std::string rq = quote_ident("r:" + n);
      const bool not_null = sig.find("|not null") != std::string::npos;
      if (not_null)
        bad += " WHEN " + rq + " IS NULL THEN " +
               quote_literal(n + ": NULL in a NOT NULL column");
      // The checks refer to the file's column as f."x" and to the
      // converted value by its expression: in layer 2 both are columns.
      const std::string fr = "f." + quote_ident(file_col[n]);
      const std::string conv = sql_of[n].conv;
      auto layer2 = [&](std::string check) {
        size_t at;
        while ((at = check.find(conv)) != std::string::npos)
          check.replace(at, conv.size(), quote_ident("c:" + n));
        while ((at = check.find(fr)) != std::string::npos)
          check.replace(at, fr.size(), rq);
        return check;
      };
      bad += " WHEN " + rq + " IS NOT NULL AND (" + layer2(sql_of[n].bad) +
             ") THEN " + quote_literal(n + ": " + sql_of[n].why);
      if (!sql_of[n].bad2.empty())
        bad += " WHEN " + rq + " IS NOT NULL AND (" + layer2(sql_of[n].bad2) +
               ") THEN " + quote_literal(n + ": " + sql_of[n].why2);
    }
    bad += " END";
    std::string l2;
    if (opt->live) {
      // The table's columns and the archive time (rows with one are not
      // imported, only counted).
      for (const auto &[n, sig] : defs)
        l2 += quote_ident("c:" + n) + " AS " + quote_ident(n) + ", ";
      l2 += "\"__a\" AS \"__archived_at\", ";
    }
    for (const auto &lc : lcols) {
      const std::string &col = lc[0];
      std::string v;
      if (col == "__deleted_by") continue;
      if (col == "__archived_at") {
        v = "\"__a\"";
      } else if (col.rfind(kWeightPrefix, 0) == 0 &&
                 weight_sql.count(col.substr(strlen(kWeightPrefix))) > 0) {
        v = weight_sql[col.substr(strlen(kWeightPrefix))];
      } else if (col.rfind(kIndexPrefix, 0) == 0 &&
                 index_sql.count(col.substr(strlen(kIndexPrefix))) > 0) {
        v = index_sql[col.substr(strlen(kIndexPrefix))];
      } else if (sql_of.count(col) > 0) {
        v = quote_ident("c:" + col);
      } else {
        *refusal = name + ": the copy has a column " + col +
                   " we cannot compute from the file";
        return false;
      }
      l2 += v + " AS " + quote_ident(col) + ", ";
    }
    l2 += bad + " AS \"__bad\"";
    std::string marked_reader;
    {
      std::vector<std::pair<std::string, std::string>> jcols;
      if (format == "json") {
        for (const auto &fc : fcols) {
          bool is_json = false;
          for (const std::string &jn : t.json_columns)
            if (file_col.count(jn) > 0 && file_col[jn] == fc[0])
              is_json = true;
          jcols.emplace_back(fc[0], is_json ? "JSON" : "VARCHAR");
        }
      }
      marked_reader = reader_sql(format, kImportFileMark, m,
                                 format == "json" ? &jcols : nullptr);
    }
    t.stage_sql = "SELECT " + l2 + " FROM (SELECT " + l1 + " FROM " +
                  marked_reader + " AS f)";
    tables->push_back(std::move(t));
  }
  return false;
}

bool import_stage(const DuckRunner &run, const ImportTable &t,
                  const std::string &files_path, const std::string &stage,
                  ImportStage *out, std::string *err) {
  const std::string path = (fs::path(files_path) / t.file).string();
  const std::string name = t.db + "." + t.tbl;
  if (!t.sha256.empty()) {
    std::string hex;
    if (file_sha256(path, &hex, err)) return true;
    if (hex != t.sha256) {
      out->file_differs = true;
      out->problems.push_back(name + ": " + t.file +
                              " is not the file of the manifest (SHA-256 "
                              "differs)");
      return false;
    }
  }
  std::string sql = t.stage_sql;
  std::string lit = path;
  for (size_t at = 0; (at = lit.find('\'', at)) != std::string::npos; at += 2)
    lit.insert(at, "'");
  for (size_t at; (at = sql.find(kImportFileMark)) != std::string::npos;)
    sql.replace(at, strlen(kImportFileMark), lit);
  const std::string st = "temp.main." + quote_ident(stage);
  std::vector<std::vector<std::string>> distinct_json;
  if (run(
          [&](duckdb_connection c, std::string *e) {
            return run_sql(c, kTimeMacro, e) ||
                   run_sql(c, "CREATE OR REPLACE TEMP TABLE " +
                                  quote_ident(stage) + " AS " + sql,
                           e);
          },
          err))
    return true;
  // JSON values as MySQL prints them: parsed and printed by the server's
  // code here (on the calling thread), once per distinct value.
  for (const std::string &jc : t.json_columns) {
    const std::string q = quote_ident(jc);
    std::vector<std::vector<std::string>> values;
    if (run(
            [&](duckdb_connection c, std::string *e) {
              return query_rows(c,
                                "SELECT DISTINCT CAST(" + q +
                                    " AS VARCHAR) FROM " + st + " WHERE " + q +
                                    " IS NOT NULL AND \"__bad\" IS NULL AND "
                                    "\"__archived_at\" IS NOT NULL",
                                &values, e);
            },
            err))
      return true;
    std::vector<std::pair<std::string, std::string>> changed;
    std::vector<std::pair<std::string, std::string>> invalid;
    for (const auto &v : values) {
      std::string norm, why;
      if (json_text_to_mysql_text(v[0], &norm, &why))
        invalid.emplace_back(v[0], why);
      else if (norm != v[0])
        changed.emplace_back(v[0], norm);
    }
    if (changed.empty() && invalid.empty()) continue;
    if (run(
            [&](duckdb_connection c, std::string *e) {
              if (run_sql(c,
                          "CREATE OR REPLACE TEMP TABLE __duckdb_json_map (v "
                          "VARCHAR, n VARCHAR, why VARCHAR)",
                          e))
                return true;
              duckdb_appender app = nullptr;
              if (duckdb_appender_create_ext(c, "temp", "main",
                                             "__duckdb_json_map",
                                             &app) == DuckDBError) {
                *e = duckdb_appender_error(app);
                duckdb_appender_destroy(&app);
                return true;
              }
              bool failed = false;
              auto add = [&](const std::string &v, const std::string *n,
                             const std::string *why) {
                failed = failed ||
                         duckdb_append_varchar_length(app, v.data(), v.size()) ==
                             DuckDBError ||
                         (n != nullptr ? duckdb_append_varchar_length(
                                             app, n->data(), n->size())
                                       : duckdb_append_null(app)) ==
                             DuckDBError ||
                         (why != nullptr ? duckdb_append_varchar_length(
                                               app, why->data(), why->size())
                                         : duckdb_append_null(app)) ==
                             DuckDBError ||
                         duckdb_appender_end_row(app) == DuckDBError;
              };
              for (const auto &[v, n] : changed) add(v, &n, nullptr);
              for (const auto &[v, why] : invalid) add(v, nullptr, &why);
              if (failed || duckdb_appender_close(app) == DuckDBError) {
                *e = duckdb_appender_error(app);
                duckdb_appender_destroy(&app);
                return true;
              }
              duckdb_appender_destroy(&app);
              return run_sql(c,
                             "UPDATE " + st + " AS s SET " + q +
                                 " = CAST(m.n AS JSON) FROM __duckdb_json_map "
                                 "AS m WHERE m.n IS NOT NULL AND CAST(s." + q +
                                 " AS VARCHAR) = m.v",
                             e) ||
                     run_sql(c,
                             "UPDATE " + st + " AS s SET \"__bad\" = " +
                                 quote_literal(jc + ": not valid JSON for "
                                                    "MySQL: ") +
                                 " || m.why FROM __duckdb_json_map AS m WHERE "
                                 "m.n IS NULL AND CAST(s." + q +
                                 " AS VARCHAR) = m.v",
                             e) ||
                     run_sql(c, "DROP TABLE __duckdb_json_map", e);
            },
            err))
      return true;
  }
  // Counts, the rows refused, the duplicates.
  std::string key, key_text;
  for (const std::string &k : split_names(t.pk_columns)) {
    key += quote_ident(k) + ", ";
    key_text += (key_text.empty() ? "" : " || ', ' || ") +
                quote_literal(k + " = ") + " || coalesce(CAST(" +
                quote_ident(k) + " AS VARCHAR), 'NULL')";
  }
  if (key_text.empty()) key_text = "'a row'";
  return run(
      [&](duckdb_connection c, std::string *e) {
        std::vector<std::string> row;
        bool found = false;
        if (query_row(c,
                      "SELECT count(*), count(\"__archived_at\"), count(*) "
                      "FILTER (WHERE \"__bad\" IS NOT NULL) FROM " + st,
                      &row, &found, e))
          return true;
        out->file_rows = to_count(row[0]);
        out->archived = to_count(row[1]);
        out->live = out->file_rows - out->archived;
        out->bad = to_count(row[2]);
        if (t.manifest_rows >= 0 &&
            static_cast<unsigned long long>(t.manifest_rows) !=
                out->file_rows) {
          out->file_differs = true;
          out->problems.push_back(
              name + ": the manifest says " +
              std::to_string(t.manifest_rows) + " rows, the file has " +
              std::to_string(out->file_rows));
        }
        std::vector<std::vector<std::string>> rows;
        if (out->bad > 0 &&
            query_rows(c,
                       "SELECT " + key_text + ", \"__bad\" FROM " + st +
                           " WHERE \"__bad\" IS NOT NULL LIMIT " +
                           std::to_string(kProblemsShown),
                       &rows, e))
          return true;
        for (const auto &r : rows)
          out->problems.push_back(name + ", " + r[0] + ": " + r[1]);
        // Duplicates among the rows this import writes: the archived ones
        // (primary key and archive time) or the live ones (primary key).
        const std::string which =
            t.live ? " WHERE \"__archived_at\" IS NULL"
                   : " WHERE \"__archived_at\" IS NOT NULL";
        if (!key.empty()) {
          if (query_row(c,
                        "SELECT count(*) FROM (SELECT " + key +
                            "\"__archived_at\" FROM " + st + which +
                            " GROUP BY ALL HAVING count(*) > 1)",
                        &row, &found, e))
            return true;
          const unsigned long long dups = to_count(row[0]);
          if (dups > 0) {
            out->bad += dups;
            if (query_rows(c,
                           "SELECT " + key_text +
                               (t.live ? std::string()
                                       : " || ', archived at ' || "
                                         "CAST(\"__archived_at\" AS VARCHAR)") +
                               " FROM " + st + which +
                               " GROUP BY ALL HAVING count(*) > 1 LIMIT " +
                               std::to_string(kProblemsShown),
                           &rows, e))
              return true;
            for (const auto &r : rows)
              out->problems.push_back(name + ", " + r[0] +
                                      ": more than once in the file");
          }
        }
        return false;
      },
      err);
}

void import_drop_stage(const DuckRunner &run, const std::string &stage) {
  std::string ignored;
  run(
      [&](duckdb_connection c, std::string *e) {
        return run_sql(c, "DROP TABLE IF EXISTS temp.main." +
                              quote_ident(stage),
                       e);
      },
      &ignored);
}

}  // namespace duckdb_se
