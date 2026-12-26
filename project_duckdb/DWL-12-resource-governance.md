# DWL#12: Resource governance

Affects: Percona Server 9.7 — Status: done 2026-12-21 (created 2026-11-28, design 2026-12-17, branch `duckdb-beta-dwl12`, merged into `duckdb-beta`) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

DuckDB runs inside mysqld: a runaway analytical query must never hurt the
OLTP workload or the server. Bound memory, threads and concurrency per
query and overall, and keep short queries responsive when heavy ones run.

### CURRENT STATE

Global limits exist: `duckdb_memory_limit`, `duckdb_threads`,
`duckdb_max_concurrent_queries` (query slots, 2026-11-27), `duckdb_tmp_path`
for spills, KILL and `max_execution_time`. A DuckDB error at the start of a
query sends it to InnoDB. Missing: a per-query memory limit; at 16 VUsers
(TPC-H SF100, 2026-11-28) short queries (Q2, Q11, Q22) became 2-3x slower
waiting behind heavy ones in the slot queue; the plugin counts the host's
cores (`std::thread::hardware_concurrency()`), not a container's CPU
limit.

## Requirements

1. A per-query memory limit (DuckDB's per-connection settings, or a
   check against `duckdb_memory()` that interrupts a query above it with a
   clear error).
2. Short queries not stuck behind heavy ones: for example a second queue
   for queries with a low cost estimate, or slots weighted by the
   optimizer's cost (the user decides with the 16-VU results).
3. DuckDB out of memory during a query: a clean error (or InnoDB, before
   rows were sent), never a crash; tested.
4. Container-aware defaults: CPU count from the cgroup limits, as the
   server's `my_num_vcpus()` does.
5. Per-user or per-account limits (optional, GA): offload allowed or not,
   priority.

## Dependent Tasks

- DWL#2 (executor pool), DWL#6 (offload), the query slots of 2026-11-27.

## High Level Architecture

- Requirement 2 from the slot queue of `duckdb_progress.cc` (QuerySlot):
  admission by estimated cost, with the counters per queue in status
  variables and the PMM dashboard.
- Requirement 4: use the server's `my_num_vcpus()` instead of
  `hardware_concurrency()`. Checked in step 7: `my_num_vcpus()` counts the
  CPU affinity only, not the cgroup CPU quota; we take the smaller of both.

## Low Level Design

Design note of 2026-12-17, decisions taken with Marco on 2026-12-17 and
2026-12-18.

### Requirement 1 replaced: a memory gate, not a per-query limit

DuckDB has one `memory_limit` for the whole database and no per-query or
per-connection limit, so an exact per-query limit is not possible. What
uses memory in a query is operator state inside DuckDB (hash join build
sides, aggregates, sorts); most of it spills to `duckdb_tmp_path` above
the limit, the rest fails with an out-of-memory error (requirement 3).

Results already stream to the client chunk by chunk
(`duckdb_execute_prepared_streaming`). The whole result is held in memory
only when an error must be caught before the first row is sent: the
grouped-spelling check, the unsigned subtraction check, and DECIMAL
results above 38 digits with `duckdb_decimal_overflow` FALLBACK or ROUND.
We keep these, document them and count them in a status variable.

Instead of a per-query limit, the plan was to gate admission: before a
heavy query (next section) starts, read DuckDB's memory in use and make it
wait above a share of `duckdb_memory_limit`. Measured and parked
(2026-12-19, Marco): the cached table blocks fill most of the limit, so
the gate would have to count operator memory only; with 4 TPC-H streams
operators peaked at 34% of the limit and nothing ran out of memory; a
gate reads memory before the query allocates, so it guarantees nothing;
the heavy lane already caps heavy queries, and step 3 makes out of memory
a clear refusal with an applier retry. Measurement, reasons, the signal
to revisit and the design sketch: DWL#26 item 1.

### Requirement 2: two lanes (decided 2026-12-18, done in step 2)

Of the `duckdb_max_concurrent_queries` running queries,
`duckdb_short_queries_reserved` are kept for short queries (default 1,
at most the limit - 1; with a limit of 1 there are no lanes). Heavy
queries run in the other places; short queries in any free place. The
default was half at first (Marco, 2026-12-18: heavy queries keep enough
room to run in parallel); the 16-stream run showed that half doubles the
total time and 1 costs 7%, so the default became 1 (Marco, 2026-12-18). The lane only decides
who may start: every running query uses all of DuckDB's threads, so fewer
heavy queries at once is not less CPU for them. An earlier idea, heavy
queries borrowing a free short place one at a time while one place stays
free, comes down to the same single number and was dropped.

The lane of a statement, in this order:

1. `duckdb_query_lane` = SHORT or HEAVY: session, global, or a SET_VAR
   hint. No privilege (Marco, 2026-12-18).
2. Its shape ran before: short when the average time of its earlier runs is
   below `duckdb_short_query_time` (500 ms). The shape is MySQL's statement
   digest (values replaced by '?', IN lists folded) and the current
   database. The shapes are kept within `duckdb_lane_history_size` bytes
   (Marco, 2026-12-18: a memory size is a clearer resource number than a
   count; 1 MB by default). We count what the list and hash map allocate
   (nodes and bucket array, through a counting allocator; malloc's own
   overhead not counted), status `duckdb_lane_history_bytes`: 121 bytes
   per shape measured, 1 MB holds 8,628; least recently used dropped,
   at once when the variable is lowered. The time is from
   admission to the end of the statement (how long it holds its place),
   each new run counting for 30% of the average. A digest truncated by
   `max_digest_length`, or none, means no shape. Prepared statements have
   one (MTR). Unlike the query cache this is per shape, not per text, never
   invalidated by writes, and one lookup per offloaded query.
3. First time seen with `use_secondary_engine = ON`: the cost of the InnoDB
   plan, kept by the pre-prepare hook, against `duckdb_short_query_cost`
   (0, the default: not used; the cost grows with the data).
4. Otherwise heavy: with FORCED and in FULL scope MySQL skips the InnoDB
   plan (`sql_base.cc`, `open_secondary_engine_tables`) and costs the plan
   it makes for DuckDB as if the tables had no indexes (TPC-H Q2: 10^22),
   useless. Getting the InnoDB plan in FULL scope would mean marking the
   statement secondary-only later than `duckdb_guard` does, which opens
   paths (transactions, `use_secondary_engine = OFF`) where a FULL query
   runs on InnoDB with live rows only: rejected (Marco, 2026-12-18).

DuckDB's own estimate was measured as an alternative (step 1b) and
rejected: it predicts worse and costs a second DuckDB planning.

### Who runs and who waits: performance schema stages

Decided 2026-12-17 (Marco): stages, not a new INFORMATION_SCHEMA table.
The plugin already registered `stage/duckdb/waiting for query slot` and
`stage/duckdb/running query in DuckDB` (`duckdb_progress.cc`); DBAs and
PMM read the performance schema, and `sys.processlist` shows the current
stage and its progress. The stages become:

| Stage | When |
|---|---|
| `waiting to run in DuckDB (short lane)` | a short query waits (done, step 2) |
| `waiting to run in DuckDB (heavy lane)` | a heavy query waits (done, step 2) |
| `running query in DuckDB` | running (no progress figure: moved to DWL#20 as optional, 2026-12-19) |

Time in each stage comes from the stage timer; totals per stage from
`events_stages_summary_*`. Needs the `stage/duckdb/%` instruments and the
`events_stages_current` consumer enabled (off by default; documented, as
HOWTO does for the load stages). What stages cannot carry: the cost per
query, written to the optimizer trace with the lane decision; and memory
per query, which DuckDB does not report (total in use and the limit are
status variables). Per-lane counters (running, admitted, waits, wait time)
and the history hits, misses, entries and bytes are status variables. A
progress figure in the running stage was measured and moved to DWL#20
(optional, low priority; Marco, 2026-12-19). An INFORMATION_SCHEMA table
can come later if a view without the performance schema is needed.

### Other items

- **`duckdb_checkpoint_threshold`** (decided): DuckDB's
  `checkpoint_threshold`, "the WAL size threshold at which to
  automatically trigger a checkpoint" (v2.0.1 `settings.hpp`), a global
  setting: a global, dynamic plugin variable, applied in the check
  callback like `duckdb_memory_limit`. Done in step 5 (2026-12-19):
  default 256 MiB after measuring (Marco), not DuckDB's 16 MiB.
- **`duckdb_apply_batch_max_bytes`**: a batch closes when its buffered
  rows would exceed the cap (before: only transactions, rows and delay;
  `duckdb_apply_batch_memory_max` shows the peak). Done in step 6
  (2026-12-20): default 1 GiB after measuring (Marco).
- **Requirement 4**: `my_num_vcpus()` instead of
  `std::thread::hardware_concurrency()`, and the cgroup CPU quota. Done in
  step 7 (2026-12-20).
- Requirement 5 (per-account limits) stays at GA.

### Step 1 result: the cost estimate as the lane criterion (2026-12-17)

TPC-H SF10 on the bench instance (release build, `duckdb_threads=4`,
`duckdb_memory_limit=4G`): MySQL's cost (`Last_query_cost`, the
`thd->m_current_query_cost` the offload decision reads) against DuckDB's
time, each query alone, best of 3. Table:
`perf/results-2026-12-17-dwl12-cost-vs-time.txt`; scripts: `perf/dwl12`.

- Cost and time agree only loosely (rank correlation 0.4).
- No heavy query looks short: the five above 1 s (Q1, Q9, Q10, Q13, Q18)
  all cost 5 million or more. With a threshold near 3 million the short
  lane gets only fast queries (Q19, Q2, Q16, Q11, Q22, Q3), among them
  Q2, Q11 and Q22, the queries slowed at 16 streams at SF100.
- The error goes the other way: fast queries with a high cost (Q6, Q15,
  Q17, Q4, ...) stay in the heavy lane and wait as they do today.
- The cost grows with the data (about 10x from SF10 to SF100), so
  `duckdb_short_query_cost` has no universal default.

Decision (Marco, 2026-12-17): lanes on the cost estimate; the 16-stream
run of step 2 confirms it. Revised 2026-12-18 (next section): the cost is
known only with ON, so the lane comes first from the measured time of
earlier runs, the cost only for a first run.

### Step 1b: DuckDB's estimate and the secondary plan cost (2026-12-18)

- The cost MySQL gives the plan it makes for DuckDB (`Last_query_cost`
  after a FORCED run) is useless: 10^9 to 10^27, no relation to the time
  (no indexes in its model of the DuckDB tables).
- DuckDB's estimate (sum of the estimated rows of every operator, from the
  plugin's EXPLAIN notes; script `perf/dwl12/duckdb_estimate.sh`) predicts
  worse than the InnoDB cost (rank correlation 0.35 against 0.4) and in
  the wrong direction: Q13 (1.2 s) has one of the smallest estimates, Q1
  (1.2 s) sits among the short queries. Rows counted miss the cost per
  row (Q13's LIKE on 15 million comments, Q1's eight aggregates).
- Getting it means a second DuckDB planning: 4 to 16 ms per query
  (DuckDB 2.0.1, SF1, best of 5), 11% of the 22 queries' run time; on
  Q11 (58 ms at SF10) a quarter of its time.

### Steps

1. Measurement: MySQL's cost and DuckDB's time for the 22 TPC-H queries
   (bench instance, release build). Done 2026-12-17.
2. Two lanes, the lane choice (hint, history of shapes, InnoDB cost), the
   stages, status variables; MTR `query_lanes`. Code done 2026-12-18;
   TPC-H at 16 streams done 2026-12-18
   (`perf/results-2026-12-17-dwl12-cost-vs-time.txt`): with 1 kept,
   Q2, Q6, Q11 stay close to their solo times (worst 0.84 s, against up
   to 17 s with lanes off), total 121 s against 113 s without lanes and
   261 s with half kept; history 353 hits, 0 misses. Default changed to 1. Progress in the running stage: measured,
   moved to DWL#20 as optional (2026-12-19).
3. Out of memory (requirement 3). Done 2026-12-19. Queries already
   became a refusal before the first rows (T2, 2026-11-23), tested only
   with a simulated error. Measured: with a small limit DuckDB really runs
   out of memory for operators that cannot spill, or not entirely
   (COUNT(DISTINCT) per group, string_agg / GROUP_CONCAT, median, window
   functions; sorts and plain GROUP BY spill). On the bench (SF10, 256 MB):
   `SELECT l_returnflag, COUNT(DISTINCT l_comment) FROM LINEITEM GROUP BY
   1` fails ("failed to pin block of size 256.0 KiB") after 23 s, the same
   without GROUP BY spills and finishes in 52 s. Found: the applier shares `duckdb_memory_limit`, and a
   batch commit that ran out of memory stopped it in `error:` state (MTR,
   2 MB: "TransactionContext Error: Failed to commit: could not allocate
   block of size 256.0 KiB"), so a heavy query could stop replication into
   DuckDB. Done:
   - `is_out_of_memory_error()` (duckdb_lake): DuckDB's "Out of Memory
     Error" and its buffer manager's messages, also wrapped (at COMMIT
     DuckDB reports them as a TransactionContext error). Errors cross the
     executor thread as text, so the check is on the text.
   - Queries: reason `out_of_memory: DuckDB ran out of memory
     (duckdb_memory_limit = N MB): raise it, or run fewer heavy queries at
     once (...)` plus DuckDB's first line, at prepare and execution;
     after rows were sent the same text as the error. Counter
     `duckdb_offload_out_of_memory`. ON: InnoDB answers; FORCED and FULL:
     the error.
   - Applier: the committer commits the same batch again (it is const, the
     DuckDB transaction was rolled back, data and applied position commit
     together: exactly once) after 1, 2, 4, 8, 16, then every 30 s; state
     `waiting for DuckDB memory (retry N in S s): ...`, a warning per
     retry, counter `duckdb_apply_out_of_memory_retries`. A stop
     (`duckdb_enable = OFF`, shutdown) ends the wait (stop() wakes the
     committer); the batch is read again at the next start. Other errors
     still stop the applier.
   - MTR `query_out_of_memory` (debug keyword `duckdb_small_memory_limit`
     allows limits below 256 MB): 8 MB, COUNT(DISTINCT) answered by InnoDB
     with ON, the reason with FORCED, MAX still in DuckDB; 2 MB, the
     applier waits for memory, OFF during the wait, then ON: caught up;
     again 2 MB, the limit raised: the retry commits; DuckDB and InnoDB
     equal (count and sum). `offload_exec_errors` re-recorded (the
     simulated error now has the `out_of_memory` reason).
   Not changed here: large transactions the reader applies itself (retried
   since step 6b) and the refresh after DDL (refresh worker, its own error
   handling, no retry on out of memory).
4. Memory gate on the heavy lane: measured, not built (Marco,
   2026-12-19); parked in DWL#26 item 1.
5. `duckdb_checkpoint_threshold`. Done 2026-12-19.
   - DuckDB checkpoints inside the commit that finds its WAL above
     `checkpoint_threshold` (v2.0.1 default 16 MiB; the decision is taken
     from the WAL size before the commit's own writes, so a large batch
     crosses the threshold and the next commit pays). There is no
     background writer, and a checkpoint holds DuckDB's checkpoint lock
     exclusively: every write transaction takes it shared at its first
     write (`duck_transaction.cpp`), so no write runs during a checkpoint,
     wherever it is started. A commit with updates does not checkpoint
     while another DuckDB transaction is open.
   - Code: `duckdb_checkpoint_threshold` (global, dynamic, 1 MiB to 64 GiB,
     default 256 MiB), set at open through `duckdb_set_config` and in the
     check callback with `SET checkpoint_threshold`; status
     `duckdb_wal_bytes` (a `stat` of `repository.duckdb.wal` under its own
     small lock, so SHOW STATUS never waits behind a `duckdb_enable` open
     or close). Dashboard panel "DuckDB WAL and checkpoints".
   - Measured on the bench (`perf/results-2026-12-19-dwl12-checkpoint.txt`,
     scripts `perf/dwl12/ckpt_bench.sh`, `ckpt_crash_restart.sh`;
     sysbench-tpcc catch-ups, a desktop session on the same machine made
     runs vary by up to 30%): a checkpoint costs seconds almost whatever
     the WAL size (2-10 s at 16 MiB, about 6 s at 300 MB, 19.6 s at
     990 MB), CPU in DuckDB's string compression. Steady state over 140-200
     thousand transactions: 16M about 12 checkpoints, commit 311 us per
     transaction, longest 9.6 s; 256M 2 checkpoints, 172 us, longest 6.5 s;
     1G one 19.6 s checkpoint and 307 us. Costs of 256M: DuckDB memory
     about 460 MB in use against 190 MB (changes not checkpointed stay in
     memory), clean shutdown about 5 s longer, restart after a crash about
     4-5 s longer (WAL replay about 60 MB/s). Default 256 MiB (Marco,
     2026-12-19), with the rule in HOWTO: at most about an eighth of
     `duckdb_memory_limit`.
   - The size of the file is not the cost: in plain DuckDB on a copy of the
     4.4 GB repository a checkpoint after 2000-20000 scattered updates
     takes 0.03-0.17 s; the applier's batches over all tpcc tables are.
     The DWL#11 plugin gave the same numbers: not a regression.
   - With two TPC-H streams in DuckDB during a catch-up the checkpoints
     still ran between queries (WAL max 21 MB at 16M); with 16 streams to
     check again in the 16-stream run.
   - A checkpoint thread in the plugin (commits never checkpoint, a thread
     runs `CHECKPOINT` between batches and when idle) was designed and not
     built (Marco, 2026-12-19): the checkpoint still stops the applier's
     writes wherever it runs, so the thread would only overlap it with
     reading; parked in DWL#26 item 4.
   - MTR `checkpoint_threshold`; `duckdb_plugin` re-recorded (one more
     variable).
6. Batch memory. Done 2026-12-20.
   - 6a, `duckdb_apply_batch_max_bytes` (global, dynamic, 0 to 64 GiB,
     0 = no cap, default 1 GiB). The reader adds an estimate per decoded
     change (the estimate of `duckdb_apply_batch_memory_max`: row vectors
     and string buffers, plus a fixed cost per key), to the transaction and
     to the batch. The estimate does not shrink when changes to one key
     collapse, so when it reaches the cap the reader counts the batch
     exactly (a walk of its changes) and acts only if the exact size is
     within 10% of the cap: the walks stay few. Before a transaction
     would take the batch past the cap, the batch is handed to the
     committer (no drain: reading and committing still overlap); a single
     transaction past the cap is written in pieces of about that size, as
     one past `duckdb_apply_batch_max_rows`. The cap does not scale with
     `duckdb_apply_batch_scale`: it is a memory bound. Status
     `duckdb_apply_batches_closed_by_bytes`.
   - First version without the exact count: the estimate overcounted
     collapsed keys (cap 512M gave real batches of 286 MB, 256M of 144 MB)
     and the extra commits cost throughput on the tpcc catch-up (cap 0
     1672 trx/s, 512M 1300, 256M 961).
   - Measured with the exact count (bench, tpcc catch-up of about 40,000
     transactions, runs alternated 0 / 1G / 512M / 512M / 1G / 0): cap 0
     1385 and 1754 trx/s, largest batch 955 and 787 MB; 1G 841 and 1570
     trx/s, no batch closed by the cap (same code path as no cap: the
     spread is the machine's noise); 512M 783 and 1166 trx/s, batches
     462 MB. mysqld RSS 5.0-5.3 GB with every cap. The noise hides any
     cost of 512M; at 1 GiB the cap never closes a tpcc batch, so it
     costs nothing there by construction and still bounds wide rows.
     Default 1 GiB (Marco, 2026-12-20). Sizing rule in HOWTO: mysqld
     memory about buffer pool + `duckdb_memory_limit` + twice the cap.
   - 6b, a large transaction that runs DuckDB out of memory (its pieces
     stay in one DuckDB transaction, held in memory until it commits) no
     longer stops the applier: DuckDB rolled it back, the reader waits
     (1, 2, 4, 8, 16, then every 30 s, as step 3), with the state
     `waiting for DuckDB memory (retry N in S s): large transaction
     <gtid>: <error>` (state code 7) and a warning per retry, counted in
     `duckdb_apply_out_of_memory_retries`, then reads the transaction
     again from the applied position (its start: the batch before it was
     committed before the first piece). A failed piece or COMMIT closes
     the DuckDB transaction at once, so the reader marks the transaction
     (`in_pieces`) when its first piece opens it and tests that mark.
     Cost: nothing on the normal path (a test after an error only).
   - MTR `apply_batch_bytes` (20 KB rows, a 512 KB cap with the reader
     held: batches closed by bytes, largest batch at most the cap plus 64 KB;
     one transaction of 100 rows in at least 3 pieces; cap 0 closes
     nothing; InnoDB and DuckDB equal) and `apply_large_out_of_memory`
     (debug, 2 MB limit: an INSERT of 20,000 rows and a DELETE of them
     wait for memory, state code 7, retried; with the limit raised, or
     after OFF / ON, the copy equals InnoDB). `duckdb_plugin`
     re-recorded (one more variable).
7. CPUs available. Done 2026-12-20.
   - Found: in this tree `my_num_vcpus()` (`components/library_mysys`)
     counts the CPU affinity (`sched_getaffinity`: cpusets, `taskset`,
     `docker --cpuset-cpus`), then `sysconf`; it does not read the cgroup
     CPU quota (`docker --cpus`, Kubernetes CPU limits), which DuckDB reads
     for its own defaults (`cgroups.cpp`, not the affinity). mysqld does not
     export `my_num_vcpus()` to plugins.
   - Code: the plugin links `library_mysys` (as the thread_pool plugin
     does) and initializes its copy with the server's `container_aware`
     (read through `mysql_system_variable_reader`; a debug build asserts
     without it). `duckdb_cpus.cc` reads the quota: cgroup v2 `cpu.max`
     or v1 `cpu.cfs_quota_us` / `cpu.cfs_period_us`, from the path in
     `/proc/self/cgroup` up to the root, the smallest, rounded up (1.5 CPUs
     count as 2, as in DuckDB); the walk also covers a quota on a parent (a
     Kubernetes pod) and a container without its own cgroup namespace.
     CPUs available = min(affinity, quota), counted once at plugin init.
     The quota applies whatever `container_aware` says (Marco, 2026-12-20):
     DuckDB applies it anyway, and the count only sizes our defaults and
     limits. It bounds `duckdb_threads` and `duckdb_executor_threads` and
     sizes their automatic values (`duckdb_executor_threads` 0, and
     `duckdb_max_concurrent_queries` 0 = max(2, CPUs / 4)). Startup log:
     `N CPUs available (CPU affinity A, cgroup CPU quota Q): E executor
     threads, C offloaded queries at once`.
   - A configured `duckdb_threads` above the CPUs available is lowered at
     startup instead of refusing to load the plugin (Marco, 2026-12-20),
     as `duckdb_executor_threads` already was: the new count is smaller
     than the host's inside a container, so a configuration file that
     loaded before could otherwise start the server without the plugin.
     Five warnings per variable, starting with `<variable> LOWERED`: the
     configured value and the value in use (they no longer match), why
     (the CPUs available and their source; more threads only wait, a quota
     throttles the whole server), why not an error, how to remove the
     warning. SET GLOBAL above the count is still refused. Checked:
     `duckdb_threads = 8`, `duckdb_executor_threads = 8` under
     `CPUQuota=300%`: plugin active, both 3, ten warnings, SET 4 refused.
   - Checked on a throwaway instance (8 CPUs): plain 8 (8 executor
     threads); `taskset -c 0-1` 2; `systemd-run --user -p CPUQuota=300%`
     3 (affinity 8); `CPUQuota=150%` with `taskset -c 0-5` 2 (affinity 6,
     quota 1.5 rounded up); `SET GLOBAL duckdb_threads` above the count
     refused each time.
   - Unit tests `DuckdbCpus` (54 in all): `cpu.max` and cfs parsing, the
     walk up the tree (parent quota, namespace, no namespace, v1, garbage).
     MTR cannot set a quota: `duckdb_plugin`, `query_lanes`, `query_slots`
     run unchanged.

8. **Close-out (2026-12-21).** Library check: DuckDB v2.0.1 is the latest
   release, nothing to update. The full suite found one failure,
   `query_lanes` after `offload_functions` on the same server: a server
   that had seen many shapes kept a large bucket array in the shapes'
   index, and lowering `duckdb_lane_history_size` to 300 bytes evicted
   every shape to pay for the empty buckets, the most recent one included.
   `trim()` now shrinks the bucket array first and evicts shapes only if
   the history still does not fit. How many shapes fit in 300 bytes
   depends on the bucket array, so the test checks 1 or 2 entries. Full
   suite after the fix: 91 of 91 (debug build, `--parallel=2`, 57 min);
   unit tests 54 of 54. The
   reference manual (`manual/`, replacing HOWTO) is merged with this
   worklog.

## Test Plan

- TPC-H at 8 and 16 streams (`tpch_spill_check.sh`, HammerDB): short query
  times close to their solo times while heavy ones run; no spill growth.
- MTR `checkpoint_threshold`: the variable reaches DuckDB (WAL emptied at
  the next commit), at open too.
- MTR `apply_batch_bytes`, `apply_large_out_of_memory`: the cap closes
  batches and pieces; a large transaction out of memory is retried and
  the copy stays equal to InnoDB.
- MTR: a query out of memory is refused with the `out_of_memory` reason
  (InnoDB answers with ON), other sessions unaffected; the applier
  retries (`query_out_of_memory`).
- The 16-stream run at a lower `duckdb_memory_limit` counts
  `duckdb_offload_out_of_memory`: the signal for DWL#26 item 1.
- A container with `--cpus=4`: defaults sized for 4 CPUs (checked with
  systemd `CPUQuota`, the same cgroup v2 `cpu.max`, and `taskset`).

## Open points

- Queueing policy for requirement 2: decided 2026-12-18 (two lanes, 1
  kept for short queries by default; lane from the hint, earlier runs, the InnoDB
  cost), see Low Level Design.
- Requirement 1: replaced by the memory gate (decided 2026-12-17), then
  parked in DWL#26 after measuring (2026-12-19).
- Defaults: `duckdb_short_query_time` 500 ms;
  `duckdb_short_queries_reserved` 1 (measured 2026-12-18);
  `duckdb_short_query_cost` 0 (no universal value).
- A short query slowed by a busy server can cross
  `duckdb_short_query_time` and move to the heavy lane: seen in the
  16-stream run (2026-12-18). Q15, Q19 and Q14 (0.41, 0.42, 0.52 s
  alone) averaged 510, 586 and 603 ms after it, even after two solo
  runs, so they stay in the heavy lane. Tried 2026-12-18: record each
  run's fair share (a clock advancing at 1 / queries running). Rejected
  after measuring (run D, `perf/results-2026-12-17-dwl12-cost-vs-time.txt`):
  4 queries at once are only 1.5-2x slower each, not 4x (the session
  threads work in DuckDB too), so heavy queries looked 2-3x lighter, 235
  of 375 went to the short lane and Q2, Q6, Q11 waited up to 11.5 s
  (0.84 s with wall time). A heavy query in the short lane slows every
  short query; a short query in the heavy lane only itself. Decided
  (Marco, 2026-12-18): wall time stays; queries near the limit may move
  to the heavy lane when the server is busy (documented in the manual, Resources: raise
  `duckdb_short_query_time` or use `duckdb_query_lane`).
- Per-account limits: GA, not beta.
- Lanes in PMM (Marco, 2026-12-19: useful, postponed): per lane the
  execution time (counters `duckdb_query_time_us_short` / `_heavy` for
  exact averages, `duckdb_queries_waiting_short` / `_heavy`), min / avg /
  max over the last minute in `INFORMATION_SCHEMA.DUCKDB_LANES` (values
  at the moment of reading, safe with several scrapers), a "Lanes" row
  in the dashboard with the history bytes against
  `duckdb_lane_history_size`. Memory per query is not available exactly
  (one DuckDB buffer manager for all queries).
- Intermittent failure of MTR `apply_large_out_of_memory` (seen once,
  2026-12-25, in the full suite with `--parallel=2` before the DWL#14
  merge): the data was right (20001 rows on InnoDB and on the copy), but
  `duckdb_apply_pieces` grew by less than 20 for a 20,000-row transaction
  applied in pieces of 1000 rows (each complete pass adds about 20, the
  retry after the out-of-memory error adds more; the counter is read
  under the reader's mutex, not from a cache). Not reproduced in 7 runs
  the same day (alone, in the worker's test order, beside a parallel
  worker). The server log of the failing run was lost (overwritten by
  the reruns). Since 2026-12-26 the test prints, when the check fails,
  the applier counters and its log lines for the transaction; next
  failure: read them before rerunning. Cause found 2026-12-26 (full suite
  before the DWL#14 merge, the diagnostic printed): a test bug. The pass
  that commits writes 19 pieces (a piece closes at the first rows event
  past 1000 rows), and the failed pass adds the pieces it wrote before
  DuckDB ran out of memory: none when that happens at the very first piece,
  as under the load of a parallel worker (17 -> 36). The test now checks at
  least 10 pieces (the transaction went in pieces), not 20.
