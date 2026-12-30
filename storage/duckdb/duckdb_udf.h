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

/*
  The plugin's loadable functions return text for people to read. Without
  a declared character set a string result is binary: the mysql client
  shows it in hex (--binary-as-hex), connectors return bytes, comparisons
  are binary. We declare utf8mb4 through the mysql_udf_metadata service in
  each function's init.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_UDF_H_
#define STORAGE_DUCKDB_DUCKDB_UDF_H_

#include "mysql/components/services/registry.h"
#include "mysql/udf_registration_types.h"

namespace duckdb_se {

/** Acquires mysql_udf_metadata before the functions are registered. */
bool acquire_udf_metadata(SERVICE_TYPE(registry) * reg);
/** Releases it after the functions are unregistered. */
void release_udf_metadata();
/** In a function's init: its string result is utf8mb4 text. */
void udf_result_text(UDF_INIT *initid);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_UDF_H_
