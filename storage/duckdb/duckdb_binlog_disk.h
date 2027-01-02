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

#ifndef STORAGE_DUCKDB_DUCKDB_BINLOG_DISK_H_
#define STORAGE_DUCKDB_DUCKDB_BINLOG_DISK_H_

/*
  DWL#13 step 3: the binary log disk running short while the applier holds
  binary logs. We keep the logs the copies need (a history copy cannot be
  rebuilt from InnoDB) and, with duckdb_binlog_disk_action = STOP, stop what
  writes them before the disk is full, where binlog_error_action =
  ABORT_SERVER would shut the server down: a source becomes super_read_only,
  a replica stops its receiver (STOP REPLICA IO_THREAD). We never undo a
  stop: the DBA does.

  A watch thread of its own checks every 5 s, so the check runs also when
  the applier is stuck; it makes no DuckDB call.

  DWL#17 17b: the same thread stops writes the same way, whatever
  duckdb_binlog_disk_action says, when history copies exist and sync_binlog
  or innodb_flush_log_at_trx_commit is not 1 (a server started with other
  values): a crash could then lose history that exists only in DuckDB.
*/

#include <cstddef>
#include <string>

namespace duckdb_se {

/* duckdb_binlog_disk_action: 0 STOP, 1 NONE. */
constexpr unsigned long kBinlogDiskActionStop = 0;
constexpr unsigned long kBinlogDiskActionNone = 1;

/* The variables, set by ha_duckdb.cc and read by the watch at each check. */
void set_binlog_disk_action(unsigned long action);
void set_binlog_disk_min_free(unsigned percent);

/* Started with the binlog reader (open_engine), stopped with it. true on
   error (*err). */
bool binlog_disk_watch_start(size_t stack_size, std::string *err);
void binlog_disk_watch_stop();

/* Status: the free bytes of the binary log file system at the last check
   (0 before the first), and whether a stop we made is in force. */
unsigned long long binlog_disk_free_bytes();
bool binlog_disk_stop_in_force();

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_BINLOG_DISK_H_
