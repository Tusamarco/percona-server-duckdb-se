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
# DWL#10 step 10a: one crash cycle. Records the applied position, sets the
# crash point $crash_point, runs $crash_statement (the server may die
# while it runs, or after it, in the applier), restarts mysqld, waits for
# the applier and checks that the applied position did not go backwards.
# The caller then compares its tables with InnoDB.
# Usage: --let $crash_point= duckdb_crash_batch_written
#        --let $crash_statement= INSERT INTO t VALUES (1)
#        --source ../include/crash_cycle.inc
--echo # crash at $crash_point
--let $crash_before_file= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_applied_file', Value, 1)
--let $crash_before_pos= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_applied_position', Value, 1)
--source include/expect_crash.inc
--disable_query_log
--eval SET GLOBAL debug = '+d,$crash_point'
--enable_query_log
--error 0, CR_SERVER_LOST, CR_SERVER_GONE_ERROR
--eval $crash_statement
--source include/wait_until_disconnected.inc
--source include/start_mysqld.inc
--source ../include/wait_applier.inc
--let $crash_after_file= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_applied_file', Value, 1)
--let $crash_after_pos= query_get_value(SHOW GLOBAL STATUS LIKE 'duckdb_applied_position', Value, 1)
--let $crash_ok= `SELECT '$crash_after_file' > '$crash_before_file' OR ('$crash_after_file' = '$crash_before_file' AND $crash_after_pos >= $crash_before_pos)`
if (!$crash_ok)
{
  --echo The applied position went backwards: $crash_before_file:$crash_before_pos to $crash_after_file:$crash_after_pos
  --die The applied position went backwards (positions above)
}
--echo # restarted; the applied position did not go backwards
