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
  History import (DWL#14 14g-2): archived rows from Parquet, CSV or JSON
  files under duckdb_files_path straight into history copies, with the
  rules of duckdb_history_restore (duckdb_history_requests.cc runs the
  function, its undo and its replicated mode).

  A batch is a directory with a manifest.json, as duckdb_export writes it
  (or written by hand for files from elsewhere): the format, and per table
  its name, its file and optionally its row count, SHA-256, columns and a
  fixed archive time. This module reads the manifest, checks the files
  against the tables, and builds per table the SQL of a staging table:
  every column of the copy (hidden weight and ENUM / SET index columns
  computed as a load computes them) from the file's values, converted to
  the copy's types, and "__bad", the first reason a row would not be
  exactly what MySQL stores (rounding, overflow, a length, a character
  without conversion, a value not in an ENUM, invalid JSON, ...). A batch
  with any such row imports nothing.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_HISTORY_IMPORT_H_
#define STORAGE_DUCKDB_DUCKDB_HISTORY_IMPORT_H_

#include <functional>
#include <string>
#include <vector>

#include "duckdb.h"

class THD;

namespace duckdb_se {

/** Where the file's path goes in ImportTable::stage_sql: every server
    puts its own duckdb_files_path there (replicated mode). */
constexpr const char *kImportFileMark = "__duckdb_import_file__";

/** One table of an import batch, resolved where the function is called. */
struct ImportTable {
  std::string db, tbl;
  std::string file;          // relative to duckdb_files_path (dir/file)
  std::string stage_sql;     // SELECT of the staging rows (kImportFileMark)
  std::string column_defs;   // the copy's structure stage_sql was built for
  std::string pk_columns;    // the copy's primary key (\x1f list)
  std::vector<std::string> json_columns;  // normalized after staging
  std::string sha256;        // from the manifest, "" if none
  long long manifest_rows{-1};
};

struct ImportOptions {
  std::string dir;  // relative to duckdb_files_path
  std::vector<std::string> tables;  // a subset of the manifest; all if empty
  std::string mode{"missing"};      // or "replace"
  std::string from, to;             // archive time range (UTC)
  bool replicate{false};
};

/** Runs fn on a DuckDB connection: Lake::Connection::execute for the
    function (executor threads), a direct call for the binlog applier. */
using DuckRunner = std::function<bool(
    const std::function<bool(duckdb_connection, std::string *)> &,
    std::string *)>;

/**
  Reads the options and the batch's manifest and resolves its tables:
  privileges (INSERT, UPDATE for mode replace, SELECT for a check only),
  history copies, files, columns, value checks as SQL. A refusal goes to
  *refusal (details in *warnings, for SHOW WARNINGS); true on an internal
  error (*err).
*/
bool import_prepare(THD *thd, const DuckRunner &run, const std::string &json,
                    bool check_only, ImportOptions *opt,
                    std::vector<ImportTable> *tables,
                    std::vector<std::string> *warnings, std::string *refusal,
                    std::string *err);

/** The result of staging one table. */
struct ImportStage {
  unsigned long long file_rows{0}, archived{0}, live{0};
  unsigned long long bad{0};           // rows refused (values, duplicates)
  bool file_differs{false};  // not the manifest's file (checksum, row count)
  std::vector<std::string> problems;   // the first ones, for SHOW WARNINGS
};

/**
  Builds the temporary table `stage` from t's file under files_path,
  normalizes its JSON values (MySQL's text; on the calling thread, which
  needs a server session), and counts the rows that cannot be imported
  exactly and the duplicates (primary key and archive time) among the
  archived rows. The checksum and row count of the manifest are checked
  first. true on an error (*err).
*/
bool import_stage(const DuckRunner &run, const ImportTable &t,
                  const std::string &files_path, const std::string &stage,
                  ImportStage *out, std::string *err);

/** Drops the staging table (cleanup; errors ignored). */
void import_drop_stage(const DuckRunner &run, const std::string &stage);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_HISTORY_IMPORT_H_
