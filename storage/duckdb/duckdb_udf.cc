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

#include "storage/duckdb/duckdb_udf.h"

#include "mysql/components/services/udf_metadata.h"
#include "storage/duckdb/duckdb_log.h"

namespace duckdb_se {

namespace {

// Set in plugin init before the functions are registered and cleared in
// deinit after they are unregistered: the inits only read them.
SERVICE_TYPE(registry) *g_registry = nullptr;
my_h_service g_handle = nullptr;
SERVICE_TYPE(mysql_udf_metadata) *g_metadata = nullptr;

}  // namespace

bool acquire_udf_metadata(SERVICE_TYPE(registry) * reg) {
  if (g_handle != nullptr) return false;
  if (reg == nullptr || reg->acquire("mysql_udf_metadata", &g_handle)) {
    g_handle = nullptr;
    return true;
  }
  g_registry = reg;
  g_metadata = reinterpret_cast<SERVICE_TYPE(mysql_udf_metadata) *>(g_handle);
  return false;
}

void release_udf_metadata() {
  if (g_handle == nullptr) return;
  g_metadata = nullptr;
  g_registry->release(g_handle);
  g_handle = nullptr;
  g_registry = nullptr;
}

void udf_result_text(UDF_INIT *initid) {
  if (g_metadata == nullptr) return;  // binary, as before
  static char kCharset[] = "utf8mb4";
  if (g_metadata->result_set(initid, "charset", kCharset))
    DUCKDB_LOG_WARNING("cannot declare the result of a function as utf8mb4: "
                       "it is returned as a binary string");
}

}  // namespace duckdb_se
