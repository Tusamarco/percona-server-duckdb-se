# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
#
# For statements InnoDB cannot run (CUBE, GROUPING SETS: error 6033):
# runs $query in DuckDB (FORCED; it must run there) and $reference, the
# standard's equivalent (a UNION ALL of plain GROUP BYs), on InnoDB, and
# fails if the rows differ (compared sorted). Then shows $query's rows in
# the order DuckDB returns them (the documented order).
# Usage: --let $query= SELECT ... GROUP BY CUBE(...)
#        --let $reference= SELECT ... UNION ALL ...
#        --source ../include/duckdb_compare_sets.inc
--echo # $query
--disable_query_log
--disable_result_log
--let $duckdb_off= $MYSQLTEST_VARDIR/tmp/duckdb_sets_off.txt
--let $duckdb_on= $MYSQLTEST_VARDIR/tmp/duckdb_sets_on.txt
SET SESSION use_secondary_engine = OFF;
--output $duckdb_off
--sorted_result
--eval $reference
--let $duckdb_before= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries', Value, 1)
SET SESSION use_secondary_engine = FORCED;
--output $duckdb_on
--sorted_result
--eval $query
--let $duckdb_after= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries', Value, 1)
--enable_result_log
if ($duckdb_after == $duckdb_before)
{
  --die The query did not run in DuckDB: $query
}
--diff_files $duckdb_off $duckdb_on
--remove_file $duckdb_off
--remove_file $duckdb_on
--eval $query
SET SESSION use_secondary_engine = ON;
--enable_query_log
