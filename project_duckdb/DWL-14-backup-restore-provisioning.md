# DWL#14: Backup, restore and replica provisioning

Affects: Percona Server 9.7 — Status: in progress (branch `duckdb-beta-dwl14`, design note agreed 2026-12-21; step 14a done 2026-12-22; created 2026-11-28) — Target: Beta (must-have)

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
checked at the first start (manual: Operations, Backup and restore). Next:
the hot backup of a source (14b), CLONE (14d).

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

## Dependent Tasks

- DWL#2 (repository file), DWL#4 (applied position), DWL#5 (history).

## High Level Architecture

- Pause point: the applier commits its batch and stops at a position;
  DuckDB checkpoints; the file is copied (or snapshotted); the applier
  resumes. The InnoDB backup must end after that position.
- CLONE: the clone plugin copies only InnoDB; the repository file needs a
  separate step or a clone extension (to investigate).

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
  excluded.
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

**14d. CLONE.** Investigate the clone protocol; if InnoDB's consistent
point can be reached from our `clone_begin` / `clone_end`, implement the
interface with the same segment as 14b. Otherwise a documented
procedure: CLONE, then the copy from a 14b backup of the donor.

**14e. XtraBackup integration.** With the XtraBackup team: XtraBackup
calls the two functions of 14b itself (and copies and restores the lake
directory), so a user runs one command.

**14f. Partial restore of one table's history** (requirement 5): from a
backup's file, attached read only, into the live copy, with the same
checks as `adopt_history_from`.

**14g. Import and export** (requirements 6 and 7): independent of the
rest, can go first or last.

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
  cut: `binlog_starts_at()` compares Previous_gtids plus `gtid_purged`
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

## Test Plan

- Backup during write load and offloaded queries, restore on another
  host, the consistency command (DWL#10) finds no difference, archived
  rows all present.
- A replica built from the backup applies the source's changes, history
  included.

## Open points

- A copy from another cut than InnoDB stops the applier, and the marker
  stays: every start stops again. With classic copies only, an empty lake
  directory and reloads recover (documented). For history copies there is
  no recovery but the matching pair; a deliberate way out (for example
  accept the copy as it is, knowing it misses or repeats transactions, and
  resync the live rows) is to decide with Marco (14b or 14c).

- XtraBackup integration in XtraBackup itself or a plugin-side function
  the tool calls.
- CLONE support.
