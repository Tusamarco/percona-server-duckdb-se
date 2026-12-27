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
  @file storage/duckdb/duckdb_files.h

  Import and export of the copies as Parquet, CSV or JSON files (DWL#14
  14g), under duckdb_files_path.

  duckdb_export('{"dir": ..., "tables": [...], "format": ..., "scope": ...}')
  writes a batch: the tables listed, read from their copies at one point (the
  applier caught up to the binary log end, every table read in one DuckDB
  transaction), one file per table and a manifest.json in a new directory
  under duckdb_files_path: the applied position, and per table its file,
  rows, SHA-256 and columns. Live rows only (LIVE), or with the archived rows
  of history tables and their __archived_at (FULL). Values are as MySQL
  returns them, except TIMESTAMP and __archived_at, in UTC (Parquet:
  TIMESTAMP marked as UTC; CSV and JSON: text ending in +00:00), and TIME as
  MySQL's text (DuckDB's TIME cannot hold MySQL's range). CSV: NULL is an
  unquoted empty field and an empty string is "", so a reader keeps them
  apart only with quoted empty fields read as strings (DuckDB:
  allow_quoted_nulls = false).
*/

#ifndef STORAGE_DUCKDB_DUCKDB_FILES_H_
#define STORAGE_DUCKDB_DUCKDB_FILES_H_

#include <string>

#include "mysql/components/services/registry.h"

namespace duckdb_se {

/** Registers / unregisters the functions (plugin init / deinit). */
bool register_files_functions(SERVICE_TYPE(registry) * reg);
void unregister_files_functions(SERVICE_TYPE(registry) * reg);

/** SHA-256 of a file, in hex (export manifests; imports check them). */
bool file_sha256(const std::string &path, std::string *hex, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_FILES_H_
