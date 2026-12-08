# DWL#11: Apply throughput, lag targets and refresh after DDL

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Keep the copy fresh under sustained OLTP write load next to the analytics,
with measured lag targets, and stop a DDL on one large table from delaying
every other table.

### CURRENT STATE

One reader thread decodes and applies; batches close at 1000
transactions, 100,000 rows or 1000 ms. Parallel prepare workers
(`duckdb_apply_workers`) were deferred. A refresh after DDL reloads the
whole table and the applier waits for it, so DDL on a large table means
minutes of lag for all tables (design document, "Risks"). A first sustained
write-load test was run on 2026-12-07 (below).

### First measurement (2026-12-07, Marco, on thebeast)

sysbench-tpcc (`duckdb/` of Marco's repository) with analytic threads,
`--tables=10 --scale=2` (as in Marco's commands that day; to confirm),
server with 64 cores, 250 GB RAM, the lake on NVMe, `duckdb_threads` and
`duckdb_executor_threads` 40, `duckdb_max_concurrent_queries` 20:

| Load | Batch limits (trx / rows / delay ms) | Apply lag |
|---|---|---|
| 64 threads, 14 of them analytic | 1000 / 100,000 / 1000 (defaults) | growing: 116 s, 579 MB behind |
| 512 threads, 14 of them analytic | 50,000 / 5,000,000 / 5000 | stable, about 6 s (PMM), the backlog shrinking between samples (84 MB to 36 MB, 13 s to 5.8 s) |

Reading: the reader keeps up (one batch read and waiting to commit); the
cost is per batch (the search of the batch's keys in large tables, DWL-24,
and the DuckDB commit), so larger batches apply more per second. The
single committer was not the limit at 498 TPC-C writers. Next: review the
defaults (requirement 2), possibly a batch size that grows with the
backlog. Found on the way: `duckdb_apply_reader_position` showed the start
of a reading pass, behind the applied position (status only; fixed
2026-12-07, MTR `apply_reader_position`).

## Requirements

1. A sustained write test (sysbench OLTP write and HammerDB TPROC-C next to
   TPROC-H) on the release build: apply lag (seconds, bytes) and DuckDB
   commit time measured; lag targets agreed (for example p99 under 5 s at
   N writes per second).
2. Batch tuning from those measurements (defaults reviewed).
3. Decision on parallel decoding / prepare workers, implemented if the
   reader is the bottleneck.
4. Refresh after DDL without stopping the applier for other tables (copy
   rebuilt aside while the other tables keep being applied, then the
   table's changes since the rebuild applied and swapped in).
5. Incremental refresh where DuckDB can apply the DDL in place (ADD /
   DROP COLUMN, RENAME COLUMN, some type changes) instead of a reload.
6. Apply lag per table (DWL#20).

## Dependent Tasks

- DWL#4 (applier, refresh after DDL, batches).

## High Level Architecture

- Measure first (requirement 1); the profile decides between batch tuning,
  parallel decode and DuckDB-side changes (fewer, larger appends; delete
  by key ranges).
- Non-blocking refresh: the build-table mechanism of the load (T1 / T2)
  extended with a catch-up phase that replays the table's changes from the
  binary log since the rebuild started.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Release build: sustained write tests with the lag recorded every second
  (PMM dashboard); results in `perf/`.
- MTR: DDL on one table while another table receives changes: the other
  table's changes are applied during the refresh.
- MTR: in-place ALTER ADD / DROP COLUMN keeps the copy identical without a
  reload.

## Open points

- Lag target numbers (with Marco, from the beta users' workloads).
- Which DDL can be applied in place exactly (type changes with MySQL's
  conversion rules).
