# DWL#26: Future optimizations (parked ideas)

Affects: Percona Server 9.7 — Status: collection (created 2026-12-19) — Target: none until an item is promoted

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

A place for optimizations we designed or measured and decided not to build
yet, because no measurement shows the problem they solve, or because what
we have already covers it well enough (Marco, 2026-12-19). Each item keeps
what we measured, why it was parked, and the signal that would bring it
back. An item that becomes needed moves to the worklog it belongs to (or a
new one) with its design; this file then points there.

This is not a backlog of planned work: planned work lives in its own
worklog with a target.

### How an item is written

- **What**: the idea in a few lines.
- **Measured**: numbers and where they are kept.
- **Why parked**: the reasons, and who decided, when.
- **Revisit when**: the measurement or the user report that would make it
  worth building.
- **Design sketch**: enough to start again without redoing the work.

## Items

### 1. Memory gate on the heavy lane (from DWL#12 step 4, parked 2026-12-19)

**What.** Before a heavy query starts, read DuckDB's memory in use and
make the query wait ("Waiting for DuckDB memory") while operators use more
than a share of `duckdb_memory_limit`, to lower the chance of an
out-of-memory error when several heavy queries run at once. It replaced
requirement 1 of DWL#12 (a per-query memory limit, impossible in DuckDB:
one `memory_limit` for the whole database).

**Measured** (2026-12-19, `perf/results-2026-12-19-dwl12-memory-probe.txt`,
script `perf/dwl12/memory_probe.py`): 4 TPC-H streams on SF10, plain
DuckDB 2.0.1, 4 GB, 4 threads, 90 s.
- Cached table blocks (`BASE_TABLE`) hold about 2.7 GB, two thirds of the
  limit, all the time; DuckDB evicts them when operators need room. The
  total sits at 78-95% of the limit with no memory pressure, so a gate on
  the total would hold heavy queries almost always: it must count operator
  memory only (total minus `BASE_TABLE`).
- Operator memory (mostly `HASH_TABLE`): average 361 MB, peak 1.36 GB (34%
  of the limit). No query ran out of memory.
- Reading `duckdb_memory()`: 1.11 ms median, 3.25 ms p95 (from Python;
  the C API cost not measured).

**Why parked** (Marco, 2026-12-19, on Clio's review):
- No measured case: most operators spill; the one failure we have (DWL#12
  step 3: `COUNT(DISTINCT l_comment) ... GROUP BY` at 256 MB on SF10) is a
  single query, which a gate would never hold back.
- It cannot guarantee anything: memory is read before the admitted query
  allocates, so two heavy queries starting together both pass.
- What we have already covers it: the heavy lane caps how many heavy
  queries run at once (`duckdb_max_concurrent_queries` minus
  `duckdb_short_queries_reserved`); out of memory is a clear refusal (ON:
  InnoDB answers) and the applier retries (DWL#12 step 3).
- Its cost: one more variable hard to set well, a debug-only test, a
  read at admission.

**Revisit when**: `duckdb_offload_out_of_memory` grows under concurrent
heavy queries in the DWL#12 16-stream run at a lower limit, or in a beta
user's workload, and lowering the heavy places does not help without
losing too much throughput.

**Design sketch** (review of 2026-12-19):
1. Count DuckDB's memory in use minus `BASE_TABLE` (and the external file
   cache if present); the applier's memory counts.
2. A variable (working name `duckdb_heavy_memory_percent`, dynamic,
   global; 0 = off; 75 proposed) as a share of `duckdb_memory_limit`.
3. In `QuerySlot::acquire` (`duckdb_progress.cc`), heavy lane only, after
   the lane check: read memory outside `g_slot_mutex`, lock again and
   re-check; wait in the existing 100 ms loop or until a heavy query ends.
4. No starvation: with no heavy query running, admit without reading.
5. Stage `waiting for DuckDB memory` with the figures in its text; status
   `duckdb_heavy_memory_waits` and `duckdb_heavy_memory_wait_us`; KILL
   QUERY and `max_execution_time` end the wait.
6. To verify: which DuckDB connection reads the memory at admission, and
   the C API cost of the read.
7. Tests: MTR with a debug keyword faking the reading (wait, stage, a
   short query still runs, KILL, 0 = off); bench 16 streams at a lower
   limit with and without the gate (refusals and total time).

### 2. Parallel apply: prepare workers / parallel decode (from DWL#11 11e, parked 2026-12-16)

**What.** `duckdb_apply_workers` prepare workers that decode, convert and
collapse per primary key in parallel, ahead of the one committer (design
doc decision 4; the replica's parallel commit model is rejected, DuckDB
commits being expensive).

**Measured** (DWL#11, 11g and 11h, sysbench-tpcc catch-up): after 11g
(reading -35 to -38% per transaction) and 11h (reading overlaps
committing), a catch-up waits on the DuckDB commit, not on reading: the
wait for the committer was 1.3 to 18.5 s per run, the more the heavier the
checkpoints.

**Why parked** (Marco, 2026-12-16): parallel decode would shorten a phase
already hidden behind the commit.

**Revisit when**: reading becomes the limit again, for example once
`duckdb_checkpoint_threshold` (DWL#12 step 5) makes commits cheaper;
the sign is a reader that is busy while the committer waits for
batches. Also when the source commits much faster: flat combining on
InnoDB's congested mutexes (`trx_sys` at commit; an experiment by a
Percona engineer, 2026-12-21, reported up to +250% in sysbench
read-write runs, scaling update connections past the number of CPUs)
would raise the binlog rate the applier must follow. When it reaches
Percona Server 9.7, rerun the DWL#11 apply tests (R1-R6) at the new
commit rate; the sign is lag that keeps growing under a steady load.

**Design sketch**: DWL#11 section "11e: parallel decode (requirement 3)"
and the design doc's applier model; the reader profile of 2026-12-15
(malloc and per-row copies about 40% of the reader before 11g).

### 3. Indexes in the DuckDB copy (from DWL#24, parked 2026-12-05)

**What.** DuckDB ART indexes on the copy: an opt-in ART per column with
the generator writing the indexed filter first (DWL#24 choices 4 and 5);
not an automatic ART on the primary key, not a mirror of InnoDB's
secondary indexes (choices 1 and 3, rejected).

**Measured** (`perf/results-2026-12-05-dwl24-spike.txt`): an ART helps
only a needle in long history: FULL `cust = 42` at 100M rows 113 ms warm
(797 ms cold) without, 3.5 ms (383 ms) with; through MySQL at 20M rows
38-48 ms against 6.4-6.9 ms. Costs: 1.6-5x the space, an applier slower on
slow storage (mostly at checkpoint), rebuilds on reload and DDL.

**Why parked** (Marco and Clio, 2026-12-05): at our scales a scan already
answers a needle fast; 3-7 ms instead rarely matters against the costs.

**Revisit when**: history tables of billions of rows (a needle scan about
1 s warm, more cold), or a workload with many concurrent needle lookups.

**Design sketch**: DWL#24 choices 3 to 5 (opt-in attribute, the indexed
filter first behind a MATERIALIZED CTE); still open there: the applier
cost of an opt-in ART at 100M rows on the HDD.

### 4. A checkpoint thread for DuckDB (from DWL#12 step 5, parked 2026-12-19)

**What.** Take DuckDB's checkpoint out of the applier's commits: DuckDB's
own `checkpoint_threshold` set very high as a backstop, and a plugin
thread with its own connection that runs `CHECKPOINT` when
`duckdb_wal_bytes` passes our threshold, or after some seconds of applier
idleness (DWL#13 requirement 2). A plain `CHECKPOINT` fails at once while a
write transaction is open, so it lands between batches; it does not wait
for queries (DuckDB then checkpoints concurrently with readers).
`debug_skip_checkpoint_on_commit` exists in DuckDB but is a debug setting,
not a stable interface.

**Measured** (`perf/results-2026-12-19-dwl12-checkpoint.txt`): a checkpoint
costs seconds almost whatever the WAL size; with the threshold at 256 MiB
the applier checkpointed twice in a 2-minute catch-up instead of about 12
times, commit time per transaction 172 us instead of 311 us.

**Why parked** (Marco, 2026-12-19, on Clio's review): DuckDB's checkpoint
holds its checkpoint lock exclusively and every write transaction takes it
shared at its first write, so the applier cannot write during a checkpoint
wherever it runs: a thread would only overlap the checkpoint with reading
the binary log, while the larger threshold already removes most
checkpoints. Not an InnoDB-like background flush: that would need DuckDB's
storage changed (decision 11: no DuckDB patches unless a hard stopper).

**Revisit when**: `duckdb_wal_bytes` stays far above the threshold under
continuous query load (commits with updates skip the checkpoint while
another DuckDB transaction is open; to check in the DWL#12 16-stream run),
or applier pauses of seconds at each checkpoint matter for a workload, or
an idle server keeping a large WAL makes restarts too slow.

**Design sketch**: the thread above; status for checkpoints done, their
time and the last one's duration, failures; loads and resyncs are long
write transactions (the backstop covers them); stop with the lake; an MTR
test and a crash point during a checkpoint.

### 5. LOAD DATA for the live import (from DWL#14 14g-3, set aside 2026-12-25)

**What.** `duckdb_import` writes the live rows with multi-row INSERT
statements (up to about 4 MB each, one transaction per chunk). LOAD DATA
from a file DuckDB writes (tab-separated, MySQL's escapes) parses faster
in the server and sends less text.

**Measured**: hand test 58 (2026-12-25, debug build, data on tmpfs, the
applier of the same server applying the import meanwhile): about 2700 rows/s
at first, 1750 near the end of 190000 rows (4 columns, chunks of 1000);
not measured on a release build, the cause of the slowdown not measured.
The INSERT path was chosen for exactness and
simplicity (each value's literal built in DuckDB; in the binary log the
chunks are row events, as any write).

**Why parked** (Marco chose INSERTs on 2026-12-25, from the reasons in the
14g-3 plan): LOAD DATA needs a file under `secure_file_priv` (or LOCAL, a
client-side setting) and its own escaping rules for every type; its
`REPLACE` deletes and inserts (delete triggers, cascading foreign keys),
unlike our `ON DUPLICATE KEY UPDATE`. INSERTs need none of that.

**Revisit when**: a measurement shows the live import too slow for a
provisioning run (measure on a release build first), or a
user reports it.

**Design sketch**: DuckDB writes each chunk to a temporary file under
`secure_file_priv` with `COPY ... (FORMAT csv, DELIMITER '\t', ESCAPE
'\\', NULL '\\N')` from the literal expressions; the client session runs
`LOAD DATA INFILE` with the column list (generated columns left out) for
mode insert; modes missing and replace stay on INSERT (LOAD DATA has only
IGNORE, which turns foreign key errors into warnings, and REPLACE, above).

### 6. Top-N on strings (from DWL#24 S7, parked 2026-12-29)

**What.** `ORDER BY <string> LIMIT n` never skips row groups, clustered
or not. A column compared through its weight column sorts on a BLOB, and
DuckDB 2.0.1 builds no top-N dynamic filter for BLOB (range filters on the
same column do prune); a PAD SPACE binary column sorts on
`rtrim(c, ' ') || repeat(' ', n)`, an expression.

**Measured** (`perf/results-2026-12-29-dwl24-s7.txt`, 30M rows, DuckDB
alone): bare VARCHAR column 9-39 ms; BLOB weight column 444-557 ms; the
padded weight 660-834 ms; the rtrim key 2.3-2.6 s.

**Why parked**: no report of a slow string top-N yet; sorting on the bare
column changes results under PAD SPACE ('a' sorts after 'a\t'), so a fix
needs a two-step plan (candidates by the bare column with a margin, then
the exact key) or a DuckDB change (top-N filter for BLOB).

**Revisit when**: a report shaped like `ORDER BY name LIMIT n` is slow on
a large copy, or a DuckDB release adds the top-N filter for BLOB (check at
every library update).

**Design sketch**: for a weight column, nothing on our side if DuckDB adds
BLOB support. For PAD SPACE: a CHAR column (stored without trailing
spaces) whose values hold no byte below the space could sort on the bare
column; whether that can be known without a scan is the open point.

### 7. Row versions and AS OF (from DWL#17 17e, parked 2027-01-02)

**What.** Keep every committed version of a row in a history copy, opt-in
per table: queries on the past (`duckdb_as_of`) and a view of a row's
versions. A function rather than an optimization; parked here because it
was measured and designed, and is not planned.

**Measured** (`perf/results-2027-01-02-dwl17-17e-versions.txt`, 2M rows,
2M updates): 1.6x today's CPU with the versions in the table, 4.5x with a
side table; the compacted file about 2x when every row was updated once;
LIVE scans 8.3 ms with versions mixed in against 2.5 ms, 3.2 ms after a
rewrite.

**Why parked** (Marco, 2027-01-02): a well-designed schema keeps its
history itself (values stored at insert, tables with validity dates), with
business dates and in InnoDB. The requirement came from the comparison
with DBTrail, not from a user. It would also make erasure harder (a plain
DELETE would keep the row) and add risk to the refresh after DDL.

**Revisit when**: a user who cannot change the schema (a third-party or
legacy application that overwrites values), or an audit that must show
what the database held at a date, asks for it.

**Design sketch**: DWL#17 section "17e (parked)".

## Dependent Tasks

- Each item names the worklog it came from.

## Test Plan

- Per item, when promoted.

## Open points

- None for the collection itself.
