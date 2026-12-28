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
# Runs $full_query with duckdb_history_scope = FULL for this one statement,
# set for the session around it (the query is in the result, the SET
# statements are not). DWL#16: replaces SET_VAR(duckdb_history_scope =
# FULL), which MySQL does not apply to plugin variables.
--disable_query_log
SET @full_scope_saved = @@SESSION.duckdb_history_scope;
SET SESSION duckdb_history_scope = FULL;
--enable_query_log
--eval $full_query
--disable_query_log
SET SESSION duckdb_history_scope = @full_scope_saved;
--enable_query_log
