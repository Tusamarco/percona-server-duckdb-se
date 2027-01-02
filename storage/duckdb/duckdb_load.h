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

#ifndef STORAGE_DUCKDB_DUCKDB_LOAD_H_
#define STORAGE_DUCKDB_DUCKDB_LOAD_H_

#include <string>
#include <utility>
#include <vector>

#include "storage/duckdb/duckdb_ddl.h"  // ColumnRenames
#include "storage/duckdb/duckdb_lake.h"

class THD;
struct TABLE;
class Field;

namespace duckdb_se {

/**
  Makes the next SECONDARY_LOAD of a table already in the lake a refresh
  (DWL#4 step 4d): the copy is rebuilt from InnoDB in one DuckDB
  transaction, archived rows of history tables are kept (converted to the new
  column types, renamed columns followed), and the registry gets the new load
  position. Set by the binlog reader before it runs the internal
  SECONDARY_LOAD; the load consumes it.

  from (DWL#11 11c-1): where the copy stopped being applied (the DDL, or the
  first DDL of a refresh that waited for a RENAME) and the table's names
  since; a history copy keeps the rows purged after it as archived rows.

  ops (DWL#11 11d): the refresh may change the copy in place (the
  statement's column clauses). The load applies them only if the copy with
  them equals the table now (else it rebuilds); took_in_place() then tells
  the reader that nothing was rebuilt.
*/
void request_refresh(const std::string &db, const std::string &table,
                     const ColumnRenames &renames, const RefreshFrom &from,
                     const ColumnOps &ops = ColumnOps(),
                     bool in_place_only = false);
bool took_in_place(const std::string &db, const std::string &table);
/** DWL#11 11c-2: an in-place-only request (request_refresh(...,
    in_place_only)) found that the copy needs a rebuild, and changed
    nothing; the reader then queues the rebuild on the refresh worker. */
bool rebuild_needed(const std::string &db, const std::string &table);
/** Drops a request the load did not consume (the load failed early). */
void cancel_refresh(const std::string &db, const std::string &table);

/** The server's gtid_executed, as SELECT @@GLOBAL.gtid_executed prints it. */
std::string gtid_executed_set();

/** The consistency check (DWL#10 step 10c): duckdb_check_copy() asks for
    one, then runs SECONDARY_LOAD of the table in an internal session; the
    load sees the request and compares InnoDB with the copy instead of
    loading. Its report ends the statement as its error text, after the
    marker kCheckReport (so the server records nothing). */
constexpr const char *kCheckReport = "duckdb_check_copy report: ";
void request_check(const std::string &db, const std::string &table);
void cancel_check(const std::string &db, const std::string &table);

/** An ALTER TABLE ... SECONDARY_ENGINE_ATTRIBUTE alone (DWL#8): the next
    SECONDARY_LOAD of the table applies a history_undo_days change without
    rebuilding the copy (a retain_history change still rebuilds it). */
void request_attribute_update(const std::string &db, const std::string &table,
                              const RefreshFrom &from);
void cancel_attribute_update(const std::string &db, const std::string &table);

/**
  RENAME TABLE of a loaded table (DWL#4 step 4d): renames the lake table (or
  copies it to another schema) and its registry row, under apply_mutex.
  true on error.
*/
bool rename_in_lake(Lake::Connection &con, const std::string &db,
                    const std::string &table, const std::string &new_db,
                    const std::string &new_table, std::string *err);

/** Marks a copy stale in the lake and in the registry, under apply_mutex. */
bool mark_stale_in_lake(Lake::Connection &con, const std::string &db,
                        const std::string &table, std::string *err);

/**
  Marks a copy as waiting for a refresh after a later RENAME (state
  'refresh_pending', kept across restarts, with the column renames to apply
  then), under apply_mutex. refreshing: the refresh is queued on the
  applier's refresh worker instead (state 'refreshing', DWL#11 11c-2), and
  runs again after a restart.
*/
bool mark_refresh_pending_in_lake(Lake::Connection &con, const std::string &db,
                                  const std::string &table,
                                  const ColumnRenames &renames,
                                  const RefreshFrom &from, std::string *err,
                                  bool refreshing = false);

/** A column's signature as the registry's column_defs records it (its
    DuckDB type, MySQL type, nullability, collation, generated expression):
    two equal signatures, the same values (DWL#11 11d; DWL#14 14g-2). */
std::string copy_column_signature(const Field &f, const std::string &duck_type);

/** duckdb_history_check_only and duckdb_unload_history_confirm of the
    session (ha_duckdb.cc, DWL#3 step 3b). */
bool history_check_only(THD *thd);
bool unload_history_confirmed(THD *thd);
/** duckdb_history_scope=FULL in this session (DWL#5; read by DWL#6). */
bool history_scope_full(THD *thd);

/**
  SET GLOBAL duckdb_discard_stale_copy = 'db.table' (DWL#3 step 3b): drops a
  stale copy whose MySQL table no longer exists. History copies require
  duckdb_unload_history_confirm=ON. Reports errors with my_error. true on
  error.
*/
bool discard_stale_copy(THD *thd, const std::string &spec);

/**
  Loads a table, opened and locked by the server for SECONDARY_LOAD, into the
  lake in one DuckDB transaction. Reports errors with my_error.
  @retval true on error
*/
bool load_table_into_lake(THD *thd, const TABLE &table);

/**
  DWL#13 step 4, duckdb_rewrite_copy(): rebuilds a copy from itself in the
  order of a load (live rows by cluster_by or the primary key, then archived
  rows by cluster_by or __archived_at), under apply_mutex, in sorted runs;
  its old blocks become free in the lake file. *summary: one line for the
  caller. true on error (*err).
*/
bool rewrite_copy(THD *thd, const std::string &db, const std::string &name,
                  std::string *summary, std::string *err);

/**
  Unloads a table from the lake. explicit_unload is true for SECONDARY_UNLOAD
  and false when DDL (ALTER, DROP, partition operations) unloads the table.
  @retval true on error
*/
bool unload_table_from_lake(THD *thd, const char *db, const char *table,
                            bool explicit_unload);

/** DWL#17 17a: refreshes that kept rows removed by tagged and untagged
    statements together (duckdb_history_ddl_mixed_windows). */
unsigned long long ddl_mixed_windows();

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_LOAD_H_
