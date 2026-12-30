# Performance Schema stages and processlist states

While a session waits for or works in DuckDB, the plugin shows what it does
in two places: a Performance Schema stage, some with progress, and the
session's state text in `SHOW PROCESSLIST` (also
`performance_schema.processlist` and `INFORMATION_SCHEMA.PROCESSLIST`). This
page lists the stages and the state texts, with their meaning. See
[Performance Schema stage event tables](https://dev.mysql.com/doc/refman/9.7/en/performance-schema.html)
in the MySQL manual for the stage tables.

## Stages

The plugin registers six stages in the category `duckdb`. When the work
ends, the session's previous stage comes back.

| Stage | Progress | When |
|---|---|---|
| `stage/duckdb/copy load` | Yes | A user's `ALTER TABLE ... SECONDARY_LOAD` copies the table into DuckDB. |
| `stage/duckdb/waiting for copy refresh` | Yes | A session waits for the refresh of a copy after a DDL: the statement after a DDL ([`duckdb_ddl_wait_refresh`](variables.md#duckdb_ddl_wait_refresh)), a FULL scope query or a history request on a table being refreshed, or a wait for the applier that finds it refreshing a table. |
| `stage/duckdb/waiting for applier` | Registered with progress, but shows none | A session waits for the binlog applier: read your own writes ([`duckdb_offload_wait_applied`](variables.md#duckdb_offload_wait_applied)), the statement after a DDL, a history request, `duckdb_check_copy`, a resync. |
| `stage/duckdb/running query in DuckDB` | No | An offloaded query computes its first rows in DuckDB (during MySQL's optimization: joins, aggregations and sorts happen there). |
| `stage/duckdb/waiting to run in DuckDB (short lane)` | No | A query of the short lane waits for a place among [`duckdb_max_concurrent_queries`](variables.md#duckdb_max_concurrent_queries). |
| `stage/duckdb/waiting to run in DuckDB (heavy lane)` | No | A query of the heavy lane waits for a place (the places kept for short queries by [`duckdb_short_queries_reserved`](variables.md#duckdb_short_queries_reserved) are not available to it). |

Progress is reported as InnoDB reports it for `stage/innodb/alter table`:
`WORK_COMPLETED` is the number of rows copied so far and `WORK_ESTIMATED`
InnoDB's estimate of the total rows (never lower than `WORK_COMPLETED`).

### Enabling the stages

Stage instruments and the stage consumers are off by default in MySQL.
Enable them, then read `events_stages_current`:

```sql
UPDATE performance_schema.setup_instruments
   SET ENABLED = 'YES', TIMED = 'YES'
 WHERE NAME LIKE 'stage/duckdb/%';
UPDATE performance_schema.setup_consumers
   SET ENABLED = 'YES'
 WHERE NAME IN ('events_stages_current', 'events_stages_history');

SELECT THREAD_ID, EVENT_NAME, WORK_COMPLETED, WORK_ESTIMATED
  FROM performance_schema.events_stages_current
 WHERE EVENT_NAME LIKE 'stage/duckdb/%';
```

To keep them enabled across restarts, use the `performance-schema-instrument`
and `performance-schema-consumer-events-stages-current` options in the
configuration file.

## Processlist states

The state text gives the detail of each stage. The texts are updated while
the work goes on (every 250 ms for a load, about every 100 ms for waits).

| State text | Stage | Meaning |
|---|---|---|
| `DuckDB SECONDARY_LOAD of db.t: N of about M rows (P%), S s` | copy load | Rows copied so far, InnoDB's estimate of the total, elapsed time. The percentage stays at 99% at most until the end, since the total is an estimate. Without an estimate: `N rows`. |
| `DuckDB SECONDARY_LOAD of db.t: <phase> (N of about M rows (P%)), S s` | copy load | A later phase of the load: `reading purges from the binary log` (a history copy refreshed after DDL reads the rows purged since the DDL back from the binary log), `committing`, `swapping the copy`, or `copying archived rows, swapping` (history copies and adoptions). |
| `DuckDB duckdb_rewrite_copy of db.t: <phase> (N rows), S s` | copy load | [`duckdb_rewrite_copy`](functions.md#duckdb_rewrite_copy) at work: `waiting for the binlog applier` (it waits for the apply mutex), `rewriting the live rows`, `rewriting the archived rows`, `swapping the copy`; N rows rewritten so far. |
| `Waiting for DuckDB copy refresh of db.t: N of about M rows (P%), S s` | waiting for copy refresh | The applier's refresh worker is rebuilding the copy; the progress is the refresh's. When the wait started as a wait for the applier, a later phase comes first (`committing, N of about M rows ...`). |
| `Waiting for DuckDB copy refresh of db.t (queued): <why>, S s` | waiting for copy refresh | The refresh is queued behind another one. `<why>` says who waits: `the statement after a DDL waits (duckdb_ddl_wait_refresh)`, `duckdb_history_scope=FULL reads the copy`, `a history request waits for the copy`. |
| `Waiting for the DuckDB binlog applier: <why>` | waiting for applier | The wait started. `<why>`: `the session's last commit` (read your own writes), `refresh of the DuckDB copy of db.t after the last DDL`, `the consistency check` (`duckdb_check_copy`), `the resync`, `the binary log end` (a history request), `the replicated history request`. |
| `Waiting for the DuckDB binlog applier (<applier state>): <why>, S s` | waiting for applier | Still waiting; `<applier state>` is [`duckdb_apply_reader_state`](status.md#duckdb_apply_reader_state) (`reading`, `committing`, `waiting for DuckDB memory ...`). |
| `DuckDB: running the query (until its first rows)` | running query in DuckDB | DuckDB computes the query's first rows. KILL QUERY stops DuckDB. |
| `Waiting to run in DuckDB: heavy lane, N of M heavy queries running (duckdb_max_concurrent_queries L, R kept for short queries)` | waiting to run in DuckDB (heavy lane) | All places for heavy queries are taken. |
| `Waiting to run in DuckDB: short lane, N of L queries running (duckdb_max_concurrent_queries)` | waiting to run in DuckDB (short lane) | All places are taken. |

```sql
SHOW PROCESSLIST;
-- State: Waiting for DuckDB copy refresh of shop.orders: 2400000 of about 5000000 rows (48%), 35 s
```

Notes:

- KILL QUERY ends every wait. A query killed (or stopped by
  `max_execution_time`) while it waits to run in DuckDB ends with the usual
  error and never goes on to InnoDB.
- The refresh after a DDL runs in an internal session that shows no stage of
  its own: the session waiting for it shows the progress, and
  [`DUCKDB_TABLES`](information-schema.md#refresh-progress) shows it for
  everyone (`REFRESH_ROWS_DONE`, `REFRESH_ROWS_TOTAL`).
- For long loads and refreshes the error log also gets a progress line every
  10 seconds, at info level: `SECONDARY_LOAD of db.t: N of about M rows
  (P%), S s` or `refresh after DDL of db.t: ...`.
- Counters of the waits are status variables:
  [`duckdb_offload_waits`](status.md#duckdb_offload_waits),
  [`duckdb_offload_wait_timeouts`](status.md#duckdb_offload_wait_timeouts),
  [`duckdb_query_waits`](status.md#duckdb_query_waits),
  [`duckdb_query_wait_us`](status.md#duckdb_query_wait_us) and their
  `_short` / `_heavy` forms.
