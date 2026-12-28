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
# Percona Server only (hint_guard): with the session at $hint_session, a
# SET_VAR($hint_var = $hint_value) hint gives $hint_var the value
# $hint_expect for that statement, and the session value stays. The caller
# hides the query log.
--eval SET SESSION $hint_var = $hint_session
let $in_stmt = `SELECT /*+ SET_VAR($hint_var = $hint_value) */ @@SESSION.$hint_var = $hint_expect`;
if (!$in_stmt)
{
  --die SET_VAR($hint_var = $hint_value) did not apply
}
let $after = `SELECT @@SESSION.$hint_var = $hint_session_expect`;
if (!$after)
{
  --die the session value of $hint_var changed after SET_VAR
}
