# DWL#11: Apply throughput, lag targets and refresh after DDL

Affects: Percona Server 9.7 — Status: done 2026-12-16, merged into `duckdb-beta` 2026-12-17 (created 2026-11-28; lag targets left to the beta users' workloads) — Target: Beta (must-have)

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
### Second measurement (2026-12-14, Marco, runs R1-R5 of the test plan)

Same server and data size; 400 s of load per run, the applier sampled by
`apply_sample.sh` until caught up (`/tmp/dwl11-results`, `summary.csv`).
Batch limits as trx / rows / delay ms; time split of the applier's busy
time:

| Run | Writers | Limits | trx/s applied | rows/s | lag max | trx per batch | read / write / commit |
|---|---|---|---|---|---|---|---|
| R1 | 64 | 1000 / 100,000 / 1000 | 464 | 13,420 | 168 s | 955 | 42 / 42 / 16 % |
| R2 | 64 | 50,000 / 5,000,000 / 5000 | 597 | 17,071 | 46 s | 4,462 | 71 / 20 / 9 % |
| R3 | 512 | 1000 / 100,000 / 1000 | 445 | 12,892 | 247 s | 905 | 40 / 41 / 19 % |
| R4 | 512 | 10,000 / 1,000,000 / 2000 | 564 | 16,227 | 172 s | 2,184 | 55 / 29 / 16 % |
| R5 | 512 | 50,000 / 5,000,000 / 5000 | 617 | 17,559 | 125 s | 4,768 | 69 / 20 / 11 % |

Reading:
- The applier was busy about 99% of the time in every run: it is the
  limit. The writers produced roughly 640 (64 threads) to 730 (512)
  transactions/s (estimated from the catch-up time: sysbench's totals
  were not in its output).
- Larger batches applied 29% (64 writers) and 39% (512) more per second:
  fewer DuckDB commits (400-860 ms each).
- With the large limits the batches closed on the delay, not on size
  (4,768 transactions against 50,000): the reason for 11b.
- With large batches reading takes about 70% of the time: about 1.1 ms
  per transaction, 39 us per row, against 11 us per row for writing.
  To profile before 11e (perf on the reader): the cost per transaction
  read grew with the batch size (0.9 to 1.1 ms).
- Not comparable: the first measurement (2026-12-07) saw a stable lag at
  512 writers with the large limits; the writer rate and the data size
  of that day are not known. R6 ran on fresh data where the purges
  deleted nothing (sysbench-tpcc's purge needs aged data): to run again.
- duckdb_check on `sbt`: 520 identical, 0 different.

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

Revised 2026-12-13 (first version: decided from the table definitions
before and after). The applier maps each row event to the copy's columns
by name and stops if a copy column is missing from the event
(`map_columns()`), so the copy must change **one statement at a time, at
the statement's position in the binary log**. Comparing the copy with
the current MySQL definition breaks when the reader is behind: after
`ADD COLUMN a`, inserts, `ADD COLUMN b`, the current definition already
has `b` when the reader meets the first ALTER, and the inserts in between
(without `b`) would stop the applier.

So:

- The parser (`parse_ddl()`, which already finds column renames and
  skips index-only changes) classifies each clause of an ALTER TABLE:
  `ADD [COLUMN] c ...`, `DROP [COLUMN] c`, `RENAME COLUMN a TO b`,
  `ALTER [COLUMN] c SET DEFAULT / DROP DEFAULT`, index clauses. A
  statement with any other clause refreshes, as today.
- The decision is taken where the table is open (the internal
  SECONDARY_LOAD, flagged "in place", as the consistency check is), under
  its metadata lock: **the in-place change is applied only if the copy
  with this statement's change equals the current MySQL definition**
  (names, types, collations, defaults). Otherwise (a later DDL already
  changed the table, the reader being behind) it refreshes, as today. The
  type and default of an added column come from the open table, valid
  because nothing else has changed it.
- Applied in DuckDB in one transaction with the registry update: ADD
  COLUMN with the default the load's conversion gives (NULL, or a
  constant: the value MySQL gives the existing rows; also the archived
  rows of a history copy), DROP COLUMN, RENAME COLUMN, SET / DROP
  DEFAULT (nothing to change in the copy: the applier writes the values
  of the row events). The hidden weight and ENUM index columns follow
  their column.
- Refreshed as today: type changes, primary key changes, collation or
  character set changes, generated columns, a non-constant default
  (`CURRENT_TIMESTAMP`, expressions), `ADD COLUMN ... NOT NULL` without a
  default (MySQL fills an implicit default: possible, later), a table
  rebuilt with a changed row format or `FORCE` (nothing to do, but it is
  not worth a special case).
- Column order: DuckDB adds columns at the end (after `__archived_at`);
  the applier, the queries and the history structure check (DWL#3 3b,
  `duckdb_load.cc`: "column order does not matter") use names. Checked.
- MTR: each in-place case on a classic and a history copy,
  `duckdb_check_copy` identical, `duckdb_apply_ddl_refreshes` unchanged;
  the reader held across `ADD a` / inserts / `ADD b` (the first ALTER is
  refreshed, nothing stops); refusal cases refresh.

### 11e: parallel decode (requirement 3)

Only if 11a shows the reader as the limit (on 2026-12-07 it was not).
Otherwise recorded as measured and not needed, with the numbers.

### 11f: lag per table (requirement 6)

`INFORMATION_SCHEMA.DUCKDB_TABLES.APPLY_LAG_SECONDS`: the applier's lag
for a LOADED table, the time since its DDL for a REFRESHING one.
Implemented 2026-12-16 with `APPLIED_ROWS` (DWL#20 requirement 2): see
"As implemented".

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
   (DDL applied in place), for the DDL DuckDB can apply exactly.
   **Decided (Marco, 2026-12-13): keep the events.**
3. thebeast: **decided (Marco, 2026-12-13): Marco runs the measurements
   there**; Clio provides the status variables, the sampling script and
   the run procedure (11a), and reads the CSV results.

## As implemented

### 11e: parallel decode, closed as not needed (2026-12-16)

Decided with Marco on 2026-12-16. After 11g (reading -35 to -38% per
transaction) and 11h (reading overlaps committing), the DuckDB commit is
the limit of a catch-up, not reading: in 11h runs the wall time is
reading plus the wait for the committer (1.3 to 18.5 s per run, the
more the heavier the checkpoints). Parallel decode would shorten a phase that is
already hidden behind the commit. To reconsider if checkpoints get
cheaper (`duckdb_checkpoint_threshold`, DWL-12) and reading becomes the
limit again. Parked in DWL#26 item 2.

### 11f: lag per table (2026-12-16, branch `duckdb-beta-dwl11`)

`INFORMATION_SCHEMA.DUCKDB_TABLES` gets two columns:

- `APPLY_LAG_SECONDS`: the age of the oldest transaction committed in
  MySQL that changed the table and is not in DuckDB. The binary log the
  reader has not read yet counts for every table (its tables are
  unknown): the value is never lower than the real lag. A table with
  nothing pending shows 0 while the applier commits other tables.
  REFRESHING / REFRESH_PENDING: the age of the DDL whose refresh is
  queued or running. NULL: applier stopped or in error, STALE, or a
  refresh queued again at a restart (the DDL's time is not kept).
- `APPLIED_ROWS`: rows written in the copy since the server started
  (deletes, archive marks, inserts; an UPDATE counts 2).

Cost: no work per transaction. `Batch::add()` reports the tables new to
the batch (its insert branch, once per table per batch); their commit
time goes into a map published under `m_mutex`, moved with the batch at
hand-over and cleared at its commit. `OpenTransaction::apply()` counts
rows per table, once per table per batch. Memory: one entry per table in
the batch being read and in the batch in flight, one counter per table.

Measured against 11h (release build, same catch-up as 11g, alternated,
`11f-2026-12-16.txt`, 10 runs): reading per transaction follows how busy
the committer is beside it (about 185 us with a light commit in both
builds, 204 to 245 us with a heavy one in both); at comparable commit
cost 11f read 2% and 9% more, within the spread of 11h alone (184 to
241 us). No cost visible above that noise.

Tests: new MTR `apply_lag_table` (committer held: the table with a
pending batch behind, the other 0; reader held: both behind; refresh
held: the DDL's age, the other table applied; APPLIED_ROWS insert 1,
update 2); 34 apply-path and DUCKDB_TABLES tests pass; unit tests 51
(`Batch::add()` is not in the unit test binary: covered by MTR).

### 11h: reading overlaps committing (2026-12-16, branch `duckdb-beta-dwl11`)

A committer thread, with its own DuckDB connection, commits a batch while
the reader reads and decodes the next one. At most one batch is in flight:
the reader hands a full batch over (`hand_over()`) and, if the committer
is still busy with the previous one, waits for it first (`drain()`), so
batches still commit one at a time in binary log order with the applied
position in the same DuckDB transaction (exactly-once recovery unchanged).
Everything the reader writes itself waits for the batch in flight first:
a large transaction applied in pieces, replicated history requests, DDL
(refresh, stale mark), the flush at stop. "idle" (and
`duckdb_offload_wait_applied`) now also means no batch in flight; state
"committing" covers the wait for it. The lag counts from the oldest
transaction of the batch in flight until it is committed. The binlog
purge guard moves from the committer (its own mutex). A failed commit
stops the applier with the committer's error, as before.

New status: `duckdb_apply_time_wait_commit_us` (the reader waiting for
the committer: with it, the time is mostly committing) and
`duckdb_apply_batch_memory_max` (estimated bytes of the largest batch
committed). Reading time is now the pass minus the reader's own waits and
writes (`m_reader_busy_us`), not minus the commit time the committer
spends beside it.

Measured on the release build (`/opt/mysql_instances/clio_bench`, same
workload as 11g, glibc, 11g and 11h alternated run by run,
`11h-2026-12-16.txt`). DuckDB commit time varied again (90 to 256 us per
transaction, checkpoints), so we compare the wall time with the sum of
read, write and commit:

| Run | trx | wall | read + write + commit | wall / sum | trx/s |
|---|---|---|---|---|---|
| 11g | 58,776 | 19 s | 18.6 s | 1.02 | 3093 |
| 11h | 78,913 | 31 s | 39.9 s | 0.78 | 2546 |
| 11g | 80,502 | 40 s | 38.7 s | 1.03 | 2013 |
| 11h | 74,033 | 27 s | 34.4 s | 0.78 | 2742 |

At a similar commit cost (about 255 us per transaction) 11h catches up
26% faster (2546 against 2013 trx/s). The wall time is now about reading
plus waiting for the committer (14.5 + 13.0 s, 13.7 + 9.8 s): the DuckDB
commit is the limit, mostly checkpoints (`checkpoint_wal_size` 16 MiB by
default, a checkpoint at almost every large batch; a 1 GB threshold
measured 2026-12-16 cut commit time by about 40%, part of it deferred:
proposed as `duckdb_checkpoint_threshold`, DWL-12). Reading costs about
11% more per transaction (166 to 185 us), the committer working beside
it. `duckdb_apply_batch_memory_max` was about 1.0 GB on these runs
(batches of up to 16,000 transactions at scale 16, about 3 KB per tpcc
row); with the overlap two batches can be in memory at once, about 2 GB
at the peak: resource governance (DWL-12) should bound the batch by
memory, not only by transactions and rows.

Tests: unit tests 51; new MTR `apply_overlap` (debug point
`duckdb_hold_committer`: the reader reads ahead while the applied
position is held; 20 order-dependent updates equal InnoDB; a FORCED query
waits for both batches; DDL read while a batch is in flight; killed with a
batch in flight and the next one read); the 34 apply-path, crash,
history-request and binlog tests pass.

### 11g: read path without copies (2026-12-15, branch `duckdb-beta-dwl11`)

From the reader profile (below): rows are moved, not copied, from the
decoder to the transaction's change set and on to the batch
(`TableChanges::insert(Row &&)`, `update(before, Row &&after)`,
`merge(TableChanges &&)`: a key new to the batch moves over as a whole map
node); `KeyChange::key_row` keeps only the key values, in primary-key
order; the change set is an `unordered_map` on the exact binary key;
`BatchTable::info` is a `shared_ptr<const TableInfo>` instead of a copy per
transaction; decoded Table_maps are kept across transactions by table id
and reused while the event's names, column types and metadata bytes are
identical (`cached_table_info()`).

Measured on the release build (`/opt/mysql_instances/clio_bench`, SSD,
sysbench-tpcc 2 tables scale 2, 64 threads for 90 s with the applier off,
then the catch-up), the committed code and 11g alternated run by run
(`ab-2026-12-15.txt`). Backlog size (58k to 93k transactions) and DuckDB
commit time (5 to 23 s) varied between runs whatever the build, so we
compare reading time per transaction:

| Build | glibc | tcmalloc_minimal |
|---|---|---|
| committed code | 272, 262 us | 165 us |
| 11g | 157, 169 us | 108 us |
| change | -38% | -35% |

Writing per transaction is unchanged (52 to 70 us). With glibc, 11g reads
as fast as the old code with tcmalloc; the allocator still helps (about a
third less reading). Not done: collation weights computed only for rows
that survive the collapse (about 4 points of the profile). The commit time
swings (DuckDB checkpoints, to verify) are for the overlap step.

Tests: unit tests 51 (NewKeysMove, KeyRowHoldsKeyColumns; key_row
expectations now key-only), MTR apply path (20 tests) unchanged.

### Bug fix: the applier keeps the binary logs it needs (2026-12-15, branch `duckdb-beta-dwl11`)

Found while measuring 11g: `FLUSH BINARY LOGS; PURGE BINARY LOGS BEFORE
NOW()` while the applier was caught up stopped it on a "gap" (binlog.000002
"purged before it was read", although it had read the whole file; only the
Rotate event was left) and asked to reload all 18 tables. The same purge
while the applier was behind, or a binary log expiry on a quiet server,
lost what it had not read; after a crash it resumes from the applied
position, whose file could be gone.

The reader now registers the binary log of the applied position with the
server (`MYSQL_BIN_LOG::register_log_info()`, as dump threads and SHOW
BINLOG EVENTS do): PURGE and expiry stop at that file (warning 1867, error
log "being read by thread number 0"). It follows the applied position at
each commit (the new file registered before the old one is released) and
is released when the reader stops (`duckdb_enable = OFF`, shutdown). In
error state the files stay (Marco: until the data is verified and the
applier is OK; freeing them is the DBA's call). MTR `applier_purge` (fails
on the old code: applier_not_running); `applier_gap` makes its gap with the
applier off.

### Reader profile and bug fix: an exact collapse key (2026-12-15, branch `duckdb-beta-dwl11`)

Profile of a catch-up on the local release build (9.7.4, throwaway
instance, sysbench-tpcc 2 tables scale 2, 64 threads for 90 s with the
applier off, then `duckdb_enable = ON`): 68,294 transactions in 45 s
(about 1,520 trx/s); read 30.2 s, write 6.5 s, commit 8.0 s. `perf record
-e cpu-clock:u` (no call graphs on this machine), self time: the reader
thread holds 65% of the samples. Of all samples, malloc / free take about
27 points (about 40% of the reader), the per-key `std::map<std::string,
KeyChange>` about 10, collation weights computed at decode about 4.4, the
Table_map parsed again for every transaction about 2.5, the event CRC
about 1.9. The cause: each row is copied twice into a transaction's
change set (`key_row`, `live_row`), copied again by `merge()` into the
batch, and keyed by a text built with `to_string()`.

The profile showed a bug, fixed first as its own step: the collapse key
was a text different keys could share. BINARY / VARBINARY values gave
only their length (`x(16 bytes)`), DOUBLE kept 6 decimals, composite
text keys had no escaping. Two inserts of such keys in one change set
stopped the applier ("duplicate insert of key"); two deletes lost the
second one, leaving a row in DuckDB that InnoDB no longer had (reproduced:
InnoDB 3, DuckDB 2, 3). `TableChanges::key_of()` now encodes each key
value exactly (a kind byte, the value's bytes, strings with their length;
DOUBLE -0 as 0, as InnoDB compares); `readable_key()` keeps the old text
for messages and the debug log. Text keys keep their rule (the bytes of
the row image). MTR `apply_collapse_key`, unit tests `DuckdbChangesKey`.

`duckdb_apply_time_read_us` was added only when a read pass ended, and a
pass can last a whole catch-up (it stayed flat for 45 s, then jumped):
reading time is now added at each batch commit inside the pass too.

Next, 11g (read path): rows moved instead of copied (decode to change
set to batch), the binary key in a hash map, `TableInfo` cached per table
id while the Table_map bytes are identical, weights computed only for rows
that survive the collapse (540k changes became 254k rows written in the
first run); then measured again before the overlap of reading with
writing and 11e.

### 11c-2 (2026-12-15, branch `duckdb-beta-dwl11`)

A rebuild after DDL runs on the applier's refresh worker (one thread, a
FIFO queue, its own DuckDB connection and session-service attachment);
the reader goes on with the other tables.

- The reader records the table as `refreshing` in `lake.__mysql.tables`
  (durable, with the column renames and the purge range of 11c-1) after
  committing the batch before the DDL, then queues it. In memory the
  table is `refresh_pending` + `refreshing`: not usable, so the reader
  skips its row events. Nothing is lost: the internal SECONDARY_LOAD holds
  MDL_SHARED_NO_WRITE from before its position P until its registry write,
  so each change of the table is before P (in the load) or after the
  registry knows P (applied by the load-position rule). No events are
  kept in memory (the design note's buffer is not needed).
- Changes in place (11d) and attribute updates stay on the reader. A
  change in place is now asked "in place only": if the copy needs a
  rebuild, the load changes nothing (`rebuild_needed()`) and the reader
  queues the rebuild.
- A later DDL or RENAME on a table with a refresh queued or running
  waits for it (the server cannot run it before the load ends anyway; the
  wait covers the worker's bookkeeping). A replicated history request
  waits for every refresh; a local one waits up to
  `duckdb_history_request_wait_timeout`.
- Queries: refusal `table_refreshing:<table>` (LIVE: InnoDB answers;
  FORCED: "The DuckDB copy is being refreshed after a DDL"); FULL waits up
  to `duckdb_offload_wait_timeout_ms`, then fails. `duckdb_ddl_wait_refresh`
  waits for the worker too. `duckdb_check_copy()` and resyncs answer at
  once (`wait_for_applier(..., own_table)` reads the registry).
- A copy unloaded or dropped while queued is not loaded again (the load
  refuses a refresh request without a copy).
- Restart: tables left `refreshing` are queued again when the reader
  starts; a refresh the reader meets again (same DDL position) keeps its
  recorded renames instead of composing them twice.
- Status: `duckdb_apply_refresh_queue`, `duckdb_apply_time_refresh_worker_us`
  (apart from `_time_refresh_us`, which the reader's read time is computed
  from). I_S `STATE` is `REFRESHING` while queued or running.
- MTR `refresh_async` (worker held by `duckdb_hold_refresh_worker`, crash
  point `duckdb_crash_refresh_queued`); `crash_load` covers a kill inside
  the worker's load.

### 11b (2026-12-14, branch `duckdb-beta-dwl11`)

While the applier is behind (more committed binary log than read), a
batch closes on size only, and the size limits double after each batch
up to 16 times `duckdb_apply_batch_max_trx` / `_rows`
(`BinlogReader::kMaxBatchScale`); a batch stays open at most 16 times
`duckdb_apply_batch_max_delay_ms`, so DuckDB still moves on when the
backlog grows slowly. Caught up (nothing more to read), the configured
limits and delay apply again. New status variable
`duckdb_apply_batch_scale` (1 to 16). The defaults stay as they are:
caught up they give fresh data, behind they grow to 16,000 transactions
/ 1,600,000 rows per batch, more than R5's 4,768 transactions. Pieces of
a large transaction keep the configured `_max_rows`. MTR
`apply_batch_scale`.

Changed from the design note: no memory check of the batch (the cap of
16 bounds it: at R5's 28 rows per transaction a full batch is about
450,000 rows).

### Bug fix: a check or a resync and a refresh waiting for each other (2026-12-14)

Found while testing 11c-1. `duckdb_check_copy()` (DWL-10 10c) and the
resync of a history copy (DWL-3 3b) wait for the applier while they hold
the table's metadata lock (the load's). When the applier reached a DDL on
that table, its refresh waited for that lock: both waited, the applier
stopped for every table, until the check's 600 s or the resync's 60 s
ran out. `wait_for_applier()` now takes the caller's table
(`own_table`) and returns `REFRESHING` as soon as the reader's state is
"refreshing" that table (set before the refresh asks for the lock): the
check answers "the binlog applier is refreshing the copy after a DDL:
nothing compared ...", the resync fails with the same reason, the lock
is released and the refresh goes on. Tests: MTR `check_copy` (both cases,
applier held by a debug point); `history_refresh_purge` now waits for
its refreshes (counter) and the check instead of `wait_applier.inc`
(360 s to 180 s).

### 11c-1, bug fix (2026-12-13, branch `duckdb-beta-dwl11`)

Found while designing 11c: a refresh after DDL of a history copy lost the
rows purged between the DDL and the refresh's load. They were no longer
in InnoDB, the old copy never received the purges, and the applier
skipped them afterwards (before the load position). The window is short
when the applier keeps up, the whole lag when it is behind, and the
refresh's whole wait when it waits for a `RENAME TABLE`. Reproduced on
the debug build (rows 1 and 2 purged after a `MODIFY`, gone from FULL
scope).

Fix: the load of the refresh reads the binary log from the DDL to its own
position (`BinlogReader::purged_rows()`) for the table's purge
transactions, under every name the table had since, and appends their
row images (the full last version, weights and ENUM indexes from the
decoder) as archived rows to the build table in T1
(`append_archived_rows()`, the applier's own append, NULL for a column a
later DDL added). Writes on the table are blocked during the load, so
nothing after its position concerns it. Where the copy stopped being
applied travels with the refresh request (`RefreshFrom`); a refresh that
waits for a RENAME keeps it in the registry (`pending_from`, new by
migration), and each RENAME of the waiting table adds its new name. A
binary log already purged fails the refresh (the copy becomes stale, its
archived rows kept), never a silent loss.

Tests: MTR `history_refresh_purge`; unit test
`DuckdbDdl.EncodeDecodeRefreshFrom`. Found on the way, for a next step:
`duckdb_check_copy()` on a table whose refresh the applier is about to
run waits for the applier while holding the table's metadata lock, which
the refresh needs: both wait, and the applier stops for every table.

Fixed 2026-12-14 (Marco, `duckdb_load --threads=10` in sysbench-tpcc):
loads running at once into a database without a lake schema failed with
"Catalog write-write conflict on create": each created the schema inside
its load transaction and DuckDB commits only the first. The schema is now
created in a statement of its own before the load transaction (a loser of
the race tries again and finds it); a RENAME TABLE into another database
does the same. MTR `parallel_load`.

### 11a (2026-12-13, branch `duckdb-beta-dwl11`)

Fixed 2026-12-14 (Marco saw `duckdb_apply_batches` 0 with
`duckdb_apply_last_batch` `0,0,19` on thebeast): the commit of the
applied position alone updated `duckdb_apply_last_batch` but not the
batch count. It is not a batch: neither is updated now (its time stays in
`_commit_us`). MTR `apply_timings`.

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

Run procedure for thebeast (Marco): `tests_to_run/DWL-11-apply-test-plan.md`
(six runs: 64 and 512 threads, three batch sizes, one with purges; what
to send back; how we read it).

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

### 11d (2026-12-13, branch `duckdb-beta-dwl11`)

As designed above, per statement:

- `parse_ddl()` (`duckdb_ddl.cc`) lists the column clauses of an ALTER
  TABLE as `ColumnOps` (ADD / DROP / RENAME / MODIFY; `CHANGE a b` is a
  rename plus a modify) when every clause that changes the copy is one of
  them; index and option clauses are ignored as before, anything else
  (a parenthesized `ADD (...)`, a primary key, `CONVERT TO`, an attribute
  change, partitions, `ENGINE`) gives no ops: a refresh. Unit test
  `DuckdbDdl.InPlaceCandidates`.
- The load records the definition of each column in the registry
  (`lake.__mysql.tables.column_defs`, added by a migration): DuckDB type,
  MySQL type as `SHOW CREATE TABLE` writes it (lengths, unsigned, ENUM /
  SET values), nullability, auto_increment, collation, generated
  expression (`column_signature()` in `duckdb_load.cc`).
- The binlog reader passes the ops to the internal SECONDARY_LOAD;
  `change_in_place()` applies them to the recorded definitions and goes
  on only if the result equals the open table's columns and primary key
  (names compared as MySQL does, case-insensitively). An added column must
  have a constant default (no auto_increment, expression or
  `CURRENT_TIMESTAMP` default, no generated column, not `NOT NULL`
  without a default). Then, in one DuckDB transaction under the apply
  mutex: the ALTERs (weight and ENUM index columns with their column),
  the defaults (the default record converted by the load's own
  `store_row()` into a one-row temporary table, then one UPDATE of the
  live rows), the registry row (`column_defs`, `pk_columns`,
  `weight_columns`). The load position is kept. A DuckDB error rolls back
  and refreshes; a KILL fails as a refresh would.
- Status variable `duckdb_apply_ddl_in_place`; log lines "changed <t> in
  place (<n> column changes) in <s> s" and "DuckDB copy of <t> changed in
  place after DDL". Crash point `duckdb_crash_in_place` (before COMMIT).
- Copies loaded before 11d have no `column_defs`: their first column
  change is a refresh, which records them.

Tests: MTR `ddl_in_place` (8 statements in place with 0 refreshes, 5
refresh cases, a history copy, the reader held behind two ALTERs);
`crash_load` (its DDL refresh case now changes a type, so that it still
refreshes, and a change in place killed before its commit is made again
after the restart); `super_read_only` (the ADD COLUMN on its history
table is now in place: refreshes 1, in place 1). Found on the way: an
ENUM in latin1 made the registry INSERT invalid UTF-8; the signature is
built in UTF-8 (`offload_enum` caught it).
