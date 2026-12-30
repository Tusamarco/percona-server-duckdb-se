# Observability

The plugin reports what it does through the interfaces MySQL users already
read: status variables, `INFORMATION_SCHEMA` tables, Performance Schema
stages and threads, `SHOW PROCESSLIST`, EXPLAIN notes, the optimizer trace
and the error log. This page describes each of them, the consistency check
`duckdb_check_copy`, and the PMM dashboard built on top of them. How to
install the dashboard and what to watch day to day is in
[Monitoring](../operations/monitoring.md); what to do when something is
wrong is in [Troubleshooting](../operations/troubleshooting.md).

```mermaid
flowchart LR
    P[DuckDB plugin] --> S[Status variables<br/>SHOW GLOBAL STATUS]
    P --> I[INFORMATION_SCHEMA<br/>DUCKDB_TABLES,<br/>DUCKDB_HISTORY_REQUESTS]
    P --> T[Performance Schema stages<br/>and SHOW PROCESSLIST]
    P --> X[EXPLAIN notes and<br/>optimizer trace]
    P --> L[Error log]
    S --> M[PMM / Grafana dashboard]
    I --> M
    T --> M
```

## Status variables

All status variables are global and start with `duckdb_`:

```sql
SHOW GLOBAL STATUS LIKE 'duckdb%';
```

Counters count since the server started. Each variable is described in
[Status variables](../reference/status.md); by group:

| Group | Variables | Shows |
|---|---|---|
| Plugin | `duckdb_version`, `duckdb_enabled`, `duckdb_lake_path` | the plugin and DuckDB versions, whether the plugin is enabled, where the lake is |
| DuckDB engine | `duckdb_memory_used_bytes`, `duckdb_temp_spill_bytes`, `duckdb_wal_bytes` | DuckDB memory in use and temporary storage (from `duckdb_memory()`, sampled about every 5 s by the applier thread), the WAL size (read from the file at each `SHOW STATUS`) |
| Executor pool | `duckdb_executor_threads_busy`, `_queue_length`, `_tasks`, `_queue_waits`, `_queue_wait_us` | the threads that run DuckDB calls (see [Executor pool and sessions](executor.md)) |
| Query slots and lanes | `duckdb_queries_running` (`_short`, `_heavy`), `duckdb_queries_short`, `duckdb_queries_heavy`, `duckdb_query_waits` and `duckdb_query_wait_us` (`_short`, `_heavy`), `duckdb_lane_history_hits`, `_misses`, `_entries`, `_bytes` | offloaded queries computing now and admitted per lane, waits for a place, the shape history (see [Resource governance](resources.md#query-slots-and-lanes)) |
| Query offload | `duckdb_offload_queries`, `_refused`, `_last_refusal`, `_explained`, `_waits`, `_wait_timeouts`, `_decimal_reruns`, `_out_of_memory`, `_time_us` | queries run in DuckDB and their total time, refusals and the last reason, EXPLAIN, read-your-own-writes waits, DECIMAL reruns, out of memory (see [Query offload](offload.md)) |
| FULL scope guard | `duckdb_guard_forced`, `duckdb_guard_rejected` | statements the guard made secondary-only or stopped (see [FULL scope guard](guard.md)) |
| Applier state and position | `duckdb_apply_reader_state`, `_reader_state_code`, `_reader_file`, `_reader_position`, `_last_gtid`, `duckdb_applied_file`, `duckdb_applied_position`, `duckdb_applied_gtid`, `duckdb_apply_lag_seconds`, `duckdb_apply_lag_bytes` | what the applier does, where it reads, what DuckDB contains, how far behind it is |
| Applier work | `duckdb_apply_transactions_read`, `_row_events_read`, `_rows_decoded`, `_changes`, `_batches`, `_rows_written`, `_large_transactions`, `_pieces`, `_last_batch`, `_batch_scale`, `_batch_memory_max`, `_batches_closed_by_bytes`, `_out_of_memory_retries` | what was read, collapsed, written and committed; batch sizes and the byte cap; retries after out of memory |
| Applier time | `duckdb_apply_time_read_us`, `_write_us`, `_commit_us`, `_refresh_us`, `_wait_commit_us`, `_refresh_worker_us` | where the applier's time goes (see [Binlog applier](applier.md)) |
| DDL | `duckdb_apply_ddl_refreshes`, `_in_place`, `_renames`, `_failures`, `_deferred`, `duckdb_apply_refresh_queue` | how DDL reached the copies (see [DDL refresh](ddl-refresh.md)) |
| History | `duckdb_apply_purge_transactions`, `duckdb_apply_archived_rows`, `duckdb_history_requests`, `duckdb_history_request_rows`, `duckdb_history_request_failures`, `duckdb_history_undo_rows_final` | purges turned into archive marks, and [history requests](history-requests.md) |

A few variables carry a state rather than a count:

- [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
  is text: `idle`, `reading`, `waiting to commit`, `committing`,
  `refreshing db.t`, `waiting for DuckDB memory (retry N in S s): ...`,
  `error: <reason>`, `stopped`, or `idle: binary log disabled`.
  [`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code)
  is the same as a number for monitoring: 0 idle, 1 reading, 2 waiting to
  commit, 3 committing, 4 refreshing a copy, 5 error, 6 stopped, 7 waiting
  for DuckDB memory.
- [`duckdb_offload_last_refusal`](../reference/status.md#duckdb_offload_last_refusal)
  is the reason of the last query that could not run in DuckDB, for example
  `unsupported_function:upper` (see [Refusal reasons](../reference/refusals.md)).
- `duckdb_apply_last_batch` is text (`transactions,rows,ms`), so metric
  exporters skip it.

Averages come from two counters: `duckdb_offload_time_us /
duckdb_offload_queries` is the average offloaded query time,
`duckdb_query_wait_us / duckdb_query_waits` the average wait for a place.

## INFORMATION_SCHEMA tables

The plugin adds two tables; both need the `PROCESS` privilege (as InnoDB's
`INFORMATION_SCHEMA` tables) and are empty while the lake is closed. Columns
are listed in [INFORMATION_SCHEMA tables](../reference/information-schema.md).

- **`DUCKDB_TABLES`**: one row per copy in the lake, from the plugin's
  registry. It shows the copy's `STATE` (`LOADED`, `REFRESHING`, `STALE`,
  `REFRESH_PENDING`, `DIVERGED`), whether it keeps history, its primary key
  and weight columns, the binary log position of its load, the progress of
  a refresh after DDL (`REFRESH_ROWS_DONE` of about `REFRESH_ROWS_TOTAL`),
  its `HISTORY_UNDO_DAYS`, its own apply lag (`APPLY_LAG_SECONDS`) and the
  rows the applier wrote in it since the start (`APPLIED_ROWS`), and the
  bytes of storage blocks it takes in the lake file (`DATA_BYTES`, computed
  only when the query reads it: it scans the copy's storage metadata).

    ```sql
    SELECT TABLE_SCHEMA, TABLE_NAME, STATE, APPLY_LAG_SECONDS, APPLIED_ROWS
      FROM INFORMATION_SCHEMA.DUCKDB_TABLES ORDER BY 1, 2;
    ```

    `APPLY_LAG_SECONDS` is the age of the oldest transaction committed in
    MySQL that changed this table and is not in DuckDB yet; 0 when the table
    has nothing pending, even while the applier commits other tables. Binary
    log the applier has not read yet counts for every table (its tables are
    unknown), so the value is never lower than the real lag. It is NULL when
    the applier is stopped or in error, and for `STALE` copies.

- **`DUCKDB_HISTORY_REQUESTS`**: one row per history request applied on
  this server (see [History requests](history-requests.md#the-request-log)).

See also the MySQL manual on
[INFORMATION_SCHEMA](https://dev.mysql.com/doc/refman/9.7/en/information-schema.html).

## Performance Schema

### Stages

The plugin registers six stages under `stage/duckdb/`. Three of them carry
progress in `WORK_COMPLETED` and `WORK_ESTIMATED` of
`events_stages_current`, as InnoDB's `stage/innodb/alter table` does.

| Stage | When | Progress |
|---|---|---|
| `stage/duckdb/copy load` | a user's `SECONDARY_LOAD` copies rows | rows copied of InnoDB's estimate |
| `stage/duckdb/waiting for copy refresh` | a statement waits for the refresh of a copy after DDL (`duckdb_ddl_wait_refresh`, history requests, read-your-own-writes) | rows of the refresh |
| `stage/duckdb/waiting for applier` | a statement waits for the binlog applier (`duckdb_offload_wait_applied`, history requests, `duckdb_check_copy`) | yes, when it shows a refresh |
| `stage/duckdb/running query in DuckDB` | an offloaded query computes in DuckDB until its first rows | no |
| `stage/duckdb/waiting to run in DuckDB (short lane)` | a short query waits for a place | no |
| `stage/duckdb/waiting to run in DuckDB (heavy lane)` | a heavy query waits for a place | no |

The rows of a load are InnoDB's estimate, so the plugin never shows more
than 99% before the end. The previous stage of the session comes back when
the plugin's stage ends. Time in each stage comes from the stage timer, and
totals per stage from the `events_stages_summary_*` tables. The full list
is in [Performance Schema stages](../reference/stages.md).

!!! note
    The `stage/duckdb/%` instruments and the `events_stages_current`
    consumer are off by default. Enable them in the configuration file:

    ```ini
    [mysqld]
    performance-schema-instrument = 'stage/duckdb/%=ON'
    performance-schema-consumer-events-stages-current = ON
    ```

    or at runtime:

    ```sql
    UPDATE performance_schema.setup_instruments SET ENABLED = 'YES', TIMED = 'YES'
     WHERE NAME LIKE 'stage/duckdb/%';
    UPDATE performance_schema.setup_consumers SET ENABLED = 'YES'
     WHERE NAME = 'events_stages_current';
    ```

    The progress of a refresh is also in `DUCKDB_TABLES` without them, and
    `SHOW PROCESSLIST` shows the plugin's states without them.

`sys.processlist` shows each session's current stage with its progress.
See the MySQL manual on the
[Performance Schema](https://dev.mysql.com/doc/refman/9.7/en/performance-schema.html).

### Threads

The plugin's own threads appear in `performance_schema.threads` as
background threads: `thread/duckdb/executor` for the executor pool (see
[Executor pool and sessions](executor.md)) and
`thread/duckdb/binlog_reader` for the binlog applier.

## SHOW PROCESSLIST

While the plugin works for a session, the session's state text says what it
waits for, with numbers. The text is refreshed while the wait lasts (about
every 100 ms to once a second).

| State text | Meaning |
|---|---|
| `DuckDB: running the query (until its first rows)` | DuckDB computes the joins, aggregates and sorts of an offloaded query, during MySQL's optimization. `KILL QUERY` stops DuckDB. |
| `Waiting to run in DuckDB: heavy lane, N of M heavy queries running (...)` | a heavy query waits for a place (see [Resource governance](resources.md#waiting-for-a-place)) |
| `Waiting to run in DuckDB: short lane, N of L queries running (...)` | a short query waits for a place |
| `DuckDB SECONDARY_LOAD of db.t: N of about M rows (P%), S s` | a load in progress; then the phase, for example `copying archived rows` or `committing` |
| `Waiting for the DuckDB binlog applier (<applier state>): <why>, S s` | the statement waits for the applier |
| `Waiting for DuckDB copy refresh of db.t: N of about M rows (P%), S s` | the statement waits for a refresh after DDL; `(queued)` while it has not started |

The same sessions are in `performance_schema.processlist`, which the PMM
custom queries read (no stage consumer needed there). The MySQL protocol
cannot send a message to a client during its statement, so a statement that
waited gets a note at the end.

## EXPLAIN and the optimizer trace

### EXPLAIN

`EXPLAIN` (any format) of a query that runs in DuckDB shows `in secondary
engine DUCKDB` in MySQL's plan, and the plugin adds two notes with code 3877
(`SHOW WARNINGS`):

- `DuckDB SQL:` the SQL the plugin generated;
- `DuckDB plan:` DuckDB's own plan for that SQL, the one that runs.

`SHOW WARNINGS` shows at most 512 bytes of a message, so long text is split
into numbered notes (`DuckDB plan (1/4):`, `(2/4)`, ...). A refused query
shows an InnoDB plan; with `use_secondary_engine = FORCED`, EXPLAIN fails
with the reason. EXPLAIN takes no place in DuckDB and counts in
`duckdb_offload_explained`. `EXPLAIN ANALYZE` is not available for
secondary engines. Details and examples are in [EXPLAIN](../using/explain.md).

### Optimizer trace

With `SET optimizer_trace = 'enabled=on'`, `INFORMATION_SCHEMA.OPTIMIZER_TRACE`
contains the plugin's decisions as objects:

| Object | Content |
|---|---|
| `secondary_engine_not_used` | the InnoDB cost did not exceed `secondary_engine_cost_threshold`: `reason`, `cost`, `threshold` |
| `duckdb_offload_candidate` | tried in DuckDB below the cost threshold because the plan scans a large loaded table (`duckdb_offload_min_rows`): `reason`, `table`, `cost` |
| `duckdb_offload` | `sql`: the generated DuckDB SQL; or `refused`: the reason |
| `duckdb_lane` | the lane: `lane` (`SHORT` or `HEAVY`), `reason`, and when known `innodb_cost` and `average_ms` |

```sql
SET optimizer_trace = 'enabled=on';
SELECT region, COUNT(*) FROM shop.orders GROUP BY region;
SELECT JSON_EXTRACT(TRACE, '$**.duckdb_lane') FROM INFORMATION_SCHEMA.OPTIMIZER_TRACE;
SET optimizer_trace = 'enabled=off';
```

The cost MySQL estimated for the InnoDB plan is also in the session status
`Last_query_cost` after the query ran with `use_secondary_engine = OFF`.

## The error log

The plugin writes to the server's error log as `Plugin duckdb reported:
'...'`. Its progress messages are notes at information level: the plugin
version at startup, the [CPUs available](resources.md#cpus-available), the
lake opening, loads (every 10 seconds for long loads), refreshes after DDL,
history requests made final. They appear only with
`log_error_verbosity = 3`:

```ini
[mysqld]
log_error_verbosity = 3
```

Warnings and errors appear at the default verbosity: thread counts
`LOWERED` at startup, applier retries after out of memory, binary log gaps,
refreshes that failed, a `DIFFERENT` answer of `duckdb_check_copy`, and the
reasons the plugin did not load. Raising log levels is not needed to see
problems: what matters is a warning or an error.

[`duckdb_apply_debug_log`](../reference/variables.md#duckdb_apply_debug_log)
writes one line per decoded change and per table of each committed batch.
It is a testing aid: on a busy server it fills the log quickly.

## duckdb_check_copy

`duckdb_check_copy('db.table')` (or `'table'` in the current database)
compares a copy with InnoDB row by row and answers in one line:

```sql
SELECT duckdb_check_copy('sales.orders');
-- sales.orders: identical, 4 rows in InnoDB and in the copy at binlog.000012:4711
```

How it works:

1. It waits for the applier to apply everything committed before.
2. It blocks writes on the table while it reads it, as `SECONDARY_LOAD`
   does (a large table blocks its writers for the whole scan). Other tables
   and the applier go on.
3. It copies InnoDB's rows into a DuckDB temporary table with the conversion
   the load uses, and compares both ways (`EXCEPT ALL`): every column, NULLs,
   DECIMAL digits, the weights of non-binary collations, ENUM and SET
   values.

| Answer | Meaning |
|---|---|
| `identical, N rows in InnoDB and in the copy at <file>:<pos>` | nothing to do |
| `... (M archived rows not compared)` | a history copy: only live rows have an InnoDB counterpart |
| `DIFFERENT, ...` | the copy is wrong, with counts and the first differing keys; the error log has the same line |
| `the binlog applier is refreshing the copy after a DDL: nothing compared ...` | run it again when the refresh is done |
| `the copy is not in use (being refreshed after a DDL): nothing to compare` | run it again when the table is `LOADED` |

It is refused inside a transaction, without the `SELECT` privilege on the
table, for a table without a copy, and while the lake is closed. It is the
check to run after any incident. A `DIFFERENT` copy is repaired by a reload
(`SECONDARY_UNLOAD` and `SECONDARY_LOAD` for a classic copy,
`SECONDARY_LOAD` alone for a history copy, which keeps its archived rows),
and is a bug worth reporting.

## The PMM dashboard

The source tree has a Grafana dashboard for
[Percona Monitoring and Management](https://docs.percona.com/percona-monitoring-and-management/)
(PMM 3, or any Grafana with a Prometheus-compatible source) in
`project_duckdb/monitoring/`:

| File | What |
|---|---|
| `duckdb_pmm_dashboard.json` | the dashboard "MySQL DuckDB Secondary Engine" |
| `queries-duckdb-medium.yml` | PMM custom queries |
| `make_dashboard.py` | generates the JSON |

Its data comes from two sources:

1. **Status variables, with nothing to install.** PMM's `mysqld_exporter`
   already collects `SHOW GLOBAL STATUS` and `SHOW GLOBAL VARIABLES`: every
   numeric `duckdb_*` status variable becomes
   `mysql_global_status_duckdb_*`, every numeric variable
   `mysql_global_variables_duckdb_*`, and `duckdb_enabled` becomes 1 or 0.
2. **Custom queries** for what status variables cannot carry: one series per
   copy from `DUCKDB_TABLES`, the sessions in a DuckDB state now from
   `performance_schema.processlist` (count and oldest per state), the
   `stage/duckdb/%` stages aggregated by stage, and the reason code of the
   last refusal. They take no server-wide lock.

The dashboard's rows: overview (plugin, applier state, lag, offload ratio,
copies by state), offloaded queries now (running and waiting per lane,
memory and spill), query offload, binlog applier (throughput, batches, busy
time by part), history and DDL, copies and progress, DuckDB engine (memory
against `duckdb_memory_limit`, WAL against `duckdb_checkpoint_threshold`,
the largest batch against `duckdb_apply_batch_max_bytes`), executor and
lanes, and configuration. The monitoring README there also lists alert
expressions, for example an applier in error
(`mysql_global_status_duckdb_apply_reader_state_code == 5`) or DuckDB out
of memory (`increase(mysql_global_status_duckdb_apply_out_of_memory_retries[10m]) > 0`).
Installation steps are in [Monitoring](../operations/monitoring.md).

!!! note
    The dashboard and the custom queries are written from the plugin's
    status variables and PMM's documented formats, and have not yet been
    run against a live PMM installation: check them at the first install.
    The size of the lake on disk is not exposed by the plugin yet.
