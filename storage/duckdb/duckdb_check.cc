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

#include "storage/duckdb/duckdb_check.h"

#include <exception>
#include <string>
#include <thread>

#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"    // SELECT_ACL
#include "sql/auth/auth_common.h"  // check_table_access
#include "sql/sql_class.h"
#include "sql/table.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_load.h"  // request_check, kCheckReport
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_udf.h"
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_session.h"

namespace duckdb_se {

namespace {

constexpr const char *kName = "duckdb_check_copy";

struct CheckState {
  bool done{false};
  bool failed{false};
  std::string text;
};

std::string mysql_ident(const std::string &name) {
  std::string out = "`";
  for (char c : name) {
    if (c == '`') out += '`';
    out += c;
  }
  return out + "`";
}

// Runs the check once. The comparison itself runs inside SECONDARY_LOAD of
// the table, in an internal session (duckdb_load.cc, run_consistency_check):
// the server opens the table and blocks its writes as for a load.
bool run_check(THD *thd, const std::string &spec, std::string *text,
               std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
    return true;
  }
  if (!Lake::instance().is_open()) {
    *err = "the DuckDB repository is not open (duckdb_enable)";
    return true;
  }
  std::string db, table;
  const size_t dot = spec.find('.');
  if (dot == std::string::npos) {
    if (thd->db().str == nullptr) {
      *err = "no database selected: use 'db.table'";
      return true;
    }
    db = thd->db().str;
    table = spec;
  } else {
    db = spec.substr(0, dot);
    table = spec.substr(dot + 1);
  }
  if (db.empty() || table.empty()) {
    *err = "the argument must be 'db.table' or 'table'";
    return true;
  }
  Table_ref tl(db.c_str(), db.size(), table.c_str(), table.size(),
               table.c_str(), TL_READ);
  if (check_table_access(thd, SELECT_ACL, &tl, false, 1, true)) {
    *err = "the SELECT privilege on " + db + "." + table + " is required";
    return true;
  }
  TableState state;
  if (!Registry::instance().snapshot(db, table, &state)) {
    *err = db + "." + table + " has no DuckDB copy";
    return true;
  }
  request_check(db, table);
  std::string session_err;
  unsigned sql_errno = 0;
  bool attach_failed = false;
  // The session service needs a thread of its own (as for the history
  // requests' translation).
  std::thread worker([&] {
    attach_failed = session_thread_attach();
    if (!attach_failed)
      run_internal_statements({"ALTER TABLE " + mysql_ident(db) + "." +
                               mysql_ident(table) + " SECONDARY_LOAD"},
                              &session_err, &sql_errno);
    session_thread_end(!attach_failed);
  });
  worker.join();
  cancel_check(db, table);  // if the load did not consume it
  if (attach_failed) {
    *err = "cannot start the internal session";
    return true;
  }
  const size_t at = session_err.find(kCheckReport);
  if (at == std::string::npos) {
    *err = session_err.empty() ? "the check did not run" : session_err;
    return true;
  }
  *text = session_err.substr(at + std::string(kCheckReport).size());
  // The internal session adds the error number: not part of the report.
  const size_t tail = text->rfind(" (error ");
  if (tail != std::string::npos) text->erase(tail);
  DUCKDB_LOG_INFO("duckdb_check_copy: %s", text->c_str());
  return false;
}

bool check_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  udf_result_text(initid);
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('db.table'): one constant argument", kName);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  try {
    initid->ptr = reinterpret_cast<char *>(new CheckState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", kName);
    return true;
  }
  return false;
}

void check_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<CheckState *>(initid->ptr);
  initid->ptr = nullptr;
}

char *check_main(UDF_INIT *initid, UDF_ARGS *args, char * /*result*/,
                 unsigned long *length, unsigned char *is_null,
                 unsigned char *error) {
  auto *st = reinterpret_cast<CheckState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed = run_check(thd, std::string(args->args[0], args->lengths[0]),
                             &st->text, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), kName, udf_error_text(err).c_str());
  }
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  *is_null = 0;
  *length = st->text.size();
  // The result buffer holds 255 bytes: longer texts are returned from the
  // state, which lives until deinit.
  return const_cast<char *>(st->text.data());
}

using UdfRegistrator = my_service<SERVICE_TYPE(udf_registration)>;

}  // namespace

bool register_check_function(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kName, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(check_main), check_init,
                        check_deinit)) {
    DUCKDB_LOG_ERROR("cannot register the function %s", kName);
    return true;
  }
  return false;
}

void unregister_check_function(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return;
  int was_present = 0;
  udf->udf_unregister(kName, &was_present);
}

}  // namespace duckdb_se
