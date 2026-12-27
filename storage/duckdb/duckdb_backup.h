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

  A restored server starts with InnoDB at the backup's point X (the GTID set
  XtraBackup reads from performance_schema.log_status) and a new binary log.
  The copy must reach exactly X: behind it would miss transactions silently,
  after it would get them twice.

  duckdb_backup_begin('<dir>') (14b): with the applier held, it records the
  applied position P in a marker (lake.__mysql.backup_cut), checkpoints,
  copies repository.duckdb to <dir>, then removes the marker from the live
  lake (only the copy has it). The binary logs from P's file on are held
  against purge. InnoDB commits go on.

  The InnoDB backup runs (XtraBackup), ending at X after P.

  duckdb_backup_end('<dir>'): copies the binary log files from P's file to
  the current end into <dir>/binlog_segment (with a manifest), refuses when a
  table with a copy changed by DDL, load or unload during the backup, and
  releases the hold.

  At startup, a lake with a marker and a segment is a restored backup: the
  applier replays the segment from P and stops before the first transaction
  that is not in X, then goes on in the restored server's own binary log. X
  is the set a file of the restored server's binary log starts at (its
  Previous_gtids plus gtid_purged); the segment must reach it exactly, or the
  applier stops with an error.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_BACKUP_H_
#define STORAGE_DUCKDB_DUCKDB_BACKUP_H_

#include <string>
#include <utility>
#include <vector>

#include "mysql/components/services/registry.h"
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_registry.h"  // BinlogPos

namespace duckdb_se {

bool register_backup_functions(SERVICE_TYPE(registry) * reg);
void unregister_backup_functions(SERVICE_TYPE(registry) * reg);

/** Statements that create lake.__mysql.backup_cut (at most one row) and bring
    an older one up to date; nullptr ends the list. */
const char *const *backup_cut_sql();

struct BackupCut {
  /** gtid_executed when the copy was taken (for the log only). */
  std::string gtid_set;
  /** P: the copy's applied position. */
  BinlogPos position;
  /** "cut", then "replaying" once a restore has started its replay. */
  std::string state;
  /** While replaying: where the replay ends in the segment. */
  BinlogPos stop;
  /** While replaying: the restored server's binary log to go on with. */
  std::string restart_file;
};

/** Reads the cut marker; *found is false when there is none. */
bool read_backup_cut(Lake::Connection &con, bool *found, BackupCut *cut,
                     std::string *err);

/** The segment directory a restore reads: <lake>/binlog_segment. */
std::string segment_dir();

struct SegmentManifest {
  /** P, where the copy is. */
  BinlogPos start;
  /** The end copied (after X). */
  BinlogPos end;
  /** The files, oldest first, with their copied size. */
  std::vector<std::pair<std::string, unsigned long long>> files;
  /** The source's gtid_purged: with the first file's Previous_gtids, the
      GTIDs executed before the segment (a source started without binary
      logs writes an empty Previous_gtids). */
  std::string purged;
};

/** Reads <dir>/manifest; *found is false when there is none. */
bool read_segment_manifest(const std::string &dir, bool *found,
                           SegmentManifest *manifest, std::string *err);

/**
  The GTIDs executed before the binary log `path`: its Previous_gtids event
  plus gtid_purged (purged GTIDs all come before every file still in the
  index; a server started without any binary log writes an empty
  Previous_gtids and counts what it holds as purged).
*/
bool binlog_gtids_before(const std::string &path, std::string *set,
                         std::string *err);

/**
  The GTIDs executed up to the position `at` of this server's binary log:
  binlog_gtids_before() of its file plus the GTIDs of the transactions that
  start before `at` in it. One line, without the newlines of gtid_executed.
  When `last` is not empty it must be in the set (the position belongs to
  this binary log), else an error.
*/
bool gtids_at_position(const BinlogPos &at, const std::string &last,
                       std::string *set, std::string *err);

/**
  Whether the segment reaches the set `x` exactly. We scan its GTIDs from its
  first file's start: *stop is the first transaction whose GTID is not in x
  (or the segment's end), and the segment matches when its first file's
  Previous_gtids plus every GTID before *stop equal x, and *stop is not
  before `from` (the copy's position: a copy after x would hold
  transactions InnoDB does not have). *why says why not.
*/
bool match_segment(const std::string &dir, const SegmentManifest &manifest,
                   const std::string &x, const BinlogPos &from, bool *matched,
                   BinlogPos *stop, std::string *why, std::string *err);

/** For duckdb_backup_state: the backup begun and not ended, or empty. */
std::string backup_state();

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_BACKUP_H_
