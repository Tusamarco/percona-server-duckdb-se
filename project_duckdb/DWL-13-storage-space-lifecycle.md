# DWL#13: Storage space lifecycle

Affects: Percona Server 9.7 — Status: in progress, branch `duckdb-beta-dwl13` (created 2026-11-28; tests A and B recorded 2026-12-27; step 2, space visible, coded 2026-12-28; step 3, binary log disk short, coded 2026-12-29) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Keep the repository file's size under control under continuous updates
and deletes, after dropped copies and after history maintenance, and make
its size visible.

### CURRENT STATE

Since 2026-11-25 the copies are in one native DuckDB file
(`repository.duckdb`). DuckDB reuses the space of deleted rows after
checkpoints, but the file never shrinks. Measured under continuous
changes by test A (2026-12-22 to 12-25, Results): with plain deletes the
file stays the same size once the data is level, with 40.5% of it free
at the end; test B (2026-12-27): an unload frees blocks and a load reuses
them. Since step 2 (2026-12-28) the file size, its used and free blocks,
the size of each copy and the binary logs held for the applier are
visible while the server runs.

Measurements: the test plan `tests_to_run/DWL-13-space-test-plan.md` (tests A to
E, every step written out), run on Marco's bench; results go to
`perf/results-<date>-dwl13-space.txt` and are summarized under Results
below.

## Requirements

1. Measure: file size and free blocks over days of continuous updates and
   deletes (sysbench), after SECONDARY_UNLOAD of large copies, after
   history requests and undo expiry.
2. Checkpoint policy: when the plugin checkpoints (DuckDB's automatic
   checkpoint threshold, a periodic checkpoint when the applier is idle).
   The threshold is done in DWL#12 step 5 (`duckdb_checkpoint_threshold`,
   default 256 MiB, measured 2026-12-19); a checkpoint thread, which would
   also checkpoint an idle server, is parked in DWL#26 item 4.
3. A way to give space back to the file system when much is free (DuckDB's
   offline compaction by copying the database, run with `duckdb_enable =
   OFF`, or a documented procedure).
4. Size visible: status variables for the file size and free space, the
   size per copy in `INFORMATION_SCHEMA.DUCKDB_TABLES` (DWL#20).
5. Layout at compaction (from DWL#24, decided 2026-12-05): when a copy is
   rewritten, write it in a useful order:
   - a history copy whose archive is scattered (purged by status, not by
     age): ordered by `__archived_at`, so LIVE queries skip the archived
     rows again (measured: LIVE 191-224 ms with a scattered archive against
     11 ms with a clustered one, 100M rows);
   - a copy with `duckdb_cluster_by` (DWL#24): ordered by that column
     again, since the applier's appends drift from the order.
6. From the comparison with other implementations (2026-12-21): binary
   logs kept for a stopped or slow applier. Today they are kept while the
   applier is behind, so a stuck applier fills the binlog disk. Measure
   the growth, alert on it (DWL#20 requirement 8) and decide a policy for
   when the disk runs short: mark the copies stale and release the binary
   logs, or keep them and stop with a clear error.
   Decided 2026-12-28 (Marco): keep them and stop with a clear error;
   never release binary logs the copies still need (a history copy cannot
   be rebuilt from InnoDB). To design as a step: what "stop" means and
   where the error is raised (warnings as the held bytes grow, the error
   when the disk is short).

## Dependent Tasks

- DWL#2 (native storage), DWL#4 (applier), DWL#8 (undo expiry), DWL#24
  (layout at compaction).

## High Level Architecture

Measurements first. Free space and block counts from DuckDB's
`pragma_database_size()`; per-table size from `duckdb_tables()` /
storage info. Compaction: `COPY FROM DATABASE` into a new file (as the
former DuckLake migration did, removed 2026-12-17), verified by row counts, swapped at
open.

## Low Level Design

### Step 2: space visible (requirements 4 and 6, measurement), 2026-12-28

Agreed with Marco 2026-12-27/28 (`DATA_BYTES` as a column, after checking
`read_set`).

- Status variables:
  - `duckdb_lake_file_bytes`: size of `repository.duckdb` (`stat`, at each
    `SHOW STATUS`, as `duckdb_wal_bytes`);
  - `duckdb_lake_used_bytes`, `duckdb_lake_free_bytes`: used and free
    blocks times the block size from `pragma_database_size()`, sampled with
    DuckDB's memory every 5 s by the applier thread (`sample_memory()`), so
    `SHOW STATUS` never waits for DuckDB; freed blocks count after a
    checkpoint;
  - `duckdb_apply_binlog_held_bytes`: sizes of the binary log files from
    the one the applier protects (its purge guard) to the one before the
    current file. 0 when the applier is stopped: `duckdb_enable = OFF`
    releases the guard, and the server may purge again.
- `INFORMATION_SCHEMA.DUCKDB_TABLES.DATA_BYTES`: distinct persistent blocks
  of the copy (`pragma_storage_info()`, `block_id` and
  `additional_block_ids`) times the block size. Computed only when the
  query reads the column: the server marks the columns a query uses in the
  I_S table's `read_set` (checked 2026-12-28 on 12 query shapes: `SELECT *`
  and a materialized derived table mark all, named columns, WHERE, ORDER
  BY, joins, subqueries, views, procedures and prepared statements mark
  what they use, `COUNT(*)` none). Small copies can share a block, counted
  in each; rows still in the WAL are not counted.
- MTR `lake_space`: two copies; after a restart (a checkpoint) `DATA_BYTES`
  of each is within the used bytes; unloading the first frees blocks, the
  file does not shrink (it grew by one block, the checkpoint's metadata);
  loading it again reuses the free blocks and gives the same `DATA_BYTES`;
  with the committer held and two rotations the held bytes grow and a
  `PURGE BINARY LOGS` keeps the held file; after a commit in the current
  file they are 0.
- The policy when the binary log disk runs short (requirement 6):
  decided 2026-12-28, keep the logs and stop with a clear error; designed
  as step 3 below (stop or ignore, `duckdb_binlog_disk_action`).

### Step 3: binary log disk short, stop writes (requirement 6), design and code 2026-12-29

Decided by Marco: keep the binary logs the copies need (2026-12-28); the
aim is to lose no data and not crash the server (2026-12-29). Without a
stop, a full binary log disk meets `binlog_error_action = ABORT_SERVER`
(the default) and the server shuts down. When the disk runs short the
plugin stops what writes binary logs: a source becomes read-only, a
replica stops receiving. A variable lets the user choose to stop or to
ignore the problem.

- New variable `duckdb_binlog_disk_action` (global, dynamic): `STOP`
  (default) or `NONE`. `NONE`: we ignore the problem (no warning, no
  action; the status variables still report the free space).
- New variable `duckdb_binlog_disk_min_free` (global, dynamic): percent
  of the binary log file system, default 10, from 1 to 90. Free space
  from `statvfs()` on the directory of `log_bin_basename` (`f_bavail`,
  what a non-root process can still write).
- When we act (`STOP`): only when the plugin holds binary logs
  (`duckdb_apply_binlog_held_bytes` > 0) and the free space falls below
  the limit. A short disk we do not cause gets a warning, never a stop.
- New status variables: `duckdb_binlog_disk_free_bytes` (sampled) and
  `duckdb_binlog_disk_stop` (ON while a stop we made is in force).
- Warnings in the error log (`STOP` only), at most one a minute, while we
  hold logs and the free space is below twice the limit: held bytes,
  oldest held file, free bytes, and why the applier is behind (stopped and
  why, or the table and the batch it is on).
- The stop, through an internal session, with an error log entry giving
  the same facts and the ways out:
  - not a replica (no replication channel): `SET GLOBAL super_read_only
    = ON`. Our internal sessions already pass `super_read_only` (they
    write only to DuckDB), so the applier keeps working;
  - a replica (at least one channel): `STOP REPLICA IO_THREAD` (all
    channels). The replica falls behind its source and loses nothing.
    The SQL thread keeps running (Marco, 2026-12-29): it applies the relay
    log and removes the files it applied. A replica with copies has
    `log_replica_updates = ON` (required for its copies, manual
    Replicas), so its binary logs grow by what it applies while the relay
    log shrinks by the same: about even when both are on the same file
    system. With the relay log on another file system, the backlog moves to
    the binary log disk: the limit must leave room for it (manual);
  - ways out: fix the applier (it catches up and releases the logs; the
    DBA then sets `super_read_only = OFF` or runs `START REPLICA
    IO_THREAD`), or `SET GLOBAL duckdb_enable = OFF`: the guard is
    released and the server may purge, the copies become stale, and a
    history copy misses the changes of the purged logs (the DBA's explicit
    choice).
- We never undo a stop ourselves: the DBA does, after checking. If the
  DBA undoes it while the disk is still short, we do not stop again until
  the free space has risen above the limit and fallen below it again (the
  DBA decided; we keep warning).
- The thread: the check must run when the applier is stuck, so not on
  the applier's threads. A small watch thread wakes every 5 s, makes no
  DuckDB call (`statvfs()`, the held bytes from the purge guard file and
  `my_stat()`), and runs the stop on its own: `super_read_only` waits for
  running commits, which must not block anything of ours.
- MTR `binlog_disk_stop` (debug build): a debug point reports a small free
  space; with the committer held and logs held: the warning, then
  `super_read_only` ON and the status variable, a write refused, the
  applier still applying when released; undone by hand with the disk still
  short: no new stop; free space back and short again: stop again;
  `NONE`: nothing happens; nothing held: warning, no stop. MTR
  `binlog_disk_stop_rpl`: on a replica the IO thread stops, the SQL thread
  and the copies go on, `START REPLICA IO_THREAD` resumes.
- Manual: Configuration (the variables), Monitoring (the status variables
  and warnings), Troubleshooting (the stop and its ways out).
- Coded 2026-12-29 (`duckdb_binlog_disk.cc`, the watch started and
  stopped with the binlog reader; `duckdb_binlog_disk_stop` a boolean as
  `duckdb_enabled`). Manual: the two variables, the two status variables,
  Troubleshooting "The binary log disk runs short", Monitoring (panel row,
  alert, older builds). Bug fixed first (found by the test, own commit):
  a session's first offloaded query after a rotation with no commit since
  waited `duckdb_offload_wait_timeout_ms` and ran on InnoDB (its freshness
  target was the end of the new binary log file, which the reader reads
  only with the next commit); now the last commit the reader was told
  about (MTR `offload_wait_rotation`).

### Step 4: compaction and layout (requirements 3 and 5), design and code 2026-12-29

Probe on DuckDB 2.0.1 (2026-12-29, a 2.16 GB scratch file, Python):

- DuckDB gives free blocks at the end of the file back to the file system,
  at the checkpoint after the one that freed them (dropping the last tables
  and checkpointing left the file at 2.16 GB; one more checkpoint brought it
  to 1.04 GB). Free blocks in the middle stay in the file and are reused.
- `COPY FROM DATABASE` into a new file: 51.7 s for 120M rows (0.9 GB of
  data, 4 threads), new file 0.90 GB with no free blocks; it keeps each
  table's scan order.

So a rewrite of one copy frees its old blocks for reuse and restores its
order, but the file shrinks only when the free blocks are at its end; only a
copy of the whole file to a new one gives all free space back. We propose
two operations, both started by the DBA (nothing automatic):

1. **`duckdb_rewrite_copy('db.table')`, online (requirement 5).** The copy
   is rebuilt by the same path as the refresh after DDL (DWL#11): the live
   rows from InnoDB, in `cluster_by` order or primary key order, in sorted
   runs (DWL#24 24b); for a history copy the archived rows from the old copy
   after them, ordered by `cluster_by` when set, otherwise by
   `__archived_at` (today: copy order), so LIVE queries skip them again
   (DWL#24: 11 ms against 191-224 ms on 100M rows with a scattered archive).
   Swapped under the apply mutex, queries read the old copy until then.
   It also heals the drift of a clustered copy (the applier appends in
   commit order). The old blocks become free inside the file.
2. **`duckdb_compact_lake()`, offline for the copies (requirement 3).**
   The applier stops (binary logs held; step 3 guards their disk), offloaded
   queries run on InnoDB meanwhile (LIVE) or fail (FULL), the lake closes;
   `COPY FROM DATABASE` into `repository.duckdb.compact` in the same
   directory; every table's row count and the applied position checked equal;
   the old file renamed `repository.duckdb.old`, the new one in its place;
   the lake opens and the applier resumes. The old file is removed after the
   open succeeds. Needs free disk for the used bytes
   (`duckdb_lake_used_bytes`), checked before it starts. A crash during the
   copy leaves the old file in place (the `.compact` file is removed at the
   next open); a crash between the renames is resolved at open (the old file
   is used when `repository.duckdb` is missing). The order a rewrite gave
   is kept. The call waits and shows its progress (SHOW PROCESSLIST,
   Performance Schema), as the loads do.

Privileges: `BACKUP_ADMIN` for both (a lake maintenance operation, as
`duckdb_backup_begin`); history copies are rebuilt without changing their
archived rows, so `DUCKDB_HISTORY_ADMIN` is not needed.

Not proposed: an online whole-file compaction (it would need the copy to be
written while the applier runs and then catch up, as a second lake);
an automatic trigger. `duckdb_lake_free_bytes` and
`DUCKDB_TABLES.DATA_BYTES` already tell the DBA when it is worth it; the
manual gives the rule (after large unloads or deletes, when the free bytes
are a large part of the file).

Tests: MTR `rewrite_copy` (a history copy with scattered archived rows:
after the rewrite they follow the live rows, ordered by `__archived_at`,
checked through `duckdb_export` CSV; a clustered copy after drift sorted
again; results equal to InnoDB; the applier's changes during the rewrite
kept); MTR `compact_lake` (after an unload the file shrinks to about the
used bytes, every copy equal to InnoDB, the applier resumes and applies the
changes made meanwhile; debug points for a crash during the copy and
between the renames).

Marco's decisions (2026-12-29): both operations, `BACKUP_ADMIN` for both,
no start option (the compaction runs only on a running server).

Changed while coding (told to Marco the same day): `duckdb_rewrite_copy`
does not go through the refresh path. That path reads InnoDB inside
`SECONDARY_LOAD`, which blocks the table's writes for the whole rebuild
(MDL_SHARED_NO_WRITE). The rewrite reads the copy itself instead, DuckDB to
DuckDB, under the apply mutex: InnoDB writes never wait, the applier waits
for the rewrite and catches up after it. The copy is already identical to
InnoDB (the same rows a refresh would read), so nothing is lost by not
reading InnoDB.

How it is coded:

- `duckdb_rewrite_copy` (`duckdb_load.cc`, `rewrite_copy`): pending history
  requests are made final first (undo marks are not carried, as for a
  load); the build table `<t>__duckdb_rewrite` is filled run by run (rowid
  ranges, a quarter of `duckdb_memory_limit` each, whole row groups, one
  transaction each), live rows first, then archived rows; the row count is
  compared; the old table is dropped and the new one renamed in one
  transaction, with `cluster_runs` in the registry. A leftover build table
  is dropped when the lake opens, as for loads. Clustered by a column with
  weight strings: sorted by the weights. The order key is the copy's
  (`CLUSTER_BY` in `DUCKDB_TABLES`), not an attribute changed since the
  last load, as the manual already says for attribute changes (confirmed
  by Marco, 2026-12-31: a rewrite restores the copy's order, a changed
  attribute applies at the next load). Crash point `duckdb_crash_rewrite_between`.
- A lake directory holding only `repository.duckdb.old` (a crash between
  the renames) is recognized as a repository at the location check, so the
  recovery runs (found by the MTR crash test).
- `duckdb_compact_lake` (`ha_duckdb.cc` `compact_lake`, `duckdb_lake.cc`
  `Lake::compact_closed`): refused when the lake is closed, during a backup
  (`duckdb_backup_begin` without its end), and when the lake's file system
  has less free space than the file and its WAL. The engine closes as for
  `duckdb_enable=OFF` (applier stopped, offload off), a DuckDB instance of
  its own on a thread of its own copies the file (`COPY FROM DATABASE`,
  spills in the tmp directory), checks every table's row count and the
  `__mysql` tables' content (EXCEPT ALL both ways), checkpoints; the old
  file becomes `repository.duckdb.old`, the new one takes its name, the
  engine opens again (also after a failure), and the old file is removed.
  If the new file does not open, the old one goes back
  (`repository.duckdb.failed` is kept for a look). Crash points
  `duckdb_crash_compact_copied` and `duckdb_crash_compact_renames`; the
  next open removes a `.compact` leftover, or puts `.old` back when
  `repository.duckdb` is missing. The compaction holds the lake mutex, so
  `duckdb_enable` waits for it.
- Both are UDFs in `duckdb_maintenance.cc`: not in a transaction, the
  repository open, `BACKUP_ADMIN`.

### Results

**Test A** (2026-12-22 12:06 to 2026-12-25 12:47, Marco's bench, release
build, DuckDB v2.0.1; `perf/results-2026-12-25-dwl13-space.txt`):
sysbench-tpcc, 10 tables scale 2, 64 threads, untagged purges, 3 days.

- `repository.duckdb` was 3,202,887,680 bytes in all 873 samples (every 5
  minutes) and in every snapshot, from before the load to the end, while
  5.36 billion rows were written (about 3.6 billion after the data had
  levelled off on day 1: `order_line1` 626k, 631k, 609k rows). DuckDB
  reused the blocks its deletes and updates freed: the file did not grow.
- The data shrank by about a quarter from day 0 to day 1 and the file kept
  its size: space is not given back (expected).
- WAL: mean 153 MB, at most 258.7 MiB (above 256 MiB in 63 samples: the
  checkpoint follows the commit that crosses `duckdb_checkpoint_threshold`).
- `duckdb_check` at the end: 520 identical, PASSED.
- Free space at the end: 4949 of 12218 blocks, 1.30 GB, **40.5% of the
  file**, measured by test B's first snapshot (no rows applied in
  between). A's own snapshots missed it: their DuckDB CLI part printed
  nothing (most likely the CLI could not read the file, owned by `mysql`,
  and its error was not captured). The plan was fixed on 2026-12-27:
  `$DUCK` runs the CLI as the file's owner, stderr goes into the snapshot,
  a check in section 0 before a test, and a line in the file when the
  snapshot got no numbers; the sampler refuses to start without `TEST`
  (test A wrote `sizes-.csv`).

**Test B** (2026-12-27, same bench and build, on A's data, no load):
`SECONDARY_UNLOAD` and `SECONDARY_LOAD` of `tpcc.order_line1` (609k rows),
twice.

- The file stayed at 3,202,887,680 bytes in all five snapshots. Used
  blocks 7269, 7246 after the unload, 7265 after the load, 7253, 7266:
  an unload frees the copy's blocks inside the file and a load reuses
  them; two cycles did not grow the file.
- `duckdb_check_copy` at the end: identical.
- Limit: the copy is about 23 blocks (6 MiB) against 4949 free blocks; a
  copy larger than the free space was not tried.

**Test C** (2026-12-27 to 2026-12-30, same bench and build;
`perf/results-2026-12-30-dwl13-space-cde.txt`): history copies of
`orders`, `order_line` and `history`, 64 threads with tagged purges, 65.1
hours (sysbench stopped on a `w_ytd` DECIMAL overflow of the TPC-C
schema).

- The file grew in a straight line with the archive: 3.20 GB, 9.11 GB,
  15.86 GB, 20.63 GB at day 0, 1, 2 and the end; 904.7M archived rows of
  957.4M; free blocks stayed at 1,600-1,900. About 19 bytes per row added.
- `duckdb_check`: one difference, `order_line9` live rows (InnoDB
  4,879,227, copy 4,879,226). Not a copy defect: `duckdb_check_copy`
  (reading the rows) identical; `CHECK TABLE` found the InnoDB secondary
  index `fkey_order_line_29` with one entry too many (corrupt); `ALTER
  TABLE ... FORCE` repaired it, the copy was rebuilt with its archived
  rows and stayed identical.

**Test D** (2026-12-30, `tests_to_run/DWL-13-test-D.sh`, run twice: half
of the archived order lines, then half of the rest):

- Every request removed exactly the rows `duckdb_history_count`
  predicted, 18.7M-37.5M rows in 0.6-2.1 s.
- Without undo the space comes back at the request, with undo when the
  request is made final: used blocks 76,778, 66,679, 52,356 (run 1),
  42,069, 34,756 (run 2). The file kept its size: 55.8% of it free at the
  end.

**Test E** (2026-12-30): `COPY FROM DATABASE` into a new file gave
7,398,764,544 bytes (28,224 blocks, none free, fewer than the 34,756 used:
partly empty row groups are rewritten full) against 20,628,123,648: a
compaction gives back 64% of the file. `duckdb_compact_lake()` (step 4)
does it in place.

Conclusion: compaction is not needed to stop growth (freed blocks are
reused under updates, deletes, unloads, loads and history requests); it
is what gives the space back after large unloads or history requests,
and step 4 provides it.

## Test Plan

- Release build: multi-day update / delete load; size and free space
  recorded; stable after the first days.
- MTR (`lake_space`, done 2026-12-28): unload of a copy frees its blocks
  (free space grows), a load reuses them; the status variables and
  `DATA_BYTES` report it; held binary log bytes.
- Compaction (MTR `rewrite_copy`, `compact_lake`, 2026-12-29): physical
  order after a rewrite, copies identical to InnoDB, the applier following,
  crash recovery, refusals. On the bench: tests C-E done 2026-12-30.

## Open points

- Whether online compaction is needed for GA or the offline procedure is
  enough.
