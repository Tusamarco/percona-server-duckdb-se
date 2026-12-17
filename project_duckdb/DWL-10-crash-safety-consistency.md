# DWL#10: Crash safety and consistency check

Affects: Percona Server 9.7 — Status: done, merged into `duckdb-beta` 2026-12-13 (created 2026-11-28; requirements 4-7 added 2026-12-11); still to run: hours of the crash loop on a release build — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Prove that the DuckDB copy never silently differs from InnoDB, whatever
happens to the server, and give operators a command that checks it.

### CURRENT STATE

The applied position is committed in the same DuckDB transaction as the
data, the load uses two transactions with leftover cleanup at open, a
migration is verified by row counts. Restarts and some crashes were tested
by hand (manual test plan); there is no systematic crash test and no
consistency command (design document, "Production readiness": missing).

## Requirements

1. Crash tests: mysqld killed at every applier stage (reading, mid batch,
   mid DuckDB commit, during a large transaction in pieces, during a
   refresh after DDL, during SECONDARY_LOAD T1 and T2, during a history
   request and its undo); after restart the copy equals InnoDB row by row
   (live rows; archived rows equal to a reference).
2. A consistency command, for example `SELECT
   duckdb_check_copy('db.table' [, 'range'])`: checksums of InnoDB and of
   the copy at the same applied position, per table or per primary key
   range, reporting the differing ranges; usable on a live server without
   blocking writes for long.
3. A divergence found by the command can be repaired (reload of the table
   or of the differing ranges; history: live rows only).

Added 2026-12-11 (Marco, after a reviewer's comment: "in MySQL the main
concern is transaction synchronization between two engines; with the
binary log DUCKDB_SE may lose the latest updates on a highly loaded
server while InnoDB stays true; tests would encourage users"). The design
claims the copy is never wrong, only behind: InnoDB commits first, the
applier follows the binary log in order, the applied position is
committed with the data. These tests prove it, and users can run them:

4. Kill -9 loop under load (release build): windmills_htap writers and
   reporters for hours, mysqld killed every N minutes (random stage);
   after each restart and catch-up, `duckdb_check` (row counts, every
   report against InnoDB, archived rows against the tagged purges) finds
   no difference. The applied position never goes backwards nor skips a
   transaction.
5. Lag, measured and published: the applier lag over time under rising
   write load (writer threads, batch settings), and the guarantee that a
   read with `duckdb_offload_wait_applied = ON` never sees data older
   than the session's last commit (InnoDB answers on timeout; FULL scope
   waits).
6. Binary log purged while the copy lags: the gap is detected
   (`duckdb_apply_gap_action`), the copy is marked stale and no query is
   answered from it; reload restores it. No silent loss.
7. A script users can run: a `crash_loop` command (or wrapper) in
   windmills_htap that drives 4 and prints a verdict, documented in its
   README and the HOWTO.

## Dependent Tasks

- DWL#4 (applier, applied position), DWL#3 (load), DWL#8 (history requests).

## High Level Architecture

- Crash points: debug points (`DBUG_EXECUTE_IF` ... `DBUG_SUICIDE`) at each
  stage, driven by MTR (`--source include/kill_and_restart_mysqld.inc`),
  plus kill -9 loops under load on the release build.
- Checksum: InnoDB side under a consistent snapshot at a known binary log
  position (as SECONDARY_LOAD reads it), DuckDB side once the applier has
  reached that position; hash per range of primary keys (bounded memory),
  values in the same text form as the applier writes.

## Low Level Design (design note for Marco's review, 2026-12-12)

What the code does today (read 2026-12-12, branch `duckdb-beta-dwl10`):
the applier commits one DuckDB transaction per batch, with the applied
position written in the same transaction (`OpenTransaction::commit`,
`write_applied_position`); a large transaction is applied in pieces
inside one DuckDB transaction (`write_piece`, `commit_large`, rolled back
by `abandon_large` on an error or a gap); at start the reader resumes
after the last committed batch (`BinlogReader::loop`,
`read_applied_position`). A load runs two DuckDB transactions: T1 builds
`<t>__duckdb_build`, T2 (under `apply_mutex`) copies archived rows, swaps
and writes the registry; a build table left by a crash between T1 and T2
is dropped when the lake opens. DDL refreshes reuse the load. No crash
point exists yet (only holds: `duckdb_hold_reader_after_trx`,
`duckdb_hold_history_request`).

Four steps, each with its own tests, in this order:

### 10a: crash points and crash tests (requirement 1)

Debug points `duckdb_crash_<stage>` (`DBUG_EXECUTE_IF(... DBUG_SUICIDE())`,
debug builds only), each driven by an MTR test that sets it, runs the
workload, lets mysqld die, restarts it (`include/kill_and_restart_mysqld.inc`
or `expect_crash.inc` + `start_mysqld.inc`) and checks the copy:

| Point | Where | Expected after restart |
|---|---|---|
| `duckdb_crash_batch_read` | events of a batch read, before its DuckDB transaction | the batch read again, applied once |
| `duckdb_crash_batch_written` | inside the batch's transaction, rows written, position not yet | rolled back by DuckDB; applied once |
| `duckdb_crash_batch_position` | position written, before COMMIT | same |
| `duckdb_crash_batch_committed` | right after COMMIT, before the in-memory state moves | nothing applied twice (the position says where we are) |
| `duckdb_crash_large_piece` | a large transaction, after its first piece | the pieces rolled back; the transaction applied whole, once |
| `duckdb_crash_load_t1` | load, rows appended, before T1's COMMIT | no copy, no leftover; the load can run again |
| `duckdb_crash_load_between` | after T1, before T2 | the build table dropped at open; old copy (if any) unchanged |
| `duckdb_crash_load_t2` | inside T2, before COMMIT | the swap rolled back: old state |
| `duckdb_crash_refresh_between` | DDL refresh, after T1 | the refresh runs again at restart (pending flag) |
| `duckdb_crash_history_request` | history request applied, before its undo record | the request whole or not at all, undo consistent |

Checks after each restart, in an include `duckdb_crash_check.inc`: the
applier catches up; every table equals InnoDB row by row (OFF against
FORCED, every column); history tables: archived rows equal a reference
kept in an InnoDB table; the applied position is not behind the one
recorded before the crash and is the binary log's end; no `__duckdb_build`
table left. Server-side crashes outside the plugin (after the InnoDB
commit, before `after_commit`) are covered by 10d.

### 10b: lag and binary log gap (requirements 5 and 6)

- MTR: the reader held (`duckdb_hold_reader_after_trx`), a write, then a
  query with `duckdb_offload_wait_applied = ON`: it waits and sees the
  write when released; with a short `duckdb_offload_wait_timeout_ms`,
  InnoDB answers; under FULL it waits (no fallback). Never an older
  result.
- MTR: the reader held, `PURGE BINARY LOGS` past its position, released:
  the gap is detected (`duckdb_apply_gap_action`), the copies are marked
  stale, queries are refused (LIVE: InnoDB answers; FULL: error), a
  reload restores them. Some of this exists (DWL#4 4c-1, verified on a
  throwaway instance): turned into MTR tests here.

### 10c: the consistency command and repair (requirements 2 and 3)

`SELECT duckdb_check_copy('db.table' [, 'pk range'])` (a loadable
function, or a command variable as `duckdb_discard_stale_copy`; to
decide): compares InnoDB and the copy **at the same binary log
position, without blocking writes for long**:

1. The plugin's internal session opens an InnoDB consistent snapshot and
   records its binary log position P (taken under the binary log lock for
   the instant it needs: `performance_schema.log_status`, upstream MySQL;
   Percona also returns the snapshot GTID set since 9.7.4).
2. The applier is asked to stop exactly at P (it commits the batch ending
   at P and holds), the DuckDB read transaction is opened (a snapshot of
   the copy at P), the applier is released: it is held only for that
   instant.
3. Both sides are read in primary key order, by ranges (bounded memory),
   each row turned into the same canonical bytes by the plugin's own
   conversion code (the one the load and the applier use: InnoDB row ->
   value), and hashed per range; ranges that differ are reported, with
   the first differing key.
4. History tables: live rows compared; archived rows counted against the
   tagged purges.

Repair (requirement 3): the differing table reloaded (live copies), or
for history tables the live rows of the differing ranges rewritten from
InnoDB (archived rows never touched). Planting a difference for the test:
a debug point that skips one row in the applier.

### 10d: kill -9 under load, and a crash loop users can run (requirements 4 and 7)

- `windmills_htap/crash_loop.sh` (sysbench repository): starts writers
  and reporters, kills mysqld with SIGKILL every N minutes at a random
  moment, restarts it (command given by the user: systemd unit, mysqld
  command line), waits for the applier, runs `duckdb_check` and the
  consistency command, records the applied GTID before and after; stops
  at the first difference and prints a verdict and the evidence.
- Runs for hours on the release build (thebeast if available); the
  results and the lag curve (requirement 5) published in this worklog and
  the HOWTO.

## Decisions (Marco, 2026-12-12)

1. The consistency check is a **loadable function** (`SELECT
   duckdb_check_copy(...)`).
2. Rows compared as **canonical bytes computed in C++** by the plugin's
   own conversion code.
3. Order: **10a, 10b, 10c, 10d**.

## Open points for Marco (decided above, kept for the record)

1. The consistency check as a loadable function (`SELECT
   duckdb_check_copy(...)`, portable, returns a report) or a command
   variable (`SET GLOBAL duckdb_check_copy = 'db.t'`, as the existing
   command variables, result in status / an information_schema table).
   Proposal: a loadable function.
2. Canonical bytes per row in C++ (exact, reuses the conversion code;
   proposal) rather than a SQL hash on each side (fast but two
   formatting paths to keep identical).
3. Order: 10a, 10b, 10c, 10d (proposal), or 10d first for an early
   demonstration on thebeast.

## As implemented (2026-12-12, branch `duckdb-beta-dwl10`)

### 10a: crash points

`duckdb_crash.h`: `crash_point("duckdb_crash_<stage>")`, a
`DBUG_EXECUTE_IF` that kills mysqld (SIGKILL) in a debug build and does
nothing in a release build. Points: `batch_read` (before the batch's
commit), `batch_written` (data written, position not yet),
`batch_position` (position written, not committed), `batch_committed`
(after the DuckDB commit), `large_piece` (between the pieces of a large
transaction), `load_t1` / `load_between` / `load_t2` (the two
transactions of SECONDARY_LOAD), `history_request` (before a history
request's commit). MTR: `crash_applier`, `crash_load`, `crash_history`,
each cycle through `include/crash_cycle.inc`. After every crash the copy
equals InnoDB and the applied position never goes back.

Bug found and fixed: a refresh after DDL that the applier ran right after
a restart failed with "the server cannot run internal statements now" and
left the copy STALE. The applier now waits until the server accepts
internal statements (`internal_statements_available()`); if it is stopped
meanwhile, the refresh is recorded as pending in the lake and runs at the
next start.

### 10b: lag and binary log gap

MTR `applier_lag` (debug build, the reader held) and `applier_gap` (a
binary log purged before it was read: the applier stops and names the
table, queries run on InnoDB, the documented recovery gives a copy equal
to InnoDB). Since 2026-12-15 (DWL-11 bug fix) a running applier keeps the
server from purging the binary logs it needs, so `applier_gap` purges with
the applier off (`duckdb_enable = OFF`) instead of held; `applier_purge`
checks the protection.

Bug found and fixed (read your own writes): the first time a connection
ran a query in DuckDB, `freshness_target()` registered it with an empty
position; a later query of the same connection then did not wait for the
connection's writes made before that first query, and FULL scope returned
6 rows of 10. The first registration now keeps the end of the binary log
at that moment as the connection's position.

The lag published (requirement 5): `duckdb_apply_lag_seconds` and
`DUCKDB_TABLES`, used by `crash_loop.sh` to wait for the applier; the lag
curve under load is measured with DWL#11.

### 10c: `duckdb_check_copy`

`SELECT duckdb_check_copy('db.table')` (`duckdb_check.cc`): refused inside
a transaction, without the SELECT privilege, without a copy, with the
lake closed. It runs SECONDARY_LOAD in an internal session flagged as a
check (`request_check`); the load path, holding MDL_SHARED_NO_WRITE as a
load does, waits for the applier to reach the end of the binary log, then
`run_consistency_check()` reads InnoDB through the code the load uses
(`append_innodb_rows()`, shared: `store_field`, weights of non-binary
collations, ENUM indexes) into a DuckDB temporary table and compares it
with the copy's live rows by `EXCEPT ALL` both ways. The answer is one
line: identical with the row count and binary log position, or DIFFERENT
with the counts and the first differing key each way; archived rows of a
history copy are counted, not compared. The same line goes to the error
log.

Two changes from the design note above, for Marco's review:

1. **Same position by blocking writes, not by holding the applier at P.**
   Writes on the checked table wait for the whole scan (as for
   SECONDARY_LOAD); other tables and the applier go on. It needs no
   `log_status` snapshot position, so it runs the same on Oracle MySQL
   and Percona Server. Cost: a large table blocks its writers while it is
   read. Range checks (`'pk range'`, bounded blocking) are a follow-up.
2. **Values compared by DuckDB, not hashes per range.** The canonical form
   is the plugin's own C++ conversion (decision 2: the same code as load
   and applier); the comparison of the converted rows is DuckDB's
   `EXCEPT ALL`, exact on every value, instead of hashes compared per
   range. Memory: the temporary table spills to `duckdb_tmp_path`.

Repair is by reload (classic copy: UNLOAD + LOAD; history copy:
SECONDARY_LOAD resync), documented in HOWTO section 10; the per-range
rewrite of live rows of a history copy waits for range checks. MTR
`check_copy`: identical, history, a planted difference (debug point
`duckdb_load_plant_difference`) found with its key, repair, refusals.

### 10d: crash loop

`windmills_htap/crash_loop.sh` (sysbench repository, README section
"Crash loop"): CYCLES kills under load at a random moment, restart,
applier caught up, position not back, `duckdb_check`, `duckdb_check_copy`
on every table.

First run, 2026-12-12, a throwaway debug instance (9.7.4-4), the small
windmills_htap set (2 years, 1 live, 490,085 rows archived), 8 threads of
load: 2 cycles, kill -9 after 31 s and 20 s; after each restart the
applied position moved forward, `duckdb_check` 25 reports identical, 0
different, 0 refused, 10 copies identical row by row. Verdict PASS.
Still to do: hours of cycles on a release build under heavy writes
(thebeast), with the lag curve.

## Test Plan

- MTR: one crash test per stage (debug points), the copy compared after
  restart.
- Release build: kill -9 every N seconds during sysbench writes and
  offloaded queries for hours; the consistency command finds no difference.
- The consistency command finds a difference planted in the copy.

## Open points

- Checksum function: hash of a canonical text per row (simple, slower) or
  per-type binary forms (faster, more code).
- Ranges: fixed size by primary key, or adaptive.
