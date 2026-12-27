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

#include "storage/duckdb/duckdb_live_import.h"

#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "duckdb.h"
#include "scope_guard.h"
#include "sql/auth/auth_acls.h"  // FILE_ACL
#include "sql/auth/sql_security_ctx.h"
#include "sql/mysqld.h"  // opt_bin_log
#include "sql/rpl_gtid.h"
#include "sql/sql_class.h"
#include "storage/duckdb/duckdb_history_import.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_offload.h"  // note_writes_by_other_session
#include "storage/duckdb/duckdb_session.h"
#include "storage/duckdb/duckdb_types.h"  // quote_ident, quote_literal

namespace duckdb_se {

namespace {

// One INSERT holds rows up to about this many bytes of text; a chunk is
// one transaction of one or more of them.
constexpr size_t kStatementBytes = 4 * 1024 * 1024;
// Progress in the error log every this many chunks of a table.
constexpr long long kProgressChunks = 100;

std::string mysql_ident(const std::string &name) {
  std::string out = "`";
  for (char ch : name) {
    out += ch;
    if (ch == '`') out += '`';
  }
  return out + "`";
}

std::string json_text(const std::string &s) {
  std::string out = "\"";
  for (char ch : s) {
    if (ch == '"' || ch == '\\') out += '\\';
    out += ch;
  }
  return out + "\"";
}

// The first column of every row, as text.
bool query_list(duckdb_connection c, const std::string &sql,
                std::vector<std::string> *out, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *e = duckdb_result_error(&res);
    *err = e != nullptr ? e : "DuckDB error";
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

std::string stage_name(size_t i) {
  return "__duckdb_live_" + std::to_string(i);
}
std::string rows_name(size_t i) {
  return "__duckdb_live_rows_" + std::to_string(i);
}

// What a table of the batch got.
struct TableDone {
  std::string name;
  unsigned long long live{0}, archived{0};
  unsigned long long written{0}, skipped{0};  // rows of this call
  long long skip{0};                          // the "skip" asked
};

// The options to resume after table i with `done` of its rows written.
std::string resume_json(const ImportOptions &opt,
                        const std::vector<ImportTable> &tables, size_t i,
                        long long done) {
  std::string j = "{\"dir\": " + json_text(opt.dir) + ", \"tables\": [";
  for (size_t k = i; k < tables.size(); k++)
    j += (k == i ? "" : ", ") + json_text(tables[k].db + "." + tables[k].tbl);
  j += "], \"skip\": {" + json_text(tables[i].db + "." + tables[i].tbl) +
       ": " + std::to_string(done) + "}";
  if (opt.mode != "insert") j += ", \"mode\": " + json_text(opt.mode);
  if (opt.chunk_rows != 10000)
    j += ", \"chunk_rows\": " + std::to_string(opt.chunk_rows);
  return j + "}";
}

}  // namespace

bool run_live_import(THD *thd, const std::string &json, std::string *text,
                     std::vector<std::string> *warnings,
                     std::vector<std::string> *notes, std::string *err) {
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
  // Each chunk gets its own GTID: a GTID chosen by the session (or a tag)
  // cannot be given to them.
  if (!thd->variables.gtid_next.is_automatic() ||
      thd->variables.gtid_next.is_automatic_tagged()) {
    *err = "gtid_next must be AUTOMATIC: each chunk is a transaction with "
           "its own GTID";
    return true;
  }
  const std::string files_path = lake.files_path();
  {
    std::error_code ec;
    if (files_path.empty() || !std::filesystem::is_directory(files_path, ec)) {
      *err = files_path.empty()
                 ? "duckdb_files_path is not set: imports and exports use "
                   "only that directory (set it in the configuration and "
                   "restart)"
                 : "duckdb_files_path " + files_path + " is not a directory";
      return true;
    }
  }
  std::string lake_err;
  std::unique_ptr<Lake::Connection> con = lake.connect(thd, &lake_err);
  if (con == nullptr) {
    *err = lake_err;
    return true;
  }
  const DuckRunner run =
      [&](const std::function<bool(duckdb_connection, std::string *)> &fn,
          std::string *e) { return con->execute(fn, e); };

  ImportOptions opt;
  opt.live = true;
  opt.mode = "insert";
  std::vector<ImportTable> tables;
  std::string refusal;
  if (import_prepare(thd, run, json, false, &opt, &tables, warnings, &refusal,
                     err))
    return true;
  if (!refusal.empty()) {
    *err = refusal;
    return true;
  }
  for (const ImportTable &t : tables)
    for (const std::string &n : t.notes) notes->push_back(n);
  // With sql_log_bin = 0 the guard refuses every write to a table with a
  // copy (the copy follows the binary log): we refuse before staging.
  if (opt_bin_log && (thd->variables.option_bits & OPTION_BIN_LOG) == 0)
    for (const ImportTable &t : tables) {
      TableState state;
      if (Registry::instance().snapshot(t.db, t.tbl, &state)) {
        *err = "sql_log_bin = 0: the rows of " + t.db + "." + t.tbl +
               " would not be written to the binary log, and its DuckDB copy "
               "follows the binary log (it would silently differ from "
               "InnoDB); nothing imported";
        return true;
      }
    }

  // Every file staged and checked before the first row is written.
  size_t staged = 0, listed = 0;
  auto drop = create_scope_guard([&] {
    std::string ignored;
    con->execute_cleanup(
        [&](duckdb_connection c, std::string *e) {
          for (size_t i = 0; i < staged; i++)
            run_sql(c, "DROP TABLE IF EXISTS temp.main." +
                           quote_ident(stage_name(i)), e);
          for (size_t i = 0; i < listed; i++)
            run_sql(c, "DROP TABLE IF EXISTS temp.main." +
                           quote_ident(rows_name(i)), e);
          return false;
        },
        &ignored);
  });
  std::vector<TableDone> done(tables.size());
  unsigned long long bad = 0, files_differ = 0;
  for (size_t i = 0; i < tables.size(); i++) {
    ImportStage st;
    staged = i + 1;
    if (import_stage(run, tables[i], files_path, stage_name(i), &st, err))
      return true;
    bad += st.bad;
    if (st.file_differs) files_differ++;
    for (const std::string &p : st.problems) warnings->push_back(p);
    done[i].name = tables[i].db + "." + tables[i].tbl;
    done[i].live = st.live;
    done[i].archived = st.archived;
    done[i].skip = tables[i].skip;
  }
  if (bad > 0 || files_differ > 0) {
    std::string what;
    if (files_differ > 0)
      what = std::to_string(files_differ) +
             " file(s) of the batch are not the files of the manifest";
    if (bad > 0)
      what += (what.empty() ? "" : ", ") + std::to_string(bad) +
              " row(s) of the batch cannot be imported exactly";
    *err = what +
           " (see SHOW WARNINGS, the first ones per table); nothing imported";
    return true;
  }
  for (size_t i = 0; i < tables.size(); i++)
    if (static_cast<unsigned long long>(tables[i].skip) > done[i].live) {
      *err = "\"skip\" for " + done[i].name + " is " +
             std::to_string(tables[i].skip) + ", the file has " +
             std::to_string(done[i].live) + " live rows";
      return true;
    }

  // The live rows of each table as INSERT rows, numbered in file order.
  for (size_t i = 0; i < tables.size(); i++) {
    const ImportTable &t = tables[i];
    std::string row = "'(' || ";
    for (size_t k = 0; k < t.literal_sql.size(); k++)
      row += (k == 0 ? "" : " || ', ' || ") + t.literal_sql[k];
    row += " || ')'";
    listed = i + 1;
    if (run(
            [&](duckdb_connection c, std::string *e) {
              return run_sql(c,
                             "CREATE OR REPLACE TEMP TABLE " +
                                 quote_ident(rows_name(i)) +
                                 " AS SELECT row_number() OVER (ORDER BY "
                                 "rowid) AS n, " + row + " AS v FROM "
                                 "temp.main." + quote_ident(stage_name(i)) +
                                 " WHERE \"__archived_at\" IS NULL",
                             e);
            },
            err))
      return true;
  }

  // The session that writes: the caller's account, its sql_log_bin and
  // foreign_key_checks.
  std::vector<std::string> setup = {
      "SET SESSION sql_mode = 'STRICT_ALL_TABLES,NO_AUTO_VALUE_ON_ZERO,"
      "NO_ENGINE_SUBSTITUTION'",
      "SET SESSION time_zone = '+00:00'", "SET SESSION autocommit = 1",
      std::string("SET SESSION foreign_key_checks = ") +
          ((thd->variables.option_bits & OPTION_NO_FOREIGN_KEY_CHECKS) != 0
               ? "0"
               : "1")};
  if ((thd->variables.option_bits & OPTION_BIN_LOG) == 0)
    setup.push_back("SET SESSION sql_log_bin = 0");
  ClientSession session;
  unsigned sql_errno = 0;
  if (session.open(thd->security_context(), setup, err, &sql_errno))
    return true;
  // The chunks commit in `session`, not in the caller's connection: when we
  // return (done or stopped after some chunks), the caller's next offloaded
  // query must wait for them too (duckdb_offload_wait_applied).
  struct NoteWrites {
    THD *thd;
    ~NoteWrites() { note_writes_by_other_session(thd); }
  } note_writes{thd};

  const std::string by = std::string(thd->security_context()->priv_user().str) +
                         "@" + thd->security_context()->priv_host().str;
  for (size_t i = 0; i < tables.size(); i++) {
    const ImportTable &t = tables[i];
    TableDone &d = done[i];
    std::string cols, update;
    for (size_t k = 0; k < t.columns.size(); k++) {
      const std::string c = mysql_ident(t.columns[k]);
      cols += (k == 0 ? "" : ", ") + c;
      update += (k == 0 ? "" : ", ") + c + " = __duckdb_new." + c;
    }
    const std::string head = "INSERT INTO " + mysql_ident(t.db) + "." +
                             mysql_ident(t.tbl) + " (" + cols + ") VALUES ";
    std::string tail;
    if (opt.mode == "missing") {
      // A no-op update: a row whose key exists is left as it is (0
      // affected rows), the others are inserted (1 each).
      std::string key = t.pk_columns.substr(0, t.pk_columns.find('\x1f'));
      if (key.empty()) key = t.columns.front();
      tail = " ON DUPLICATE KEY UPDATE " + mysql_ident(key) + " = " +
             mysql_ident(key);
    } else if (opt.mode == "replace") {
      tail = " AS __duckdb_new ON DUPLICATE KEY UPDATE " + update;
    }

    const long long total = static_cast<long long>(d.live);
    long long at = t.skip, chunks = 0;
    while (at < total) {
      auto stop = [&](const std::string &why) {
        // Nothing written by this call: no point to resume from.
        bool any = at > t.skip;
        for (size_t k = 0; k < i; k++) any = any || done[k].written > 0;
        *err = d.name + ": " + std::to_string(at) + " of " +
               std::to_string(total) + " live rows imported" +
               (t.skip > 0 ? " (with the " + std::to_string(t.skip) +
                                 " skipped)"
                           : "") +
               "; " + why +
               (any ? ". To resume: SELECT duckdb_import('" +
                          resume_json(opt, tables, i, at) + "')"
                    : "; nothing imported");
        DUCKDB_LOG_WARNING("import of %s by %s from %s stopped: %s",
                           d.name.c_str(), by.c_str(), t.file.c_str(),
                           err->c_str());
        return true;
      };
      if (thd->killed) return stop("interrupted, the next chunk not begun");
      const long long last = std::min(total, at + opt.chunk_rows);
      std::vector<std::string> rows;
      if (run(
              [&](duckdb_connection c, std::string *e) {
                return query_list(c,
                                  "SELECT v FROM temp.main." +
                                      quote_ident(rows_name(i)) +
                                      " WHERE n > " + std::to_string(at) +
                                      " AND n <= " + std::to_string(last) +
                                      " ORDER BY n",
                                  &rows, e);
              },
              err))
        return stop("reading the next chunk failed: " + *err);
      std::string e;
      unsigned long long affected = 0, chunk_affected = 0;
      bool failed = session.run("BEGIN", &affected, &e, &sql_errno);
      for (size_t r = 0; !failed && r < rows.size();) {
        std::string sql = head;
        size_t first = r;
        while (r < rows.size() &&
               (r == first || sql.size() + rows[r].size() < kStatementBytes)) {
          sql += (r == first ? "" : ", ") + rows[r];
          r++;
        }
        sql += tail;
        failed = session.run(sql, &affected, &e, &sql_errno);
        chunk_affected += affected;
      }
      if (!failed) failed = session.run("COMMIT", &affected, &e, &sql_errno);
      if (failed) {
        std::string ignored;
        unsigned ignored_errno = 0;
        session.run("ROLLBACK", &affected, &ignored, &ignored_errno);
        return stop("the next chunk failed, nothing of it written: " + e);
      }
      const unsigned long long n = static_cast<unsigned long long>(last - at);
      d.written += opt.mode == "missing" ? chunk_affected : n;
      if (opt.mode == "missing") d.skipped += n - chunk_affected;
      at = last;
      if (++chunks % kProgressChunks == 0)
        DUCKDB_LOG_INFO("import of %s: %lld of %lld live rows", d.name.c_str(),
                        at, total);
    }
    DUCKDB_LOG_INFO(
        "import of %s by %s from %s: %llu live rows written, %llu already "
        "there, %llu archived rows not imported",
        d.name.c_str(), by.c_str(), t.file.c_str(), d.written, d.skipped,
        d.archived);
  }

  // The result, per table.
  for (size_t i = 0; i < done.size(); i++) {
    const TableDone &d = done[i];
    std::string s = d.name + ": " + std::to_string(d.written) + " live rows " +
                    (opt.mode == "replace" ? "written (new or replaced)"
                                           : "inserted");
    if (opt.mode == "missing")
      s += ", " + std::to_string(d.skipped) + " already there (key exists)";
    if (d.skip > 0) s += ", " + std::to_string(d.skip) + " skipped (\"skip\")";
    if (d.archived > 0)
      s += ", " + std::to_string(d.archived) +
           " archived rows in the file not imported (duckdb_history_import)";
    *text += (i == 0 ? "" : "; ") + s;
  }
  return false;
}

}  // namespace duckdb_se
