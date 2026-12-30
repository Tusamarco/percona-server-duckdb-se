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

#include "storage/duckdb/duckdb_maintenance.h"

#include <cstdio>
#include <exception>
#include <string>

#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/sql_security_ctx.h"
#include "sql/sql_class.h"
#include "string_with_len.h"
#include "storage/duckdb/duckdb_lake.h"  // udf_error_text
#include "storage/duckdb/duckdb_load.h"  // rewrite_copy
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_udf.h"

namespace duckdb_se {

namespace {

constexpr const char *kRewrite = "duckdb_rewrite_copy";
constexpr const char *kCompact = "duckdb_compact_lake";

struct CallState {
  bool done{false};
  bool failed{false};
  std::string text;
};

bool common_checks(THD *thd, std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
    return true;
  }
  if (!thd->security_context()
           ->has_global_grant(STRING_WITH_LEN("BACKUP_ADMIN"))
           .first) {
    *err = "the BACKUP_ADMIN privilege is required";
    return true;
  }
  if (!Lake::instance().is_open()) {
    *err = "the DuckDB repository is not open (duckdb_enable)";
    return true;
  }
  return false;
}

bool run_rewrite(THD *thd, const std::string &spec, std::string *text,
                 std::string *err) {
  if (common_checks(thd, err)) return true;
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
  return rewrite_copy(thd, db, table, text, err);
}

bool run_compact(THD *thd, std::string *text, std::string *err) {
  if (common_checks(thd, err)) return true;
  return compact_lake(text, err);
}

bool call_init(UDF_INIT *initid, UDF_ARGS *args, char *message,
               const char *name, unsigned int nargs) {
  udf_result_text(initid);
  if (args->arg_count != nargs || (nargs == 1 && args->args[0] == nullptr)) {
    if (nargs == 1)
      snprintf(message, MYSQL_ERRMSG_SIZE,
               "%s('db.table'): one constant argument", name);
    else
      snprintf(message, MYSQL_ERRMSG_SIZE, "%s(): no arguments", name);
    return true;
  }
  if (nargs == 1) args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  try {
    initid->ptr = reinterpret_cast<char *>(new CallState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", name);
    return true;
  }
  return false;
}

bool rewrite_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return call_init(initid, args, message, kRewrite, 1);
}

bool compact_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return call_init(initid, args, message, kCompact, 0);
}

void call_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<CallState *>(initid->ptr);
  initid->ptr = nullptr;
}

template <typename Run>
char *call_main(UDF_INIT *initid, const char *name, unsigned long *length,
                unsigned char *is_null, unsigned char *error, Run run) {
  auto *st = reinterpret_cast<CallState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed = run(thd, &st->text, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), name, udf_error_text(err).c_str());
  }
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  *is_null = 0;
  *length = st->text.size();
  // Longer than the 255-byte result buffer: returned from the state, which
  // lives until deinit.
  return const_cast<char *>(st->text.data());
}

char *rewrite_main(UDF_INIT *initid, UDF_ARGS *args, char *,
                   unsigned long *length, unsigned char *is_null,
                   unsigned char *error) {
  const std::string spec(args->args[0], args->lengths[0]);
  return call_main(initid, kRewrite, length, is_null, error,
                   [&](THD *thd, std::string *text, std::string *err) {
                     return run_rewrite(thd, spec, text, err);
                   });
}

char *compact_main(UDF_INIT *initid, UDF_ARGS *, char *, unsigned long *length,
                   unsigned char *is_null, unsigned char *error) {
  return call_main(initid, kCompact, length, is_null, error, run_compact);
}

using UdfRegistrator = my_service<SERVICE_TYPE(udf_registration)>;

}  // namespace

bool register_maintenance_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kRewrite, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(rewrite_main),
                        rewrite_init, call_deinit) ||
      udf->udf_register(kCompact, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(compact_main),
                        compact_init, call_deinit)) {
    int was_present = 0;
    udf->udf_unregister(kRewrite, &was_present);
    return true;
  }
  return false;
}

void unregister_maintenance_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return;
  int was_present = 0;
  udf->udf_unregister(kRewrite, &was_present);
  udf->udf_unregister(kCompact, &was_present);
}

}  // namespace duckdb_se
