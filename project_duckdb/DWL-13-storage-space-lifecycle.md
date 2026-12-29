# DWL#13: Storage space lifecycle

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Keep the repository file's size under control under continuous updates
and deletes, after dropped copies and after history maintenance, and make
its size visible.

### CURRENT STATE

Since 2026-11-25 the copies are in one native DuckDB file
(`repository.duckdb`). DuckDB reuses the space of deleted rows after
checkpoints, but the file never shrinks. The size has not been measured
under continuous changes (design document, "Production readiness": to
measure). The lake size is not exposed.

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

To write when the work starts (design note for Marco's review first).

### Results

Test A run on Marco's bench (2026-12-23 to 12-26); results to be
recorded.

## Test Plan

- Release build: multi-day update / delete load; size and free space
  recorded; stable after the first days.
- MTR: unload of a copy frees its blocks (free space grows); the status
  variables report it.
- Compaction procedure: row counts and the consistency command (DWL#10)
  identical before and after.

## Open points

- Whether online compaction is needed for GA or the offline procedure is
  enough.
