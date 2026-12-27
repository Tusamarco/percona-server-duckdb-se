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

/**
  @file storage/duckdb/duckdb_live_import.h

  duckdb_import('{"dir": ..., "tables": [...], "mode": ..., "skip": {...},
  "chunk_rows": n}') (DWL#14 14g-3): the live rows of a batch (manifest and
  Parquet / CSV / JSON files under duckdb_files_path) into InnoDB. Every file
  is staged and checked first as in duckdb_history_import (one value MySQL
  would not keep as it is and nothing is written); then the rows go in file
  order, chunk_rows rows per InnoDB transaction of multi-row INSERTs, run by
  a session with the caller's account (ClientSession: privileges, read_only,
  the caller's sql_log_bin and foreign_key_checks), with STRICT_ALL_TABLES,
  NO_AUTO_VALUE_ON_ZERO and time_zone '+00:00'. The binlog applier brings
  the rows to the copies and replication to the replicas. Committed chunks
  stay; an error or a KILL stops the import with the point to resume from
  ("skip"). Rows with an archive time are counted, not imported.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_LIVE_IMPORT_H_
#define STORAGE_DUCKDB_DUCKDB_LIVE_IMPORT_H_

#include <string>
#include <vector>

class THD;

namespace duckdb_se {

/**
  Runs the import for the function. *text gets the result; *warnings the
  refusal details (SHOW WARNINGS), *notes what the caller should know (the
  generated columns not taken from the file). true on error (*err), with
  the resume point when some rows were committed.
*/
bool run_live_import(THD *thd, const std::string &json, std::string *text,
                     std::vector<std::string> *warnings,
                     std::vector<std::string> *notes, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_LIVE_IMPORT_H_
