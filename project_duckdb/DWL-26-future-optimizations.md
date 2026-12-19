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

## Dependent Tasks

- Each item names the worklog it came from.

## Test Plan

- Per item, when promoted.

## Open points

- None for the collection itself.
