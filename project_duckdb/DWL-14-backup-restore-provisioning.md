# DWL#14: Backup, restore and replica provisioning

Affects: Percona Server 9.7 — Status: Beta steps done, merged into `duckdb-beta` 2026-12-26 (130cfeb7d33): 14a, 14b, 14c, 14d procedure, 14f, 14g-1 to 14g-3; 14e waits for the XtraBackup team; 14h on hold; manual test 53 step 15 not run (now section 2.1 of `tests_to_run/DWL-14-backup-import-test-plan.md`, the bench plan of every procedure, 2026-12-29); `gtid_set` in the export manifest done 2026-12-26 (branch `duckdb-beta-dwl14X`): a server provisioned from an export replicates with `SOURCE_AUTO_POSITION = 1` (MTR `export`, `export_gtid_debug`, hand test 58g) ( design note agreed 2026-12-21; created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

For history tables the DuckDB copy holds the only copy of purged rows, so
it must be backed up with InnoDB, consistently, and a new replica must get
it.

### CURRENT STATE

Before step 14a: copy `repository.duckdb` and its WAL with mysqld
stopped, or with `duckdb_enable = OFF` (the plugin closes and checkpoints
the file), then ON (the applier resumes from the applied position stored
in the file); valid only with the same server's binary logs. No
XtraBackup procedure; a replica built from a backup needs the history too
(it cannot be rebuilt from purged binary logs).

Since step 14a (2026-12-22): a backup with XtraBackup while nothing
commits, with `duckdb_backup_begin()`, and the restore recognized and
checked at the first start (manual: Operations, Backup and restore).

Since 2026-12-26 (merged into `duckdb-beta`): online backup with
XtraBackup and the binary log segment (14b), point-in-time recovery
(14c), a new replica with CLONE as a procedure around the two backup
functions (14d), `duckdb_history_restore` of one table's history from a
backup (14f), `duckdb_export`, `duckdb_history_import` and `duckdb_import`
(14g; manual: Import and export). Since 2026-12-26 the export manifest
records `gtid_set`, the GTIDs before its applied position: a server
provisioned from an export replicates with `SOURCE_AUTO_POSITION = 1`
(As implemented, gtid_set).

## Requirements

1. A hot backup that keeps InnoDB and the copy consistent: the copy's
   applied position must be at or before the InnoDB backup's position, so
   the applier replays the rest after restore.
2. XtraBackup integration (with the XtraBackup team) or a supported
   procedure: for example a plugin function that checkpoints and copies
   the repository file while the applier is paused, at a recorded
   position, called by the backup tool.
3. Restore: point-in-time recovery with binary logs applied to InnoDB and
   to the copy.
4. Replica provisioning: a clone or backup of the source gives the replica
   its copies with the history; documented for CLONE and XtraBackup.
5. Partial restore of one table's history (from a backup's repository file
   into the live one).

6. **Import from files (Parquet, CSV, JSON), added 2026-12-12** (Marco,
   after reviewers' comments on dropping Parquet: files of other systems
   ease adoption and migration). DuckDB's readers are still built
   (`parquet`, `json` extensions); Parquet was dropped only as the
   storage of the copy (DuckLake, 2026-11-25: scans 2-3x slower). The
   DuckLake library itself was removed on 2026-12-17 (Marco): Parquet
   needs only DuckDB's `parquet` extension; reading or writing DuckLake
   catalogs, if wanted, brings DuckLake back at the head of its branch
   for our DuckDB version. Two
   paths, because the copy must equal InnoDB:
   - **history into a history copy, directly**: rows archived elsewhere
     (a data lake, an old warehouse export) loaded as archived rows of a
     `retain_history` table; InnoDB never holds them, so nothing
     diverges. Also the fast path for 20 years of history (today it goes
     through InnoDB and a tagged purge: hours, see windmills_htap). Every
     column checked against the MySQL definition (type, character set,
     DECIMAL scale, ENUM values, primary key unique against the copy's
     rows) and anything that does not fit exactly refused, row counts
     and checksum reported;
   - **live data, through InnoDB**: the files read by DuckDB, the rows
     inserted into InnoDB in large batches, the copy following through
     the binary log. One command drives both steps. Live rows written
     straight into the copy would make LIVE answers differ from InnoDB
     and would be lost at the next refresh or reload from InnoDB: not
     done (open point if wanted).
7. **Export to files, added 2026-12-12**: a copy (live rows, or the full
   history) written to Parquet (or CSV) with DuckDB's `COPY ... TO`, for
   other tools; privileges as for reading the table (FULL scope needs
   `DUCKDB_HISTORY_READER`).
8. **Logical backup and restore, added 2026-12-22** (Marco): tables with
   a copy backed up and restored with a logical tool (mydumper /
   myloader), history included: the archived rows dumped with the live
   ones, and restored into the DuckDB copy, never into InnoDB as live
   rows.

## Dependent Tasks

- DWL#2 (repository file), DWL#4 (applied position), DWL#5 (history).

## High Level Architecture

- Pause point: the applier commits its batch and stops at a position;
  DuckDB checkpoints; the file is copied (or snapshotted); the applier
  resumes. The InnoDB backup must end after that position.
- CLONE: the clone plugin calls the engines in no defined order (DuckDB
  before InnoDB in the spike of 2026-12-23), so the 14b functions go around
  CLONE INSTANCE and the copy is moved separately (14d).

## Low Level Design

### Design note (2026-12-21, for Marco's review)

#### The rule: one cut for InnoDB and the copy

A restored or cloned server starts with InnoDB at a position X (the
binlog position and GTID set of the backup or clone) and **a new binary
log**: the source's binary logs up to X are not there. The applier then
reads only what is committed after the start. So the copy must be at
**exactly X**:

- copy before X: the transactions between its position and X are in
  InnoDB but in no binary log the applier will read; the copy misses
  them, silently (and for history tables, purges in that range archive
  nothing);
- copy after X: the transactions after X are in the copy but not in
  InnoDB; they come back through replication and are applied twice.

Requirement 1 ("the applier replays the rest after restore") works only
if the backup carries the binary log from the copy's position to X. The
design below does exactly that.

Facts checked (2026-12-21):

- XtraBackup records X as the binlog position and GTID set of its
  consistent point (`xtrabackup_binlog_info`, `xtrabackup_gtid_info`).
  It does not know `repository.duckdb`. **To verify** (test, step 14a):
  whether it copies `duckdb_data/` as an unknown database directory, in
  which case the copy of a live file would be useless and must be
  excluded. (Answered: it does not copy it, see "As implemented: step
  14a".)
- CLONE calls every storage engine plugin that implements
  `handlerton::clone_interface` (`plugin/clone/src/clone_hton.cc`,
  `plugin_foreach` over `MYSQL_STORAGE_ENGINE_PLUGIN`); `duckdb` is one.
  A native CLONE of the copy is possible in principle; the order of the
  engines and where InnoDB's consistent point falls in the protocol are
  **to investigate** (step 14d).
- At startup, an applied position after the end of the binary log is
  taken today as a `RESET BINARY LOGS` (`BinlogReader::repoint`): a
  warning, positions of the old log cleared. A restore must be told
  apart from it, or a restored copy is reported (or treated) as behind.
  (Since 2026-12-23 a binary log the copies do not follow stops the
  applier, MTR `applier_foreign_binlog`; see "Result 14d".)

#### Steps

**14a. A quiesced backup, documented and tested (no new code, or very
little).** On a replica, or a source whose writes are stopped: stop the
SQL thread, wait until the applier has applied everything
(`duckdb_applied_position` equals the end of the binary log), take the
InnoDB backup, copy the lake with the engine OFF, start again. The cut is
exact because nothing commits meanwhile. Restore and check with
`duckdb_check_copy` and the archived row counts. This answers the open
facts above (XtraBackup and `duckdb_data/`, the startup after a restore)
and is a supported procedure for beta users at once.

**14b. Hot backup of a running source, with the binlog segment.** Two
plugin functions around the InnoDB backup:

1. `duckdb_backup_begin('<dir>')`: the applier commits its batch and
   pauses at P; DuckDB checkpoints; the file is copied to `<dir>` (the
   applier paused, so the file does not change; queries go on); the
   applier resumes. P is written next to the copy. The pause lasts the
   time of the file copy.
2. The InnoDB backup runs (XtraBackup), ending at X after P.
3. `duckdb_backup_end('<dir>', '<X>')`: the binary log from P to X
   (the files that span it) is copied to `<dir>`, with X.

At restore, the plugin finds the backup's marker in the lake directory:
it applies the segment from P to X (the reader pointed at those files),
checks that the copy's GTID set equals InnoDB's `gtid_executed` at X,
then starts on the new server's own binary log from its beginning, and
removes the marker. A missing or short segment, or a GTID mismatch,
refuses to start the applier with a clear error (never a silent gap).

Alternative, simpler but worse: the applier paused for the whole InnoDB
backup, then applied up to exactly X and the file copied. No segment and
no restore logic, but the copy is stale for the whole backup (hours on a
large server) and every offloaded query waits or falls back meanwhile.

**14c. Restore and point-in-time recovery.** `mysqlbinlog | mysql` on the
restored server writes the replayed transactions to its own binary log,
so the applier follows them like any other; tested with history tables
and tagged purges (the tag must survive the replay).
Done 2026-12-23, no code needed: after a 14b restore, `mysqlbinlog
--exclude-gtids=<the wrong transaction> | mysql` brought the restored
server to the source's state just before an untagged DELETE of 478 rows:
LIVE 1089, FULL 1111, PURGED 22, the same `gtid_executed` (tagged GTIDs
included), copy identical. `mysqlbinlog` keeps the tag, so the replayed
purges archive. Manual test 55; manual, Backup and restore,
"Point-in-time recovery". No MTR test: one MTR server cannot put InnoDB
back to an earlier point.

**14d. CLONE.** Investigate the clone protocol; if InnoDB's consistent
point can be reached from our `clone_begin` / `clone_end`, implement the
interface with the same segment as 14b. Otherwise a documented
procedure: CLONE, then the copy from a 14b backup of the donor.
Done 2026-12-23 as the procedure (the spike showed the interface cannot
work): see "Result 14d" below and the manual, Backup and restore, "New
replica with CLONE".

**14e. XtraBackup integration.** With the XtraBackup team: XtraBackup
calls the two functions of 14b itself (and copies and restores the lake
directory), so a user runs one command.

**14f. Partial restore of one table's history** (requirement 5): from a
backup's file, attached read only, into the live copy, with the same
checks as `adopt_history_from`.
Design agreed with Marco on 2026-12-23: `duckdb_history_restore(table,
file [, options])`; the backup is read from `duckdb_restore_path` (a
backup volume mounted read-only, not copied: backups are large; DuckDB
refuses a symbolic link out of the allowed directories, tested with
2.0.1); default "add missing rows, report different ones", `replace`
as an option; undo included; local or replicated as an option
(replicated: the request goes through the binary log, each server reads
the same file from its own mount, counts compared, a missing file stops
the applier). Order: local, undo, replicated.
Local restore done 2026-12-23: rows matched on primary key and
`__archived_at`; missing added, present left, different reported (first
10 in SHOW WARNINGS) or replaced, rows pending an undoable delete left to
`duckdb_history_undo`; structure checked with `column_defs` and the
primary key of both registries (stricter than `adopt_history_from`:
collation and nullability too), so the hidden `__w_` / `__n_` columns are
copied as they are; options `mode`, `archived_from` / `archived_to` (UTC),
`source_table`; `duckdb_history_check_only` counts; one DuckDB
transaction under the apply mutex, recorded as `KIND = 'RESTORE'`
MTR `history_restore`.
Undo done 2026-12-23: on a table with `history_undo_days` (and the
session's `duckdb_history_undo` ON) the restore keeps `undo_<id>` with the
keys of the rows it added (`added`) and the before-image of the rows it
replaced (`replaced`); `duckdb_history_undo` deletes the added rows and
puts the replaced values back, newest first like the other requests;
`duckdb_history_undo_purge` or the end of the window drops the undo table
and the restored rows stay. MTR `history_restore`.
Replicated mode done 2026-12-23: option `"replicate": true`, run on the
source (binary log, `sql_log_bin`, not read only, as the other replicated
requests). The source waits for its applier to reach the binary log end,
counts its copy against the backup under the apply mutex (a structure
difference is refused there), then writes a `KIND = 'RESTORE'` row to
`__duckdb.history_requests` with the file, the options, the resolved
source table and its four counts as JSON in `sets_sql` (no new columns).
Every applier, the source's included, restores from its own
`duckdb_restore_path` in one DuckDB transaction with its applied position
after checking it finds the source's counts; different counts, structure
or no history copy: recorded as `failed:` and the applier goes on; the
file missing or not readable: the applier stops (the restore must be
applied in binary log order) until the file is there and `duckdb_enable`
is turned OFF and ON. MTR `history_restore_rpl`. Hand test 56 run
2026-12-23 (source and replica under a write load, each with its own
restore path): pass. 14f done.

**14g. Import and export** (requirements 6 and 7). Design agreed with
Marco 2026-12-24:

- files only under a new read-only variable `duckdb_files_path` (added to
  DuckDB's allowed directories, apart from the datadir, the repository and
  the spill directory), plus the `FILE` privilege, as `INTO OUTFILE`;
- a batch is the set of tables exported or imported together (not a
  script): an export reads every table in one DuckDB transaction at one
  applied position, one file per table plus `manifest.json` (applied
  position, per table rows, SHA-256, columns with MySQL types); an import
  reads that manifest;
- formats Parquet (default), CSV, JSON; scope LIVE or FULL; under FULL the
  archive time is the column `__archived_at` (UTC);
- import: live rows through InnoDB (the applier follows) in chunks of
  10,000 rows, each its own transaction, with a `"skip": n` option to
  resume; archived rows straight into the history copy with the rules of
  14f (overlap, check only, undo, replicated option);
- a table without a copy may be part of an import batch that holds a table
  with a copy; an export refuses it (InnoDB and the copies have no common
  point while writes go on).

Steps: 14g-1 `duckdb_files_path` and `duckdb_export`; 14g-2 history
import; 14g-3 live import.

14g-1 done 2026-12-24: `duckdb_export('{"dir", "tables", "format",
"scope"}')` waits for the applier at the binary log end, reads the tables
in one transaction begun under the apply mutex, writes with DuckDB's COPY,
reads each file back to check its row count, and removes the directory on
an error. TIMESTAMP in UTC, TIME as MySQL's text (DuckDB's TIME holds one
day), CSV NULL unquoted and empty string `""` (read back with
`allow_quoted_nulls = false`), rows pending an undoable delete left out.
MTR `export`; manual page Import and export.

14g-2 done 2026-12-24: `duckdb_history_import('{"dir", "tables", "mode",
"archived_from", "archived_to", "replicate"}')` reads a batch (manifest,
Parquet / CSV / JSON files) under `duckdb_files_path` and puts its archived
rows into the history copies with the restore's rules (missing added,
present left, different reported or replaced, pending left, check only,
undo, KIND `IMPORT`). Each file is staged in a DuckDB temporary table that
converts every value and checks it against its MySQL column (DECIMAL and
integers exact, FLOAT / DOUBLE finite and in (M,D), YEAR, BIT, TIME up to
838 hours, DATE / DATETIME / TIMESTAMP ranges in UTC and fractional digits,
ENUM / SET values, JSON valid, CHAR trailing spaces, string length and
character set conversion through MySQL's code, bytes, NOT NULL), computes
the hidden weight and ENUM / SET columns, and finds duplicates of primary
key and archive time; JSON values are normalized with MySQL's code. One bad
value, a duplicate, or a file whose sha256 / rows differ from the manifest
refuses the batch (first 10 rows per table in SHOW WARNINGS). Live rows of
the files are counted, not imported (14g-3). Locally one DuckDB
transaction for the batch; replicated, one request per table (one request
row per binary log transaction, for exactly-once after a crash), each
server staging the same file from its own `duckdb_files_path` and checking
the source's counts; a missing file stops the applier. Refused: generated
and geometry columns, a copy structure older than the table. Limits: the
distinct JSON values of a file are held in memory while normalized; a
replicated batch is not atomic across tables. MTR `history_import`,
`history_import_rpl`; manual pages Import and export, Functions. Hand test
57 (replicated import under a write load, source and replica) passed on
2026-12-25.

14g-3 plan, agreed with Marco 2026-12-25: `duckdb_import('{"dir", "tables",
"mode", "skip", "chunk_rows"}')` puts the live rows of a batch into InnoDB;
the binlog applier brings them to the copies and replication to the
replicas (no replicated mode).

- Every file of the batch is staged and checked first, as in 14g-2 (every
  value against its MySQL column, sha256, rows, columns): one bad value and
  nothing is written. The staging takes the columns from the table
  definition; the copy is optional (tables without a copy are allowed).
- Rows go in manifest (or `"tables"`) order and file order, in chunks of
  `chunk_rows` (default 10,000), each one InnoDB transaction of multi-row
  INSERTs run by an internal session with the caller's security context
  and active roles. That session is not marked internal, so `read_only`,
  `super_read_only` and the privileges apply as for the caller; it takes
  the caller's `sql_log_bin` and `foreign_key_checks` (with `sql_log_bin =
  0` only tables without a copy can be imported: a copy follows the binary
  log, the guard refuses such writes, and the import refuses them before
  staging), and runs with
  `STRICT_ALL_TABLES`, `NO_AUTO_VALUE_ON_ZERO` and `time_zone = '+00:00'`.
  LOAD DATA was considered and set aside (server-side file, its own
  conversion rules): to DWL#26 if a measurement asks for speed.
- Values are written as exact literals generated in DuckDB (strings as
  `_utf8mb4 X'..'`, bytes as `X'..'`, DECIMAL and integers as text, FLOAT and
  DOUBLE as their shortest round-trip text, temporal as text with TIMESTAMP
  in UTC, ENUM and SET by value, BIT as an integer, JSON as text).
- `"mode"`: `"insert"` (default; a duplicate key fails its chunk),
  `"missing"` (rows whose key exists skipped and counted; a clash on a
  secondary unique key too), `"replace"` (existing rows get the file's
  values: a plain update, also on a history table).
- Committed chunks stay. An error or a KILL between chunks stops the
  import with what was committed and how to resume (`"skip": {"db.t":
  n}`); progress at info level.
- Rows with an archive time are counted, not imported (they go through
  `duckdb_history_import`: two functions, not one). Generated columns are
  left out of the INSERT (InnoDB computes them; the file's values are
  ignored, with a note). Columns of the table missing from the file are
  refused (every one in SHOW WARNINGS); extra columns are refused.
- Privileges: `FILE`, plus what MySQL checks for the caller (`INSERT`;
  `UPDATE` too with modes missing and replace, which run INSERT ... ON
  DUPLICATE KEY UPDATE: INSERT IGNORE was set aside because it also turns
  foreign key errors into warnings). Triggers fire. A caller's
  `gtid_next` must be AUTOMATIC (each chunk has its own GTID). The empty
  ENUM value is refused (strict mode cannot write it).

Steps: (1) staging from the table definition, shared with 14g-2; (2) the
session runner; (3) `duckdb_import`; (4) MTR `live_import` and
`live_import_rpl`; (5) docs, then hand test 58 (an empty server provisioned
from a FULL export: history import, then live import, under a write load).

14g-3 done 2026-12-25 (steps 1-5; hand test 58 passed the same day): `duckdb_import`
in `duckdb_live_import.cc`, the staging shared with the history import
(`ImportOptions::live`: columns from the table definition, no copy
needed), `ClientSession` in `duckdb_session` (a server session with the
caller's security context, not marked internal; closing it rolls back an
open transaction). The literal of each value is built in DuckDB, so the
INSERT text never goes through a C++ conversion. A bug found while
testing and fixed in the shared staging: the first branch of the CASE that
names a row's problem matched every live row, so the value checks were
skipped for live rows (harmless for the history import, which does not
import them; the empty ENUM value reached InnoDB in the live import); the
history import now also refuses a batch whose live rows have a bad value.
With `sql_log_bin = 0` a table with a copy is refused before staging (the
guard would refuse its first chunk). MTR `live_import`, `live_import_rpl`
(101 tests); manual pages Import and export (live import, provisioning),
Functions, Privileges. LOAD DATA set aside: DWL#26 item 5.
Hand test 58 (a new server provisioned from a FULL export of a source
under a write load: history import, live import killed and resumed, then
replication from the manifest's applied position with file and position)
gave both servers equal row for row, `__archived_at` included. Bug fixed
first, found by it: a KILL while DuckDB ran a task returned DuckDB's
`INTERRUPT Error: Interrupted!`; the loadable functions now write it as
`interrupted` (`udf_error_text`, the rest of the message kept). Not in
`Lake::Connection::run_task`: the offload needs DuckDB's text there to
raise MySQL's timeout and interrupt errors. Open points for
Marco: the manifest records only the last applied GTID, so a replica made
from an export starts with file and position, not `SOURCE_AUTO_POSITION`
(the GTID set at the applied position would allow it); the history import
refuses a batch with a table without history, so a FULL export of mixed
tables is imported with `"tables"`.

Bug fixed before the merge (2026-12-26, found by MTR crash_load in the full
suite): the check of 14d that refuses a binary log the copies do not follow
(`foreign_position()`, the last applied GTID against `gtid_executed`) ran
as soon as the binary log was open. The server completes `gtid_executed`
from the binary logs only later in its start (`init_gtid_sets()`), so after
a crash, on a slow start, our own binary log could be taken for a foreign
one and the applier stopped, with advice to reload the copies. The reader
now starts once the server is operating (`SERVER_OPERATING`, the same test
as before internal statements).

**14h. Logical backup and restore of history tables (requirement 8,
mydumper / myloader), added 2026-12-22.** After 14b, built on 14g's
export and history import. To design:

- dump: archived rows are read only under FULL scope (the dump user needs
  `DUCKDB_HISTORY_READER`, the session `duckdb_history_scope = FULL`;
  mydumper sets session variables from its configuration file); whether
  `__archived_at` is visible (an open question of the design doc) or the
  archived rows go to separate files;
- consistency: FULL reads run in DuckDB, outside InnoDB's snapshot; the
  dump is consistent only if the copy is at mydumper's snapshot (writes
  stopped, or a wait for the applier at the snapshot's GTID set);
- restore: live rows through InnoDB (the applier follows), archived rows
  into the copy with their `__archived_at` (14g's history import, with
  its checks); myloader alone would insert archived rows into InnoDB as
  live rows: refused or documented as wrong;
- classic tables need nothing: their copy is reloaded from InnoDB.

Direction (Marco, 2026-12-23): mydumper and myloader themselves export
the archived rows from DuckDB and load them back into DuckDB. Proposal
for the mydumper maintainers in `DWL-14h-mydumper-proposal.md`: plugin
functions called by mydumper around its snapshot (option A), or mydumper
embedding DuckDB and exchanging DuckDB files (option B; the live
repository cannot be opened by another process, checked with DuckDB
2.0.1). Marco discusses it with the maintainers before we build.

#### Decisions (Marco, 2026-12-21)

1. Hot backup: the binlog segment (14b).
2. CLONE: implement the interface if the protocol allows it (14d).
3. Start with 14a.

### As implemented: step 14a (2026-12-22)

14a needed code after all: the "copy with the engine OFF" of the design
note gives a copy whose applied position names the old binary log, which a
restored server does not have (the start sees a reset or a gap). Agreed
with Marco on 2026-12-21: a function that records the cut, and the rule
"marker plus exact GTID equality" at start.

Facts checked with XtraBackup 9.7.2-3 on Percona Server 9.7.4 (debug
build): XtraBackup backs it up and does **not** copy `duckdb_data/`; it
runs `FLUSH BINARY LOGS` and copies only the new last binary log (258
bytes: header and a Previous_gtids event equal to the backup's GTID set);
`xtrabackup_binlog_info` holds that set.

- `duckdb_backup_begin('<dir>')` (`duckdb_backup.cc`, loadable function
  registered with the others): refused in a transaction, without
  `BACKUP_ADMIN` and `FILE`, without the binary log, with the repository
  closed, for a relative or missing directory, outside `secure_file_priv`
  (own message when it is NULL), when `<dir>/repository.duckdb` exists.
  It reads the end of the binary log and `gtid_executed`, waits up to 60 s
  for the applier (`wait_applied`), then under `apply_mutex`: checks that
  nothing committed, writes `lake.__mysql.backup_cut` (id, gtid_set,
  binlog_file, binlog_pos of the applied position, created_at) in its own
  DuckDB transaction, `CHECKPOINT lake` (the WAL must be empty), copies the
  file to `<dir>/repository.duckdb.tmp`, syncs it, renames it, and checks
  `gtid_executed` again (a commit meanwhile removes the copy and refuses).
  Offloaded queries go on; the applier waits for the copy.
- `BinlogReader::restore_position` (`duckdb_binlog_reader.cc`, at the
  start of `loop()`, before the reset and gap checks): applies only when
  the cut marker exists, its position equals the applied position, and
  the applied position is not in the binary log (file not in the index, or
  after the end). It takes the newest binary log file that starts at the
  cut: a helper (since 14b `binlog_gtids_before()` and `match_segment()`
  in `duckdb_backup.cc`) compares Previous_gtids plus `gtid_purged`
  with the cut's set, as `Gtid_set`s. Then, in one DuckDB transaction under
  `apply_mutex`: the applied position becomes `<file>:0`, the marker is
  deleted, every `load_binlog_file` / `load_binlog_pos` is cleared; and the
  registry forgets the old log positions. Info line "restored backup ...
  which is where <file> starts". No such file: the applier stops with
  "no binary log starts at that set" (never a silent start).
- Why `gtid_purged`: found by MTR `backup_restore`. A server started with
  no binary log at all (a restore without the binary log file) writes an
  empty Previous_gtids event and counts the GTIDs it holds as purged.
  Purged GTIDs all come before every file still in the index, so the GTIDs
  executed before a file are exactly its Previous_gtids plus `gtid_purged`.
- Bug fixed on the way: reading Previous_gtids with `Binlog_file_reader`
  needs the format description event recorded first, otherwise the
  checksum is decoded as data (debug assertion in `Gtid_set`).
- On the original server the marker stays until the next backup replaces
  it: its applied position is still in that server's binary log, so the
  rule does not apply there.

Tests: MTR `backup_restore` (refusals; restore simulated by removing the
binary logs and putting the copy back: start at the new `binlog.000001`,
archived rows kept, `duckdb_check_copy` identical, new writes and a tagged
purge applied; a copy behind InnoDB stops the applier). Manual test plan
section 53 with real XtraBackup (results log 2026-12-22). Docs: manual
`operations/backup.md` (new), `reference/functions.md`,
`reference/privileges.md`, `architecture/storage.md`, `config/lake.md`,
`operations/limitations.md`, `about/comparison.md`; design doc section
"History retention" and the readiness table.

### Design note 14b: hot backup with the binary log segment (2026-12-22, for Marco's review)

#### Facts checked

- XtraBackup 9.7 gets its consistent point X by `FLUSH NO_WRITE_TO_BINLOG
  BINARY LOGS` then one read of `performance_schema.log_status` (binary
  log file and position, `gtid_executed`, InnoDB LSN together) (pxb-docs
  9.7, "How Percona XtraBackup works"). With `binlog_order_commits = ON`
  (required by the plugin) X is a prefix of the binary log: every
  transaction before X in the binary log is in the backup, none after.
- `--lock-ddl=ON` (default) blocks DDL from the start of the backup to the
  end; `--lock-ddl=REDUCED` allows DDL during the copy. DML never blocked.
- The reader can already hold binary logs against purge with a registered
  `Log_info` (`protect_binlog`); a backup can hold its own the same way.
- A restored server (14a test) gets a new server UUID and writes new
  binary logs after the file XtraBackup copied; names can collide with
  the source's (the source's `binlog.000003` and the copied
  `binlog.000003` are different files).

#### Flow

1. `duckdb_backup_begin('<dir>')`: as in 14a but without the "nothing
   commits" check. Under `apply_mutex`: the cut marker gets the applied
   position P and kind `online`; `CHECKPOINT`; copy, sync, rename. The
   binary log file of P and every later one are held against purge until
   step 3 (a second registered `Log_info`). The applier waits for the
   copy (as in 14a); InnoDB commits go on.
2. XtraBackup runs, as usual (X after P).
3. `duckdb_backup_end('<dir>')`, right after XtraBackup: copies the binary
   log files from P's file to the active one (the active one up to its
   committed end, which is after X) into `<dir>/binlog_segment/`, synced,
   with a manifest (file names, sizes, end position, checksum), and
   releases the hold. The result names the range and the size.

At restore the user copies `<dir>` into the lake directory (`rsync -av`):
`repository.duckdb` and `binlog_segment/`.

4. At the first start (extends 14a's `restore_position`): the marker is
   `online` and the applied position P is not in the binary log.
   - X is read from the restored server, not given by the user: the
     oldest file of its binary log index starts at X (its Previous_gtids
     plus `gtid_purged`, as in 14a). Not "gtid_executed now": a restored
     server that kept the source's `server_uuid` gives its new
     transactions the same GTIDs as the source's later ones.
   - The applier reads the segment from P, through the normal event path
     (same batches, purges archived, applied position in the same DuckDB
     transaction), and stops before the first transaction whose GTID is
     not in X.
   - Exactness check: Previous_gtids of the segment's first file plus
     every GTID of the segment up to the stop must equal X. A short
     segment (X beyond its end), a missing one, or a mismatch: the applier
     stops with an error, never starts silently.
   - Then, in one DuckDB transaction: the applied position moves to the
     restored server's file that starts at X (14a rule), the marker is
     removed, old load positions cleared; the segment directory can be
     deleted (we log it, we do not delete it).
   - Crash during the replay: positions inside the segment get their own
     name space (for example `binlog_segment/binlog.000042` in
     `applied_position`, never compared with the restored server's
     files); the marker stays until the end, so a restart resumes the
     replay.
5. A quiesced backup (14a) is the same flow with an empty replay: begin
   and end both run, the segment holds no transaction after P.

#### Proposals and choices for Marco

1. **One flow, both functions always.** `duckdb_backup_begin` no longer
   refuses commits; `duckdb_backup_end` is always run after XtraBackup.
   Simpler than two modes. Risk: an end forgotten on a busy server is
   found only at restore ("the backup was taken while writes ran and has
   no binary log segment"). Mitigation: a status variable shows a backup
   begun and not ended (and the binlog hold), the next begin warns.
   Alternative: keep 14a's refusal unless `duckdb_backup_begin('<dir>',
   'ONLINE')`.
2. **DDL in the segment.** A refresh during the replay would read InnoDB
   at X while the segment is still before X: the existing load-position
   logic compares positions of one binary log, not of two. First version:
   `duckdb_backup_end` scans the segment and refuses when it holds DDL on
   a table with a copy ("take the backup again with --lock-ddl=ON"); with
   the default `--lock-ddl=ON` only the short window between begin and
   XtraBackup's lock can hold one. Supporting it is a later step.
3. **The applier paused during the file copy** (minutes for a large
   file: the copy lags meanwhile, InnoDB does not). Option to measure:
   DuckDB writes the main file only at checkpoints (commits go to the
   WAL; large appends write to free blocks not yet referenced), so a copy
   taken right after a `CHECKPOINT` with automatic checkpoints held off
   (`checkpoint_threshold` raised for the copy) may not need the pause.
   To verify in DuckDB's code and by test before relying on it; first
   version keeps the pause.
4. **Segment size.** All binary log events for the time of the
   XtraBackup run, not only the copied tables'. Filtering at `end` (only
   events of tables with a copy) is a later optimization.
5. **Binary log encryption** (`binlog_encryption = ON`): the copied files
   are encrypted; reading them at restore needs the source's keyring. To
   verify (DWL#19).

#### Decisions (Marco, 2026-12-22)

1. One flow: `duckdb_backup_begin` and `duckdb_backup_end` always run
   both; begin no longer refuses commits.
2. DDL on a table with a copy inside the segment: `duckdb_backup_end`
   refuses.
3. The applier stays paused for the file copy (the copy without the pause
   stays an option to measure).

#### As implemented (2026-12-22)

Changes from the flow above, agreed before the code ("ok go ahead"):

- **The marker lives only in the copy.** `duckdb_backup_begin` writes the
  cut marker, checkpoints, copies the file, then deletes the marker from
  the live repository: a marker in the server's own repository would make
  its next start look like a restore. The marker has a state: `cut`, then
  `replaying` (with the replay's end and the restart file), written before
  the first transaction is replayed. A restart during the replay resumes
  from the applied position, within the segment, by that state: this is the
  separate name space of step 4 (positions in the segment are never
  compared with the restored server's files of the same names).
- **No segment is always an error.** 14a resumed by file name when the
  copy's position was still in the server's binary log; a restored server
  numbers its files again, so a file of the same name is another file. A
  marker without `binlog_segment/` stops the applier.
- **The source's `gtid_purged` is in the manifest.** A source started
  without binary logs writes an empty Previous_gtids; the segment's
  starting set is the first file's Previous_gtids plus that `gtid_purged`
  (found by MTR: the online restore failed without it).
- **The restore rule** takes the oldest file of the restored server's
  index whose starting set (Previous_gtids plus `gtid_purged`) the segment
  reaches exactly, replays up to the first GTID not in that set, and goes
  on at that file, position 0. The exactness check of step 4 is this
  match.
- **`duckdb_backup_end` checks the registry** (a fingerprint of every
  copy: load position, flags, primary key, weights, undo days) besides
  scanning the segment for DDL: a load, unload or drop during the backup
  is refused too. It waits for the applier to reach the current end first,
  since the registry shows a change only once the applier read it.
- **Hold**: a registered `Log_info` on P's file from begin to end; a
  pending backup is in memory only (`duckdb_backup_state`), so a restart
  of mysqld ends it (the end then refuses: take it again).
- **Begin refuses during a refresh** (`refreshing` or `refresh_pending`):
  the refresh would run at restore against InnoDB at X while the replay is
  still before X.
- `wait_applied` never reports "reached" during the replay; reader state
  code 8 `restoring backup`.
- Debug point `duckdb_restore_x_from_file` (MTR): the restore takes X from
  `<lake>/debug_restore_x`, to test a point inside the segment.

Tests: MTR `backup_restore` (refusals, quiesced and online backup with a
tagged purge, a segment that ends before X, a missing segment, DDL during
the backup) and `backup_restore_debug` (X inside the segment; mysqld
killed during the replay, resumed). By hand: manual test plan section 53
(XtraBackup under a write load, sysbench-tpcc with history): steps 1-12
run 2026-12-23, pass; step 15 (sysbench-tpcc) not run yet.

### Design note 14d: CLONE (2026-12-23, proposal)

#### Facts (9.7 tree)

- The clone plugin calls every storage engine plugin whose handlerton
  fills `clone_interface` (`plugin/clone/src/clone_hton.cc`:
  `plugin_foreach` over `MYSQL_STORAGE_ENGINE_PLUGIN`). Our `duckdb`
  plugin has a handlerton, so it can take part without any server change.
- The engines run one after another, per task: `hton_clone_copy` calls
  each engine's `clone_copy` in the locator order, and InnoDB's returns
  only when its whole copy is done (file, page and redo stages). The
  order is the `plugin_foreach` order: built-in InnoDB first, then
  dynamic plugins such as ours (**to verify by test**).
- InnoDB fixes its point X inside its own copy, at the end of the page
  copy (`Clone_Snapshot::synchronize_binlog_gtid`: waits for the binary
  log prepared transactions, writes the binary log position into the
  trx sys page). The recipient's `gtid_executed` is InnoDB's GTID table
  at X. The clone plugin does not copy binary logs (PS 9.7 docs), so the
  recipient starts a new binary log with every GTID up to X as purged,
  which is the same starting state as a restored XtraBackup backup.
- Concurrent DDL is allowed by default (`clone_block_ddl = OFF`).
- On the recipient, a donor's locator is matched to an engine by its
  `legacy_db_type`. Ours is dynamic (`DB_TYPE_UNKNOWN`, then the first
  free slot), so donor and recipient must load their engine plugins in
  the same order. A mismatch makes the clone fail
  (`hton->db_type != db_type`, or an engine without clone callbacks);
  it never writes our data into another engine.
- Concurrent clone (`clone_max_concurrency` > 1) begins extra tasks in
  every engine with `HA_CLONE_MODE_ADD_TASK`, and restarts after a
  network error with `HA_CLONE_MODE_RESTART`. Debug builds assert that
  each engine declares `HA_CLONE_MULTI_TASK` / `HA_CLONE_RESTART` for
  these.
- An in-place clone (remote clone into the recipient's own data
  directory) writes InnoDB's new files with a `.#clone` suffix and swaps
  them at the restart (`#clone/#status_*` files). A local clone (`CLONE
  LOCAL DATA DIRECTORY = '<dir>'`) writes into a new directory.

#### Proposed flow

The 14b flow, run by the clone plugin: our `clone_begin` is
`duckdb_backup_begin`, our `clone_copy` is `duckdb_backup_end` plus
sending the files, and the restore is unchanged.

1. **Donor, `clone_begin`** (main task, before InnoDB copies anything):
   as in `duckdb_backup_begin`, the copy of the repository with the cut
   marker at the applied position P, but into a local snapshot file
   `<lake>/clone_snapshot.duckdb`, and the hold on the binary logs from
   P. Extra tasks (`ADD_TASK`) get a task id that does nothing.
2. **Donor, `clone_copy`** (main task, after InnoDB's copy, so after X):
   as in `duckdb_backup_end`: wait for the applier to reach the current
   end E, the registry fingerprint and DDL checks (a refusal fails the
   CLONE: "set clone_block_ddl = ON"), then send the snapshot file and
   the binary log files P..E through the callback (`file_cbk`, in chunks
   with a descriptor: file name, offset, length), and the manifest last.
   Extra tasks return at once.
3. **Donor, `clone_end`**: release the hold, remove the snapshot file
   (also on error).
4. **Recipient, `clone_apply_begin` / `clone_apply`**: write the
   received files into a staging directory `<lake>/#clone/`: the
   repository, `binlog_segment/` with its manifest. For a local clone,
   `<dir>/duckdb_data/` directly (no staging: nothing runs there).
5. **Recipient, `clone_apply_end`**: with no error, sync and write
   `#clone/complete`; with an error, remove `#clone/`.
6. **Recipient, restart** (the clone restarts it): at plugin init,
   before the repository opens, a complete `#clone/` replaces the lake:
   the old `repository.duckdb` (and WAL) moves to
   `#clone_old/`, the new repository and `binlog_segment/` take their
   place. Then the 14b restore runs unchanged: the applier replays the
   segment up to X (found by GTID sets in the new binary log) and goes
   on. A segment that does not match (for example InnoDB rolled the
   clone back while our part had completed) stops the applier with the
   14b error, and the old repository is still in `#clone_old/`.
   `#clone_old/` is removed once the replay has succeeded.

The proof of exactness is the 14b one: the copy is at P ≤ X, the
segment reaches E ≥ X, and the restore checks the match by GTID sets.
If an assumption above is wrong (the order of the engines, for
example), the restore fails with an error; it is never silently wrong.

#### Proposals and choices for Marco

1. **Snapshot file on the donor (proposed)** versus **holding the
   applier for the whole clone**. The snapshot needs free space equal to
   the lake on the donor for the duration of the clone; the copy keeps
   up meanwhile. Holding the applier from `clone_begin` until our file
   is sent needs no space, but the copy lags for the whole InnoDB clone
   (minutes to hours on large servers), and the binary logs pile up
   either way. A variable could choose between them later.
2. **DDL during the clone**: refused at `clone_copy`, so the whole CLONE
   fails, as for 14b. The user sets `clone_block_ddl = ON` (we
   document it and say so in the error). Alternative: check
   `clone_block_ddl` at `clone_begin` and refuse early when history
   tables exist.
3. **Restart after a network error** (`HA_CLONE_RESTART`): first
   version sends our part again from the start (our part is small next
   to InnoDB's, and it is sent last). Declared, so debug builds do not
   assert.
4. **Recipient without the plugin**: the clone plugin refuses when the
   donor's plugins are not all on the recipient
   (`ER_CLONE_PLUGIN_MATCH`), so nothing to do.
5. **Local clone with `duckdb_data_path`**: the copy goes to
   `<dir>/duckdb_data/`; a server started there with another
   `duckdb_data_path` does not find it. Documented (move the directory,
   or set the variable).

#### Spike result (2026-12-23): the order assumption is wrong

A minimal `clone_interface` in the plugin (logging each call, sending one
buffer; patch kept outside the tree, source reverted), `CLONE LOCAL` of a
throwaway with a history table under writes:

- The protocol works for us: our locator joined the clone, one buffer
  went from `clone_copy` to the recipient's `clone_apply` and was written
  into the cloned directory. Two rules learned: the engine sets
  `cbk->set_hton()` before sending (else a crash in the clone plugin), and
  a buffer must be O_DIRECT aligned unless the engine calls
  `set_os_buffer_cache()` (debug assertion).
- **Our calls all ran before InnoDB's copy**: our `clone_begin`, then
  InnoDB's; our `clone_copy` and the recipient's apply, then InnoDB's
  FILE, PAGE and REDO copy (X is fixed at the end of PAGE COPY); our
  `clone_end` last. The engines are iterated through
  `plugin_hash[MYSQL_STORAGE_ENGINE_PLUGIN]`, an unordered map: the order
  is not defined by the server and cannot be chosen by a plugin.
- So the flow above cannot work: at our `clone_copy` X does not exist
  yet, the segment would end before it, and there is no data channel
  after InnoDB's copy (`clone_end` and `clone_apply_end` carry no data).
  Making it work needs either a defined order (a server change) or
  copying InnoDB from inside our callback (not acceptable).

The decisions below were taken before the spike; they apply to the
native flow, which is set aside. See "Proposal after the spike".

#### Decisions (Marco, 2026-12-23)

1. Both ways of holding the donor's copy, chosen by a variable
   (proposed name `duckdb_clone_copy_mode`): `SNAPSHOT`, a local
   snapshot file on the donor at `clone_begin` (needs free space equal
   to the lake, the copy keeps up), or `DIRECT`, the applier held from
   `clone_begin` and the live file sent straight to the recipient at
   `clone_copy` (no space, the copy lags for the whole InnoDB clone).
   The recipient cannot receive anything earlier: the clone protocol
   gives us a channel only in `clone_copy`, after InnoDB's copy.
2. DDL during the clone refused at `clone_copy` (the CLONE fails; the
   error says to set `clone_block_ddl = ON`).
3. Restart after a network error resumes where it stopped, not from the
   start. The protocol supports it (InnoDB does it:
   `Clone_Handle::restart_apply` builds the recipient's locator with its
   progress, the donor's `clone_begin(RESTART)` finds the running clone
   and `restart_copy` goes on). Our locator carries the file and the
   bytes received and synced; the donor keeps the snapshot (or the
   held applier) and the binary log hold until `clone_end`, so the
   bytes not yet sent are unchanged.
4. Local clone with `duckdb_data_path`: documented.

#### Proposal after the spike (agreed 2026-12-23, see Result 14d)

**CLONE with the 14b functions around it**, no clone interface:

1. Donor: `SELECT duckdb_backup_begin('<dir>')`.
2. Recipient: `CLONE INSTANCE FROM ...` (the recipient restarts).
3. Donor: `SELECT duckdb_backup_end('<dir>')` (the segment reaches past
   the clone's X).
4. Recipient: stop mysqld, `rsync -av <donor>:<dir>/` into its lake
   directory (replacing what is there), start: the 14b restore replays the
   segment up to X and goes on.

It uses only code that exists and is tested, the same proof of
exactness, and works for local and remote clones. The cost: the
repository goes through a separate copy (rsync) instead of the clone
connection, and a second restart of the recipient. To check: what the
recipient's old lake does at the restart after the clone, before step 4
(its applied position names binary logs the clone removed or replaced;
the applier must stop, not resume in a file of the same name). If it
does not, the plugin refuses to start the applier on a lake whose
binary log is gone (to design), or the procedure starts the recipient
with `duckdb_enable = OFF` until step 4.

Later, a native CLONE is possible only if the server gives a defined
engine order or a call after InnoDB's copy: a request to the server
team, outside this project's rule of no server changes.

#### Result 14d (2026-12-23): the procedure, tested by hand

Marco agreed the procedure ("go ahead with the 14d CLONE procedure").
Before it, a bug found by the restart check was fixed as its own step:
the applier resumed by file name in a binary log the copies do not follow
(the recipient's old lake started at binlog.000001:1337 in a new 181-byte
binlog.000001); it now stops when the last applied GTID is not in
`gtid_executed` or the applied position is past the end of its file, and
`'FIRST'` is accepted in that state (MTR `applier_foreign_binlog`).

The procedure (manual, Backup and restore, "New replica with CLONE"):

1. Recipient: `SET PERSIST duckdb_enable = OFF`.
2. Donor: `duckdb_backup_begin(dir)`.
3. Recipient: `CLONE INSTANCE FROM ...` (restarts, or stops without a
   supervisor).
4. Donor: `duckdb_backup_end(dir)`.
5. Recipient: stop, remove `repository.duckdb`, its `.wal` and an old
   `binlog_segment`, `rsync -av` the donor's `repository.duckdb` and
   `binlog_segment` into the lake directory, start,
   `SET PERSIST duckdb_enable = ON`: the restore replays the segment up to
   the clone's point.

Hand test, two throwaway instances (debug build, donor 3399, recipient
3398 with an old lake of its own), script in the session scratchpad
(`clone14d.sh`), a write load with tagged purges on the donor during
steps 2-4:

- round 1 (without step 1): begun at binlog.000001:41973, CLONE done
  (3707: no supervisor), segment to binlog.000001:120549. The recipient
  restarted on its old lake: applier `error: the last transaction applied
  to the DuckDB copies, ...:6, is not in this server's gtid_executed`.
  After the swap: segment replayed up to binlog.000001:100878 (the
  clone's point); LIVE 1059, FULL 1073, PURGED 14 (the cloned
  `purge_log`): FULL - LIVE = PURGED; `duckdb_check_copy` identical for the
  history and the classic table; the recipient's own old table gone from
  the lake. New writes and a tagged purge on the recipient: identical,
  17 archived = 17 purged.
- round 2 (with step 1, the recipient now a copy of the donor, the
  re-provisioning case): the persisted `duckdb_enable = OFF` survives the
  clone (`mysqld-auto.cnf` kept): applier `stopped`, queries on InnoDB.
  After the swap and `SET PERSIST duckdb_enable = ON` the restore runs at
  the switch (replayed to binlog.000001:122057); both copies identical,
  the row written between begin and the clone present.

Not done: an MTR test (needs two servers and a restart on the cloned
directory, see Tests), a remote clone between two hosts, the procedure
under sysbench-tpcc.

#### To verify before relying on it (native flow, set aside after the spike)

- The engine order in `hton_clone_copy` (InnoDB before us), with a test
  that fails loudly if not (the restore error). Answered by the spike of
  2026-12-23: no defined order, DuckDB ran before InnoDB.
- Whether a remote clone removes the recipient's old binary logs; the
  restore rule takes the oldest file whose starting set the segment
  reaches exactly, so an old file with another set is skipped, but we
  test it.
- The recipient's restart sequence: our init runs after InnoDB's clone
  recovery (built-in engines initialize first).
- Encryption of the clone connection covers our data (it goes through
  the same callbacks).

#### Tests (native flow, set aside after the spike)

MTR has a clone suite (`mysql-test/suite/clone`): local clone of a server
with a history table under writes, start of a second server on the
cloned directory (as `local_basic` and `local_dml` do), copy identical
and archived rows kept; DDL during the clone refused; remote clone
between two servers of one MTR run (as the `remote_*` tests do), with a
kill during the apply. By hand: CLONE INSTANCE between two throwaway
instances under the section 53 load.

### As implemented: gtid_set in the export manifest (2026-12-26)

Proposed after hand test 58 and agreed with Marco (point 1 of its
review), on branch `duckdb-beta-dwl14X`. The manifest's
`applied_position` gets `gtid_set`: the GTIDs of every transaction before
the applied position, so that a server provisioned from the batch sets
`gtid_purged` to it and replicates with `SOURCE_AUTO_POSITION = 1` (until
now the replica started from `file` and `pos`).

- `gtids_at_position()` (`duckdb_backup.cc`): `binlog_gtids_before()` of
  the applied file (its Previous_gtids plus `gtid_purged`, as the restore
  of 14a uses) plus the GTID events of that file that start before the
  applied position (`walk_events()`). The last applied GTID must be in the
  set, else the export is refused (the position is not in this binary
  log). One line, without the newlines of `gtid_executed`.
- `duckdb_export` computes it after the files are written, outside the
  apply mutex: reading the applied file up to the position takes time.
  The applier keeps the binary logs from its own position on; if it has
  moved past the file and a PURGE removed it meanwhile, the export is
  refused ("cannot compute the GTID set") and can be run again.
- The export waits for the applier to reach the binary log end, so the
  set is usually `gtid_executed`; under writes it is the set at the
  snapshot, and the files hold exactly those transactions.
- Errant transactions: the new server's own `CREATE TABLE` and import
  chunks have its `server_uuid`; documented with the cure (one empty
  transaction per GTID on the source).

Tests: MTR `export` (after a FLUSH BINARY LOGS, with the applier idle the
set equals `gtid_executed`, tagged GTIDs included), `export_gtid_debug`
(DEBUG_SYNC `duckdb_export_before_snapshot` plus `duckdb_hold_committer`:
a transaction committed after the wait and held before its DuckDB commit
is neither in the file nor in the set, which equals `gtid_executed` before
it; the next export holds every GTID). Hand test 58g (2026-12-26): a FULL
export under a write load, history and live import on a new server, then
`gtid_purged = '+<set>'` and auto position: replication without errors,
both servers equal row for row, and after 49 empty transactions on the
source for the new server's GTIDs the same `gtid_executed` on both.
Manual: Import and export, "Replicate from the exporting server".

## Test Plan

- Backup during write load and offloaded queries, restore on another
  host, the consistency command (DWL#10) finds no difference, archived
  rows all present.
- A replica built from the backup applies the source's changes, history
  included.
- On the bench, every procedure under sysbench-tpcc with history tables,
  with the crash cases and the documented errors:
  `tests_to_run/DWL-14-backup-import-test-plan.md` (2026-12-29).

## Open points

- A copy from another cut than InnoDB stops the applier, and the marker
  stays: every start stops again. With classic copies only, an empty lake
  directory and reloads recover (documented). For history copies there is
  no recovery but the matching pair; a deliberate way out (for example
  accept the copy as it is, knowing it misses or repeats transactions, and
  resync the live rows) is still open, to decide with Marco.

- 14e: XtraBackup integration in XtraBackup itself (it calls the two
  functions and copies the lake directory); waits for the XtraBackup team.
- CLONE: done as the 14d procedure (2026-12-23); a native CLONE needs a
  defined engine order or a call after InnoDB's copy, a server change.
- Done 2026-12-26: `gtid_set` in the `duckdb_export` manifest (As
  implemented, gtid_set).
