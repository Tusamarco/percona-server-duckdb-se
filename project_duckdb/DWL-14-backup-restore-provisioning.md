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
(XtraBackup under a write load, sysbench-tpcc with history).

Tests: MTR (debug build): begin, writes and a tagged purge, a simulated
InnoDB backup point (the server's binary log cut at a GTID set by a
restart from a saved data directory is not possible in MTR: to design,
probably a debug point that makes `restore_position` take X from a
variable), end, restore; short segment, missing segment, DDL refused at
end, crash during the replay (debug point). By hand with XtraBackup under
a write load (sysbench) with history tables, as section 53.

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
