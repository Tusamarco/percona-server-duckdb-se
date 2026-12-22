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
  Backup and restore of the DuckDB copies (DWL#14).

  InnoDB and the copy must be cut at the same point: a restored server starts
  with InnoDB at the backup's GTID set and a new binary log, so a copy behind
  that point would miss transactions silently, and a copy after it would get
  them twice.

  duckdb_backup_begin('<dir>') (step 14a, quiesced form): on a server where
  nothing commits (a replica after STOP REPLICA SQL_THREAD, or a source with
  its writes stopped), it waits until the applier has applied everything,
  records the cut (gtid_executed and the applied position) in
  lake.__mysql.backup_cut, checkpoints and copies repository.duckdb to
  <dir>. The InnoDB backup is taken afterwards, still with no writes.

  At startup, a lake whose applied position is not in the binary log any more
  and whose cut marker matches it is a restored backup: the applier starts at
  the binary log file that starts at the cut's GTID set (its Previous_gtids
  plus gtid_purged: the first file written after the restore), or refuses
  to start when there is none (InnoDB and the copy come from different
  points).
*/

#ifndef STORAGE_DUCKDB_DUCKDB_BACKUP_H_
#define STORAGE_DUCKDB_DUCKDB_BACKUP_H_

#include <string>

#include "mysql/components/services/registry.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_registry.h"  // BinlogPos

namespace duckdb_se {

bool register_backup_functions(SERVICE_TYPE(registry) * reg);
void unregister_backup_functions(SERVICE_TYPE(registry) * reg);

/** CREATE TABLE of lake.__mysql.backup_cut (at most one row). */
const char *backup_cut_create_sql();

struct BackupCut {
  std::string gtid_set;
  BinlogPos position;
};

/** Reads the cut marker; *found is false when there is none. */
bool read_backup_cut(Lake::Connection &con, bool *found, BackupCut *cut,
                     std::string *err);

/**
  The GTID set of a binary log's Previous_gtids event, as gtid_executed
  prints it. `path` is the full path of the file.
*/
bool binlog_previous_gtids(const std::string &path, std::string *set,
                           std::string *err);

/**
  Sets *match when the GTIDs executed before the binary log `path` (its
  Previous_gtids plus gtid_purged) are exactly `gtid_set`.
*/
bool binlog_starts_at(const std::string &path, const std::string &gtid_set,
                      bool *match, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_BACKUP_H_
