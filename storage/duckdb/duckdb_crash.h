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
  Crash points (DWL#10 step 10a): in a debug build, when an MTR test sets
  the debug keyword (SET GLOBAL debug = '+d,duckdb_crash_<stage>'), mysqld
  is killed with SIGKILL at that line, as a kill -9 would; the test then
  restarts it and checks that the copy equals InnoDB. In a release build
  they are empty.

    duckdb_crash_batch_read       batch read, before its DuckDB transaction
    duckdb_crash_batch_written    rows written, applied position not yet
    duckdb_crash_batch_position   applied position written, before COMMIT
    duckdb_crash_batch_committed  just after COMMIT, before the in-memory
                                  state moves
    duckdb_crash_large_piece      a large transaction, after a piece
    duckdb_crash_load_t1          load: rows appended, before T1's COMMIT
    duckdb_crash_load_between     load: after T1, before T2
    duckdb_crash_load_t2          load: inside T2, before its COMMIT
    duckdb_crash_in_place         column change in place (DWL#11 11d),
                                  before its COMMIT
    duckdb_crash_history_request  history request applied, before COMMIT
    duckdb_crash_rewrite_between  duckdb_rewrite_copy: rows rewritten,
                                  before the swap (DWL#13 step 4)
    duckdb_crash_compact_copied   duckdb_compact_lake: the copy written and
                                  checked, before the renames
    duckdb_crash_compact_renames  duckdb_compact_lake: between the renames

  A DDL refresh runs the load: the load points cover it too.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_CRASH_H_
#define STORAGE_DUCKDB_DUCKDB_CRASH_H_

#include "my_dbug.h"

namespace duckdb_se {

// Returns false, so that it can sit in a chain of `a || b || ...` calls.
inline bool crash_point([[maybe_unused]] const char *name) {
  DBUG_EXECUTE_IF(name, DBUG_SUICIDE(););
  return false;
}

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_CRASH_H_
