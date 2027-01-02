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

#include "storage/duckdb/duckdb_history_view.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/sql_security_ctx.h"
#include "sql/item_func.h"
#include "sql/query_options.h"  // OPTION_BIN_LOG
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "string_with_len.h"
#include "storage/duckdb/duckdb_guard.h"  // guard_active
#include "storage/duckdb/duckdb_lake.h"  // udf_error_text
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_session.h"  // ClientSession
#include "storage/duckdb/duckdb_udf.h"

namespace duckdb_se {

const char kHistoryMarker[] = "duckdb_history";

namespace {

constexpr const char *kCreateView = "duckdb_history_view";
constexpr const char *kArchivedAtName = "duckdb_archived_at";
// An array, not a pointer: STRING_WITH_LEN takes its length with sizeof.
constexpr char kReader[] = "DUCKDB_HISTORY_READER";

std::string mysql_ident(const std::string &name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += '`';
    out += c;
  }
  return out + "`";
}

// 'db.name' or 'name' (in the current database).
bool split_name(THD *thd, const std::string &spec, std::string *db,
                std::string *name, std::string *err) {
  const size_t dot = spec.find('.');
  if (dot == std::string::npos) {
    if (thd->db().str == nullptr) {
      *err = "no database selected: use 'db.name'";
      return true;
    }
    *db = thd->db().str;
    *name = spec;
  } else {
    *db = spec.substr(0, dot);
    *name = spec.substr(dot + 1);
  }
  if (db->empty() || name->empty()) {
    *err = "the names must be 'db.name' or 'name'";
    return true;
  }
  return false;
}

// ----------------------------------------------------- duckdb_history()
// The marker: never run successfully. Nullable and never constant, so the
// optimizer keeps the condition and MySQL evaluates it when it runs the
// query itself. In a history view it has no argument: the view's one
// table is the instance, and a call without column arguments stays
// non-deterministic (Item_udf_func::m_non_deterministic, set when it is
// resolved); with a column, MySQL may replace the column by an equal one or
// by a constant (WHERE id = 1), and a constant call is evaluated while the
// query is optimized. In a query, the argument names the table instance.

bool marker_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (args->arg_count > 1) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s() in a history view, %s(column) in a query: at most one "
             "argument",
             kHistoryMarker, kHistoryMarker);
    return true;
  }
  initid->maybe_null = true;
  initid->const_item = false;
  return false;
}

long long marker_main(UDF_INIT *, UDF_ARGS *, unsigned char *is_null,
                      unsigned char *error) {
  THD *thd = current_thd;
  // In an INSERT the marker runs in the view's CHECK OPTION, which ignores a
  // pending error (the comparison then counts as true and the row would be
  // written). The guard stops these statements first; should one get here,
  // we return 0 without an error and the CHECK OPTION refuses the row.
  if (thd != nullptr && thd->lex != nullptr) {
    const enum_sql_command cmd = thd->lex->sql_command;
    if (cmd == SQLCOM_INSERT || cmd == SQLCOM_REPLACE || cmd == SQLCOM_LOAD) {
      *is_null = 0;
      *error = 0;
      return 0;
    }
  }
  if (thd != nullptr && !thd->is_error())
    my_error(ER_UDF_ERROR, MYF(0), kHistoryMarker,
             "a history view (or duckdb_history()) can be read only in "
             "DuckDB, with a SELECT: this statement runs in MySQL (not "
             "offloaded, see duckdb_offload_last_refusal; or a write through "
             "the view)");
  *is_null = 1;
  *error = 1;
  return 0;
}

// ------------------------------------------------- duckdb_archived_at()
// A history view's column: CAST(duckdb_archived_at() AS DATETIME(6)), when
// the row was archived, NULL for a live row. The translator reads it from
// the view's table instance (__archived_at, in the session time zone); run
// by MySQL it fails, as the marker does. No argument, for the marker's
// reason: a column argument could be moved to an equal column.

bool archived_at_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (args->arg_count != 0) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s(): no argument, in a history view's column list",
             kArchivedAtName);
    return true;
  }
  initid->maybe_null = true;
  initid->const_item = false;
  return false;
}

char *archived_at_main(UDF_INIT *, UDF_ARGS *, char *, unsigned long *,
                       unsigned char *is_null, unsigned char *error) {
  THD *thd = current_thd;
  if (thd != nullptr && !thd->is_error())
    my_error(ER_UDF_ERROR, MYF(0), kArchivedAtName,
             "a history view's archived_at column can be read only in "
             "DuckDB, with a SELECT on the view: this statement runs in "
             "MySQL (see duckdb_offload_last_refusal)");
  *is_null = 1;
  *error = 1;
  return nullptr;
}

// ------------------------------------------------ duckdb_history_view()

struct CallState {
  bool done{false};
  bool failed{false};
  std::string text;
};

bool create_view(THD *thd, const std::string &table_spec,
                 const std::string &view_spec, const std::string &column,
                 std::string *text, std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
    return true;
  }
  // Without the guard a read of the view could be planned in MySQL, where
  // the marker fails, and a write through it would not be stopped.
  if (!guard_active()) {
    *err =
        "a history view requires the duckdb_guard plugin, which is not active";
    return true;
  }
  // The caller becomes the view's definer: without the privilege the view
  // would refuse every read.
  if (!thd->security_context()
           ->has_global_grant(STRING_WITH_LEN(kReader))
           .first) {
    *err = std::string("the ") + kReader +
           " privilege is required (the caller becomes the view's definer, "
           "whose privilege the view needs)";
    return true;
  }
  std::string db, table, vdb, view;
  if (split_name(thd, table_spec, &db, &table, err) ||
      split_name(thd, view_spec, &vdb, &view, err))
    return true;
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state)) {
    *err = db + "." + table + " has no DuckDB copy";
    return true;
  }
  if (!state.retain_history) {
    *err = db + "." + table + " does not keep history (retain_history)";
    return true;
  }
  // The marker without argument: the view reads one table, which is the
  // instance (find_history_markers() in the translator). The table's
  // columns, then when each row was archived (DWL#17 17d-3) under the
  // name asked for ('' = no such column).
  const std::string qtable = mysql_ident(db) + "." + mysql_ident(table);
  const std::string archived =
      column.empty() ? std::string()
                     : std::string(", CAST(") + kArchivedAtName +
                           "() AS DATETIME(6)) AS " + mysql_ident(column);
  const std::string sql =
      "CREATE OR REPLACE SQL SECURITY DEFINER VIEW " + mysql_ident(vdb) + "." +
      mysql_ident(view) + " AS SELECT *" + archived + " FROM " + qtable +
      " WHERE " + kHistoryMarker + "() = 1 WITH CHECK OPTION";
  // The caller's account (MySQL checks CREATE VIEW, SELECT, DROP for a
  // replacement) and the caller's sql_log_bin: the view replicates as the
  // caller's own DDL would.
  std::vector<std::string> setup;
  if ((thd->variables.option_bits & OPTION_BIN_LOG) == 0)
    setup.push_back("SET SESSION sql_log_bin = 0");
  ClientSession session;
  unsigned sql_errno = 0;
  if (session.open(thd->security_context(), setup, err, &sql_errno)) return true;
  unsigned long long affected = 0;
  if (session.run(sql, &affected, err, &sql_errno)) return true;
  session.close();
  const Security_context *sctx = thd->security_context();
  *text = "view " + vdb + "." + view + ": the full history of " + db + "." +
          table +
          (column.empty() ? std::string()
                          : ", archived time in column " + column) +
          " (definer " + sctx->priv_user().str + "@" + sctx->priv_host().str +
          ")";
  DUCKDB_LOG_INFO("history %s", text->c_str());
  return false;
}

bool view_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  udf_result_text(initid);
  if (args->arg_count < 2 || args->arg_count > 3 ||
      args->args[0] == nullptr || args->args[1] == nullptr ||
      (args->arg_count == 3 && args->args[2] == nullptr)) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('db.table', 'view' [, 'archived_at column']): constant "
             "arguments",
             kCreateView);
    return true;
  }
  for (unsigned i = 0; i < args->arg_count; i++)
    args->arg_type[i] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;
  try {
    initid->ptr = reinterpret_cast<char *>(new CallState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", kCreateView);
    return true;
  }
  return false;
}

void view_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<CallState *>(initid->ptr);
  initid->ptr = nullptr;
}

char *view_main(UDF_INIT *initid, UDF_ARGS *args, char *,
                unsigned long *length, unsigned char *is_null,
                unsigned char *error) {
  auto *st = reinterpret_cast<CallState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed =
          create_view(thd, std::string(args->args[0], args->lengths[0]),
                      std::string(args->args[1], args->lengths[1]),
                      args->arg_count == 3
                          ? std::string(args->args[2], args->lengths[2])
                          : std::string("archived_at"),
                      &st->text, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), kCreateView, udf_error_text(err).c_str());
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

using UdfRegistrator = my_service<SERVICE_TYPE(udf_registration)>;

}  // namespace

size_t count_history_markers(const char *text, size_t length) {
  if (text == nullptr) return 0;
  static const std::string needle = std::string(kHistoryMarker) + "(";
  size_t n = 0;
  for (size_t i = 0; i + needle.size() <= length; i++) {
    size_t k = 0;
    while (k < needle.size() &&
           std::tolower(static_cast<unsigned char>(text[i + k])) == needle[k])
      k++;
    if (k == needle.size()) {
      n++;
      i += k - 1;
    }
  }
  return n;
}

bool is_history_marker(const Item *item) {
  if (item == nullptr || item->type() != Item::FUNC_ITEM) return false;
  const auto *f = down_cast<const Item_func *>(item);
  return f->functype() == Item_func::UDF_FUNC &&
         strcmp(f->func_name(), kHistoryMarker) == 0;
}

bool is_archived_at_call(const Item *item) {
  if (item == nullptr || item->type() != Item::FUNC_ITEM) return false;
  const auto *f = down_cast<const Item_func *>(item);
  return f->functype() == Item_func::UDF_FUNC &&
         strcmp(f->func_name(), kArchivedAtName) == 0;
}

bool register_history_view_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kHistoryMarker, INT_RESULT,
                        reinterpret_cast<Udf_func_any>(marker_main),
                        marker_init, nullptr) ||
      udf->udf_register(kArchivedAtName, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(archived_at_main),
                        archived_at_init, nullptr) ||
      udf->udf_register(kCreateView, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(view_main), view_init,
                        view_deinit)) {
    int was_present = 0;
    udf->udf_unregister(kHistoryMarker, &was_present);
    udf->udf_unregister(kArchivedAtName, &was_present);
    return true;
  }
  return false;
}

void unregister_history_view_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return;
  int was_present = 0;
  udf->udf_unregister(kHistoryMarker, &was_present);
  udf->udf_unregister(kArchivedAtName, &was_present);
  udf->udf_unregister(kCreateView, &was_present);
}

}  // namespace duckdb_se
