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
# Sets $session_var to $session_value for this connection, saving the old
# value; session_var_restore.inc puts it back. The SET statements are not
# in the result. DWL#16: MySQL does not let SET_VAR set plugin variables, so
# the tests set our variables for the session instead of with a hint, and
# run the same on Percona Server and MySQL (hint_guard covers the hint).
--disable_query_log
--eval SET @session_var_saved = @@SESSION.$session_var
--eval SET SESSION $session_var = $session_value
--enable_query_log
