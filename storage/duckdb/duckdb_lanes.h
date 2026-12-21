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

#ifndef STORAGE_DUCKDB_DUCKDB_LANES_H_
#define STORAGE_DUCKDB_DUCKDB_LANES_H_

#include <array>
#include <cstddef>

#include "storage/duckdb/duckdb_progress.h"  // Lane

class THD;

namespace duckdb_se {

/**
  Which lane an offloaded query runs in (DWL#12, 2026-12-18).

  In this order:
  1. duckdb_query_lane = SHORT or HEAVY (session, or a SET_VAR hint).
  2. The statement's shape ran before: its average time in DuckDB against
     duckdb_short_query_time. The shape is MySQL's statement digest (values
     replaced by '?') and the current database.
  3. First time seen with use_secondary_engine = ON: MySQL's cost of the
     InnoDB plan against duckdb_short_query_cost (0: not used).
  4. Otherwise (FORCED, FULL scope: MySQL plans no InnoDB plan) the heavy
     lane.
*/
struct LaneChoice {
  Lane lane{Lane::HEAVY};
  const char *reason{""};
  double cost{-1};        // InnoDB plan cost, -1 when unknown
  double history_ms{-1};  // average time of the shape, -1 when not known
  bool has_key{false};
  std::array<unsigned char, 32> key{};  // the shape, when has_key
};

LaneChoice choose_lane(THD *thd, double innodb_cost);

/** Records the time a statement of this shape held its place (ms). */
void lane_history_record(const std::array<unsigned char, 32> &key, double ms);

/** Remembers the InnoDB plan cost of the session's current statement
    (secondary_engine_pre_prepare_hook, InnoDB planning pass). */
void remember_innodb_cost(THD *thd, double cost);
/** The cost remembered for the session's current statement, and forgets it;
    -1 when there is none (FORCED, FULL scope). */
double take_innodb_cost(THD *thd);
/** Session end. */
void forget_innodb_cost(THD *thd);

unsigned long long lane_history_hits();
unsigned long long lane_history_misses();
unsigned long long lane_history_entries();
/** Drops shapes until the history fits duckdb_lane_history_size (after the
    variable is lowered). */
void lane_history_resize();
/** Bytes the history allocates (malloc's overhead not counted). */
unsigned long long lane_history_bytes();

// Variables (ha_duckdb.cc).
unsigned int short_query_time_ms();
unsigned long long short_query_cost();
unsigned int short_queries_reserved();
/** duckdb_lane_history_size, in bytes. */
unsigned long long lane_history_size();
/** duckdb_query_lane: 0 AUTO, 1 SHORT, 2 HEAVY. */
unsigned int query_lane(THD *thd);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_LANES_H_
