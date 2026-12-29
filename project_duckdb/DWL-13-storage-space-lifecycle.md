# DWL#13: Storage space lifecycle

Affects: Percona Server 9.7 — Status: in progress, branch `duckdb-beta-dwl13` (created 2026-11-28; tests A and B recorded 2026-12-27; step 2, space visible, coded 2026-12-28) — Target: Beta (must-have)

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
  as step 3 below.

### Step 3: binary log disk short, stop with super_read_only (requirement 6), design 2026-12-29

Decided by Marco: keep the binary logs the copies need (2026-12-28) and,
when the disk runs short, set `super_read_only` (2026-12-29), so the
server keeps running and nothing is lost. Without a stop, a full binary
log disk meets `binlog_error_action = ABORT_SERVER` (the default) and the
server shuts down.

- When we act: only when the plugin holds binary logs
  (`duckdb_apply_binlog_held_bytes` > 0) and the free space of the file
  system that holds them falls below the limit. A short disk we do not
  cause gets a warning, never a stop.
- New variable `duckdb_binlog_disk_min_free` (global, dynamic): percent
  of the binary log file system, default 10, 0 = never stop (warnings
  only). Free space from `statvfs()` on the directory of
  `log_bin_basename` (`f_bavail`, what a non-root process can still
  write).
- New status variables: `duckdb_binlog_disk_free_bytes` (sampled) and
  `duckdb_binlog_disk_stop` (ON while the stop we set is in force).
- Warnings in the error log, at most one a minute, while we hold logs and
  the free space is below twice the limit: held bytes, oldest held file,
  free bytes, and why the applier is behind (stopped and why, or the
  table and the batch it is on).
- The stop: `SET GLOBAL super_read_only = ON` through an internal session,
  and an error log entry with the same facts and the two ways out:
  1. fix the applier (it catches up, the logs are released, the DBA sets
     `super_read_only = OFF`);
  2. `SET GLOBAL duckdb_enable = OFF`: the guard is released and the
     server may purge, the copies become stale; a history copy then
     misses the changes of the purged logs (the DBA's explicit choice).
  Our internal sessions already pass `super_read_only` (they write only to
  DuckDB), so the applier keeps working while writes are stopped.
- We never set `super_read_only = OFF` ourselves: the DBA does, after
  checking. If the DBA turns it off while the disk is still short, we do
  not set it again until the free space has risen above the limit and
  fallen below it again (the DBA decided; we keep warning).
- The thread: the check must run when the applier is stuck, so not on
  the applier's threads. A small watch thread wakes every 5 s, makes no
  DuckDB call (`statvfs()`, the held bytes from the purge guard file and
  `my_stat()`), and runs the `SET GLOBAL` on its own: `super_read_only`
  waits for running commits, which must not block anything of ours.
- On a replica, `super_read_only` does not stop the replication applier
  threads, and with `log_replica_updates` they keep writing binary logs.
  Open point for Marco: also `STOP REPLICA SQL_THREAD` on a replica (the
  replica then falls behind its source but loses nothing), or document it.
- MTR `binlog_disk_stop` (debug build): a debug point that reports a
  small free space; with the committer held and logs held: the warning,
  then `super_read_only` ON and the status variable, a write refused, the
  applier still applying when released; OFF by hand with the disk still
  short: not set again; free space back and short again: set again;
  `duckdb_binlog_disk_min_free = 0`: warnings only; nothing held: warning,
  no stop.
- Manual: Configuration (the variable), Monitoring (the status variables
  and warnings), Troubleshooting (the stop and its two ways out).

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

So far: compaction is not needed to stop growth under updates, plain
deletes, unloads and loads: freed blocks are reused. The file never gives
space back, and after A 40.5% of it is free: giving that back is what
compaction is for (test E). Tests C and D (history, history deletes) are
next.

## Test Plan

- Release build: multi-day update / delete load; size and free space
  recorded; stable after the first days.
- MTR (`lake_space`, done 2026-12-28): unload of a copy frees its blocks
  (free space grows), a load reuses them; the status variables and
  `DATA_BYTES` report it; held binary log bytes.
- Compaction procedure: row counts and the consistency command (DWL#10)
  identical before and after.

## Open points

- Whether online compaction is needed for GA or the offline procedure is
  enough.
