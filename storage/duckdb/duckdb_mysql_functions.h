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
  MySQL's collation code as DuckDB scalar functions (DWL#9 item 2): the
  offload calls them where DuckDB's own string semantics differ from
  MySQL's, so the result is MySQL's by construction.

    mysql_like(s VARCHAR, pattern BLOB, escape INTEGER, collation INTEGER)
      -> BOOLEAN: s LIKE pattern under the collation (its wildcmp). s is
      the copy's UTF-8 text; pattern is already in the collation's
      character set; escape is Item_func_like::escape().
    mysql_weight(s VARCHAR, collation INTEGER) -> BLOB: MySQL's weight of s
      under the collation, the same bytes as a weight column of the copy.
    mysql_locate(haystack VARCHAR, needle VARCHAR, start BIGINT,
      collation INTEGER) -> BIGINT: MySQL's LOCATE / INSTR / POSITION under
      the collation (its strstr), from the start position.
    mysql_charset_length(s VARCHAR, collation INTEGER) -> BIGINT: the
      length in bytes of s in the collation's character set, NULL when a
      character has no conversion there (history import, DWL#14 14g-2).
    mysql_local_time(ts TIMESTAMP, zone UBIGINT) -> TIMESTAMP: the UTC
      value ts in a MySQL time zone, as a local DATETIME, through the
      zone's own Time_zone::gmt_sec_to_TIME() (MySQL's zone tables, its
      transitions and leap seconds). zone is an id from time_zone_id().
    mysql_warning(code INTEGER, message VARCHAR) -> BOOLEAN: NULL; records
      the warning MySQL would raise for this row under the DuckDB
      connection running the statement (warnings_take() hands them to the
      session when the statement ends). Volatile.

  Registered once when the lake opens: DuckDB keeps them in its system
  catalog, visible to every connection, not stored in the file. They run
  in DuckDB's worker threads, where current_thd is null and MySQL's string
  stack guard does not check: the generator bounds the recursion of LIKE
  (kMaxLikeWildcards).
*/

#ifndef STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_
#define STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.h"

class Time_zone;

namespace duckdb_se {

/** The id mysql_local_time() takes for a MySQL time zone (DWL#9 item 4).
    MySQL keeps its time zone objects until shutdown (the named zones
    loaded once, SYSTEM, UTC and offsets), so the id stays valid; the same
    zone always gets the same id. */
uint64_t time_zone_id(const Time_zone *tz);

/** A LIKE pattern with more '%' is refused: each '%' is one recursion
    level of wildcmp (about 128 bytes of stack), with no stack check
    outside MySQL's threads. */
constexpr size_t kMaxLikeWildcards = 256;

/** A warning MySQL would raise, recorded while DuckDB runs a statement. */
struct OffloadWarning {
  unsigned code;
  std::string text;
};

/** The warnings kept per statement: MySQL keeps at most max_error_count
    (65535 at most); beyond, only the count grows. */
constexpr size_t kMaxKeptWarnings = 65535;

/** Forgets the warnings recorded under a DuckDB connection (before a run). */
void warnings_clear(idx_t connection);

/** Moves the warnings recorded under a DuckDB connection to out (at most
    kMaxKeptWarnings) and returns how many were recorded in all. */
uint64_t warnings_take(idx_t connection, std::vector<OffloadWarning> *out);

/** The DuckDB connection id (as functions see it at bind). */
idx_t connection_id(duckdb_connection con);

/** Registers the functions on the lake's database (through con). true on
    error. */
bool register_mysql_functions(duckdb_connection con, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_
