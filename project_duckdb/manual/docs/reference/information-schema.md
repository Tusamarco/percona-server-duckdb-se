# INFORMATION_SCHEMA tables

The plugin adds two tables to `INFORMATION_SCHEMA`: `DUCKDB_TABLES`, one row
per copy in the DuckDB repository, and `DUCKDB_HISTORY_REQUESTS`, one row
per history request applied on this server. This page lists every column
with its type and meaning. See
[INFORMATION_SCHEMA tables](https://dev.mysql.com/doc/refman/9.7/en/information-schema.html)
in the MySQL manual for how these tables work in general.

Both tables are separate plugins in the same library (`DUCKDB_TABLES`,
`DUCKDB_HISTORY_REQUESTS`) and are installed with the engine. Both:

- need the `PROCESS` privilege; without it they are empty, as InnoDB's
  INFORMATION_SCHEMA tables;
- are empty while the repository is closed (`duckdb_enable = OFF`).

## DUCKDB_TABLES

One row per copy in the repository (the plugin's registry,
`lake.__mysql.tables`).

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, STATE, RETAIN_HISTORY, PRIMARY_KEY
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES ORDER BY 1, 2;
```

| Column | Type | Meaning |
|---|---|---|
| `TABLE_SCHEMA` | VARCHAR(64) | The MySQL schema of the table. |
| `TABLE_NAME` | VARCHAR(64) | The MySQL table. After `RENAME TABLE`, the new name once the applier has read the RENAME. |
| `STATE` | VARCHAR(16) | The state of the copy; see [States](#states). |
| `RETAIN_HISTORY` | VARCHAR(3) | `YES` for history tables, `NO` otherwise. |
| `PRIMARY_KEY` | VARCHAR(2048), NULL | Primary key columns, `a, b`. NULL for copies loaded before the key was recorded (the applier fills it). |
| `WEIGHT_COLUMNS` | VARCHAR(2048), NULL | Columns with a hidden weight column (non-binary collations; see [Collations](../architecture/collations.md)). NULL if none, or for a copy loaded before weights existed. |
| `CLUSTER_BY` | VARCHAR(64), NULL | The column the rows were sorted by at the load ([`cluster_by`](../using/tables.md#cluster-by)); follows a rename made in place. NULL: primary key order. |
| `CLUSTER_RUNS` | BIGINT UNSIGNED, NULL | Sorted runs the load wrote (1: fully sorted; more for tables larger than a quarter of `duckdb_memory_limit`, and for archived rows). NULL when not clustered. |
| `LOAD_BINLOG_FILE` | VARCHAR(512), NULL | Binary log file at load time. |
| `LOAD_BINLOG_POSITION` | BIGINT UNSIGNED, NULL | Binary log position at load time. |
| `LOAD_GTID_SET` | VARCHAR(65535), NULL | GTID set at load time. With the two columns above: the applier skips what the load already contains. |
| `REFRESH_ROWS_DONE` | BIGINT UNSIGNED, NULL | While `REFRESHING`: rows copied so far. NULL otherwise. |
| `REFRESH_ROWS_TOTAL` | BIGINT UNSIGNED, NULL | While `REFRESHING`: InnoDB's estimate of the total rows. NULL otherwise. |
| `HISTORY_UNDO_DAYS` | INT UNSIGNED | The table's `history_undo_days` (0: no undo), capped at [`duckdb_history_undo_max_retention_days`](variables.md#duckdb_history_undo_max_retention_days). |
| `APPLY_LAG_SECONDS` | DOUBLE, NULL | The copy's apply lag; see [Apply lag](#apply-lag). |
| `APPLIED_ROWS` | BIGINT UNSIGNED | Rows the applier wrote in the copy since the server started (deletes, archive marks, inserts: an UPDATE counts 2). For all tables: [`duckdb_apply_rows_written`](status.md#duckdb_apply_rows_written). |
| `DATA_BYTES` | BIGINT UNSIGNED | Bytes of the storage blocks holding the copy, history rows included; NULL if it cannot be read. Computed only when the query reads the column: it scans the copy's storage metadata, which grows with the table, so `SELECT *` pays for it and a query that names other columns does not. Rows not yet checkpointed (still in the WAL) are not counted, and small copies can share a block, which then counts in each. For the whole file: [`duckdb_lake_used_bytes`](status.md#duckdb_lake_used_bytes). |

### States

| `STATE` | Meaning |
|---|---|
| `LOADED` | Kept current by the applier; queries can run in DuckDB. |
| `REFRESHING` | Its refresh after a DDL is queued or running on the applier's refresh worker. Queries run on InnoDB (refusal `table_refreshing`); under FULL scope they wait. See [DDL](../using/ddl.md). |
| `REFRESH_PENDING` | A refresh waits for a later `RENAME TABLE` (an online schema change tool: ALTER, then RENAME). |
| `STALE` | Kept but no longer updated: the history copy of a dropped table, or a refresh after DDL that failed (see the error log). |
| `DIVERGED` | Kept current, but a history request with `force` changed live rows: not offloaded until `SECONDARY_LOAD` again. See [History requests](../using/history-requests.md). |

Tables with `SECONDARY_ENGINE = duckdb` that are not loaded have no row. A
`STALE` row whose table no longer exists is a history copy waiting for a
reattach or for [`duckdb_discard_stale_copy`](variables.md#duckdb_discard_stale_copy)
(see [Load, unload and drop](../using/load-unload.md) and
[Detach and reattach](../using/detach-reattach.md)).

`INFORMATION_SCHEMA.TABLES` shows the same for one table in
`CREATE_OPTIONS` (`SECONDARY_LOAD="1"`), without the state.

### Apply lag

`APPLY_LAG_SECONDS` is the age of the oldest transaction committed in MySQL
that changed this table and is not in DuckDB yet.

- 0 when the table has nothing pending, even while the applier commits other
  tables.
- The binary log the applier has not read yet counts for every table (its
  tables are not known yet), so the value is never lower than the real lag.
- `REFRESHING` / `REFRESH_PENDING`: the age of the DDL whose refresh is
  queued or running.
- NULL: the applier is stopped or in error, the copy is `STALE`, or a refresh
  was queued again at a restart (the DDL's time is not kept).

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, STATE, APPLY_LAG_SECONDS, APPLIED_ROWS
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES
 ORDER BY APPLY_LAG_SECONDS DESC;
```

### Refresh progress

```sql
SELECT TABLE_NAME, STATE, REFRESH_ROWS_DONE, REFRESH_ROWS_TOTAL
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES WHERE STATE = 'REFRESHING';
```

The same progress appears in `SHOW PROCESSLIST` and in the Performance Schema
stages of a session that waits for the refresh; see
[Performance Schema stages](stages.md).

## DUCKDB_HISTORY_REQUESTS

One row per history request applied on this server: `duckdb_history_delete`,
`duckdb_history_update`, `duckdb_history_restore` and
`duckdb_history_import` (see [Functions](functions.md#history-maintenance-functions)),
from `lake.__mysql.history_requests`, ordered by `ID`.

```sql
SELECT ID, KIND, TABLE_SCHEMA, TABLE_NAME, FORCE_LIVE, ROWS_CHANGED,
       LIVE_ROWS_CHANGED, STATE, REQUESTED_BY, REQUESTED_AT
  FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS ORDER BY ID;
```

| Column | Type | Meaning |
|---|---|---|
| `ID` | BIGINT UNSIGNED | The request's id on this server (the number the function returned; each server has its own). |
| `MODE` | VARCHAR(16) | `local` or `replicated`. |
| `KIND` | VARCHAR(16) | `DELETE`, `UPDATE`, `RESTORE` (`duckdb_history_restore`), `IMPORT` (`duckdb_history_import`) or `REDACT` (`duckdb_history_redact`: the statement names the redacted request). |
| `TABLE_SCHEMA` | VARCHAR(64) | The schema of the table. |
| `TABLE_NAME` | VARCHAR(64) | The table. |
| `FORCE_LIVE` | VARCHAR(3) | `YES` when the request ran with `force` (live rows allowed). |
| `ROWS_CHANGED` | BIGINT UNSIGNED | Rows deleted, updated, restored or imported. |
| `LIVE_ROWS_CHANGED` | BIGINT UNSIGNED | Live rows changed with `force`: the copy became `DIVERGED`. |
| `STATE` | VARCHAR(512) | See [Request states](#request-states). |
| `REQUESTED_BY` | VARCHAR(288) | `user@host` of the caller. |
| `REQUESTED_AT` | DATETIME | When the request ran. |
| `STATEMENT` | VARCHAR(65535) | The statement, as written; `(redacted)` after [`duckdb_history_redact`](functions.md#duckdb_history_redact). |
| `UNDO_MODE` | VARCHAR(32), NULL | `table` (undo kept, the table has `history_undo_days`), `skipped (session)` (the session had `duckdb_history_undo = OFF`), `none` (the table has no undo), `none (live rows)` (only live rows changed). |
| `UNDO_UNTIL` | DATETIME, NULL | End of the undo window; NULL without undo. |
| `GTID` | VARCHAR(128), NULL | Replicated requests: the GTID of the request's transaction, the same on every server. |
| `REQUEST_KEY` | VARCHAR(128), NULL | Replicated requests: the source's key of the request, the same on every server. |

### Request states

| `STATE` | Meaning |
|---|---|
| `done` | Applied. With undo, still undoable until `UNDO_UNTIL`. |
| `undone` | Undone by `duckdb_history_undo`. |
| `final` | The undo window ended; the applier made the request final. |
| `final (purge)` | Made final by `duckdb_history_undo_purge`. |
| `final (DDL)` | Made final by a DDL that refreshed or changed the copy. |
| `final (reload)` | Made final by a resync, reattach or adoption of the copy. |
| `final (unload)` | Made final by an unload of the copy. |
| `final (undo removed)` | Made final because the table's `history_undo_days` was removed. |
| `failed: <reason>` | A replicated request this server could not apply (for example, its copy is missing). The applier goes on. |

The counters [`duckdb_history_requests`](status.md#duckdb_history_requests),
[`duckdb_history_request_rows`](status.md#duckdb_history_request_rows) and
[`duckdb_history_request_failures`](status.md#duckdb_history_request_failures)
summarize the requests.
