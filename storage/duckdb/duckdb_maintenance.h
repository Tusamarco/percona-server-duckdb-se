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
  Space maintenance of the DuckDB repository (DWL#13 step 4). Both need the
  BACKUP_ADMIN privilege and are refused inside a transaction.

  duckdb_rewrite_copy('db.table' | 'table'): rebuilds one copy from itself
  in the order of a load (live rows first, by cluster_by or the primary key;
  archived rows after them), so scans read fewer row groups again. InnoDB
  is not read and its writes never wait: the binlog applier waits for the
  rewrite. Returns a summary.

  duckdb_compact_lake(): copies the repository into a new file, which has
  no free blocks, checks it and puts it in place. The repository is closed
  meanwhile (as with duckdb_enable=OFF): offload falls back to InnoDB in
  LIVE scope, FULL scope reads fail, the applier catches up afterwards.
  Returns a summary with the sizes before and after.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_MAINTENANCE_H_
#define STORAGE_DUCKDB_DUCKDB_MAINTENANCE_H_

#include <string>

#include "mysql/components/services/registry.h"

namespace duckdb_se {

bool register_maintenance_functions(SERVICE_TYPE(registry) * reg);
void unregister_maintenance_functions(SERVICE_TYPE(registry) * reg);

/** Defined in ha_duckdb.cc (it closes and opens the engine). */
bool compact_lake(std::string *summary, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_MAINTENANCE_H_
