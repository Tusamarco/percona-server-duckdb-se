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

## Low Level Design (design note for Marco's review, 2026-12-13)

What the code does today: one reader thread reads, decodes and applies;
a batch commits at `duckdb_apply_batch_max_trx` / `_rows` / `_delay_ms`.
A DDL on a table with a copy makes the reader itself run SECONDARY_LOAD
(`refresh_copy()`, internal session) and wait: every table waits for
that one table to be rebuilt. The status variables count batches, rows
and lag, but do not say where a batch spends its time.

### 11a: where the time goes (requirement 1)

- Status variables, cumulative microseconds and the last batch:
  `duckdb_apply_time_read_us` (reading and decoding events),
  `duckdb_apply_time_write_us` (deletes and appends in DuckDB),
  `duckdb_apply_time_commit_us` (the DuckDB COMMIT),
  `duckdb_apply_last_batch` (transactions, rows, milliseconds); the
  highest lag is computed by the sampler (see "As implemented").
- A script in `perf/` that samples them every second during a load and
  writes CSV (for PMM-free runs), and a run procedure for sysbench
  oltp_write_only and sysbench-tpcc next to the reports.
- Marco runs it on thebeast on a release build (rebuilt on 9.7.4 first).
  The profile decides 11e.

### 11b: batches that follow the backlog (requirement 2)

- When the applier is behind (lag above `duckdb_apply_batch_max_delay_ms`),
  a batch closes on size only, and its size limits double up to a cap
  (`duckdb_apply_batch_max_rows` x 16, memory permitting), and come back
  to the configured value when it has caught up. Caught up, nothing
  changes: small batches, low delay.
- Defaults reviewed from 11a's numbers (2026-12-07: the defaults fell
  behind at 64 threads; 50,000 / 5,000,000 / 5000 kept up at 512).
- MTR: the size grows behind and returns caught up (debug point holding
  the reader).

### 11c: refresh after DDL without stopping the other tables (requirement 4)

- The reader hands the refresh to a worker thread (internal session) and
  goes on with the other tables. The table is REFRESHING; its row events
  read meanwhile are kept in memory (a DuckDB temporary table beyond a
  limit), not applied.
- The worker's load records its position P (as today). When it is done,
  the reader drops the kept events before P (the load has them) and
  applies the ones after P, then the table is LOADED again.
- Crash during a refresh: the refresh is recorded as pending in the same
  DuckDB transaction as the batch that moves past the DDL, so after a
  restart it runs again from InnoDB; the kept events are not needed
  (the new load contains them).
- The swap (T2 of the load) still takes the apply mutex, between two
  batches.
- Queries on a REFRESHING table: today they run on InnoDB only because
  the blocked reader makes the freshness wait time out. With the reader
  going on, the wait would pass while the copy still has the old
  structure and misses the kept events, so 11c adds an explicit check:
  a refusal `table_refreshing` (LIVE: InnoDB answers; FULL: it waits for
  the refresh up to the wait timeout, then fails).
- MTR: a DDL on a table held in its refresh (debug point) while another
  table receives changes: those changes are visible in DuckDB during the
  refresh; after it, both copies equal InnoDB (`duckdb_check_copy`);
  plus a crash point in the middle of the refresh.

### 11d: DDL applied in place (requirement 5)

- Applied with DuckDB's ALTER, without a reload, when the result is
  exactly what InnoDB has: ADD COLUMN (NULL or a constant default the
  load's conversion turns into the same value; also for archived rows of
  a history copy), DROP COLUMN, RENAME COLUMN, a changed default,
  ADD / DROP of a secondary index (nothing to do in DuckDB). Weight
  columns follow their column.
- Anything else (type changes, a new primary key, a collation change,
  generated columns, a non-constant default) refreshes as today.
- The decision is made from the table definitions before and after
  (the data dictionary), not by parsing the statement.
- MTR: each in-place case, `duckdb_check_copy` identical, the refresh
  counter unchanged; history copies keep their archived rows.

### 11e: parallel decode (requirement 3)

Only if 11a shows the reader as the limit (on 2026-12-07 it was not).
Otherwise recorded as measured and not needed, with the numbers.

### 11f: lag per table (requirement 6)

`INFORMATION_SCHEMA.DUCKDB_TABLES.APPLY_LAG_SECONDS`: the applier's lag
for a LOADED table, the time since its DDL for a REFRESHING one.

### Order and tests

11a first (Marco measures meanwhile), then 11d, 11c, 11b (with the
numbers), 11f, 11e decided last. Each step runs its own MTR tests and
the tests that mention what it changes; the full suite at the end.

### Points for Marco

1. Lag targets: **decided (Marco, 2026-12-13): measure first**; the
   targets are set from 11a's numbers.
2. 11c keeps a refreshing table's events in memory, then a DuckDB
   temporary table: accepted, or should the reader rather stop at the
   table's first event and wait (simpler, smaller gain)? Either way the
   table is still reloaded from InnoDB: 11c only lets the other tables go
   on during the reload; the kept events after the load's position are
   re-applied, the ones before it dropped. Avoiding the reload is 11d
   (DDL applied in place), for the DDL DuckDB can apply exactly. Open.
3. thebeast: **decided (Marco, 2026-12-13): Marco runs the measurements
   there**; Clio provides the status variables, the sampling script and
   the run procedure (11a), and reads the CSV results.

## As implemented

### 11a (2026-12-13, branch `duckdb-beta-dwl11`)

Status variables: `duckdb_apply_time_read_us`, `_write_us`, `_commit_us`,
`_refresh_us` (microseconds since the applier started; reading excludes
the writes, commits and refreshes that happen inside a reading pass; the
pieces of a large transaction count as writes when written) and
`duckdb_apply_last_batch` (`transactions,rows,milliseconds`). MTR
`apply_timings`.

Changed from the design note: no `duckdb_apply_max_lag_seconds`. A
highest-ever value is filled by the catch-up after every restart (58 s in
the MTR test, the transactions written while the server was prepared) and
cannot be reset, so it says nothing about a run. The sampler computes max
and percentiles from the lag samples of the run instead.

`perf/apply_sample.sh` samples every second into CSV and prints the
summary (lag max / p50 / p95 / p99, transactions and rows per second,
batches, the applier's busy time split into read / write / commit /
refresh, write and commit per batch); `--summary file.csv` prints it
again. PMM: `mysqld_exporter` collects the new counters with no
change; the dashboard (`monitoring/make_dashboard.py`) has two new panels
in "Binlog applier": the applier's busy time by part, and write / commit
milliseconds per batch.

Run procedure (Marco, thebeast, release build rebuilt on 9.7.4 with
DuckDB v2.0.1):

1. Load the copies (sysbench-tpcc `duckdb_load`, or windmills_htap).
2. Start the sampler: `MYSQL="mysql -h ... -u ... -p..." DURATION=900
   OUT=tpcc-64-default.csv project_duckdb/perf/apply_sample.sh`.
3. Start the load for the same duration: sysbench-tpcc 64 threads (14
   analytic) with the default batch limits; then again with 512 threads;
   then both with 50,000 / 5,000,000 / 5000.
4. Keep the CSV files and summaries in `perf/` (`results-<date>-apply-*`).

First run on a debug build (throwaway instance, windmills_htap small set,
4 writers, 50 s, default limits): lag p50 1.05 s, p99 2.08 s, max 2.30 s;
75 transactions/s; applier busy 38 % of the time, of it read 25 %, write
67 %, commit 8 %; per batch write 364 ms, commit 42 ms. Not a measurement
(debug build, HDD): it shows that the sampler works and that the writes
(the search of the batch's keys, DWL-24) are the first thing to look at.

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
