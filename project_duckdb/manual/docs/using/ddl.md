# DDL

This page describes what happens to a DuckDB copy when the MySQL table
changes: renames, column changes applied in place, refreshes from InnoDB,
the wait of the statement that follows a DDL, and the cases where a copy
cannot follow and becomes stale.

DDL on a table with `SECONDARY_ENGINE = duckdb` is never refused, neither
locally nor through replication. The binlog applier brings the copy in line
when it reads the statement in the binary log. The internals are described
in [DDL refresh](../architecture/ddl-refresh.md).

## What each statement does to the copy

| Statement | What happens to the copy |
|---|---|
| `RENAME TABLE a TO b` (also across schemas), `ALTER TABLE a RENAME TO b` | Renamed; data and history kept. |
| `ALTER TABLE ... ADD COLUMN c ... DEFAULT <constant>`, `DROP COLUMN`, `RENAME COLUMN x TO y`, `CHANGE x y` or `MODIFY` that keep the type, in any combination | **Changed in place** (`ALTER TABLE` in DuckDB, no reload; see [Column changes in place](#in-place)). |
| `ALTER TABLE ... MODIFY` / `CHANGE` with another type, nullability or collation; `ADD COLUMN` with a computed value (`AUTO_INCREMENT`, `CURRENT_TIMESTAMP`, an expression, a generated column, `NOT NULL` without a default); `CONVERT TO`; a primary key change; `TRUNCATE`; `DROP PARTITION` | **Refreshed** from InnoDB. Archived rows are kept and converted to the new types; renamed columns keep their values; rows purged between the DDL and the refresh are read back from the binary log and kept as archived rows. In a tagged transaction, `TRUNCATE` and `DROP` / `TRUNCATE PARTITION` keep the rows they remove as archived rows ([Archiving partitions](history.md#archiving-partitions)). |
| `ADD` / `DROP INDEX`, `COMMENT`, `ALGORITHM`, `SET DEFAULT`, `ADD` / `REORGANIZE` / `COALESCE PARTITION` and other index, partition layout or option changes | Nothing: the rows do not change, and the copy has no partitions. |
| `DROP TABLE`, `SECONDARY_ENGINE = NULL` | See [Load, unload and drop](load-unload.md#drop) and [Detach and reattach](detach-reattach.md). |

```sql
RENAME TABLE orders TO orders_old;            -- log: DuckDB copy ... renamed to shop.orders_old
ALTER TABLE orders_h RENAME COLUMN amount TO total;
-- log: changed shop.orders_h in place (1 column change) ... / ... changed in place after DDL
ALTER TABLE orders_h MODIFY total DECIMAL(14,2);
-- log: refreshed shop.orders_h in the lake ... / ... refreshed after DDL
SHOW GLOBAL STATUS LIKE 'duckdb_apply_ddl%';  -- in place, refreshes, renames, deferred, failures
```

The counters are
[`duckdb_apply_ddl_in_place`](../reference/status.md#duckdb_apply_ddl_in_place),
[`duckdb_apply_ddl_refreshes`](../reference/status.md#duckdb_apply_ddl_refreshes),
[`duckdb_apply_ddl_renames`](../reference/status.md#duckdb_apply_ddl_renames),
[`duckdb_apply_ddl_deferred`](../reference/status.md#duckdb_apply_ddl_deferred)
and [`duckdb_apply_ddl_failures`](../reference/status.md#duckdb_apply_ddl_failures).

### History copies and rows purged after the DDL

A refresh of a **history** copy keeps the rows purged between the DDL and
the refresh's load (this happens when the applier is behind, or when a
refresh waits for a `RENAME TABLE`). Those rows are no longer in InnoDB, so
the load reads the table's purge transactions back from the binary log and
adds their rows as archived rows, with their last values. The error log
says `... rows purged since the DDL kept as archived rows`.

!!! warning
    Those binary logs must still exist. If one was purged, the refresh fails
    and the copy becomes stale; its archived rows are kept (see
    [Detach and reattach](detach-reattach.md)).

## Column changes in place {#in-place}

A refresh reloads the whole table. A column change is applied to the copy
with `ALTER TABLE` in DuckDB instead, in one DuckDB transaction together
with the plugin's registry, in a fraction of a second whatever the table
size, when the copy allows it.

The condition: the copy's column definitions, recorded at its load, with
the statement's changes applied, must give exactly the table's columns now
(names, types, nullability, collation, ENUM / SET values, primary key).

- The hidden weight and ENUM index columns follow their column.
- The existing rows get the column's default, as InnoDB gives them; the
  archived rows of a history copy keep NULL, as a refresh gives them.
- Anything else is a refresh, in particular when the applier is behind and
  the table has changed again since the statement: the refresh then brings
  the copy to the current definition.
- A copy loaded before column definitions were recorded has none: its first
  column change is a refresh, the next ones can be in place.
- Pending history requests on the table become final, as with a refresh
  (see [Undo](history-requests.md#undo)).

## The statement after a DDL waits for the refresh {#wait}

With [`duckdb_ddl_wait_refresh`](../reference/variables.md#duckdb_ddl_wait_refresh)
`= ON` (the default), after a DDL on a table with a copy, the session's
**next statement** waits until the applier has brought the copy in line
(refresh, rename). The DDL itself returns at once: it holds the table's
metadata lock until the server answers, and the refresh needs that lock.
Whatever the session runs after the DDL sees the copy in DuckDB, so scripts
need no waiting loop.

```sql
ALTER TABLE orders ADD COLUMN channel VARCHAR(10) NOT NULL DEFAULT 'web';
SELECT channel, COUNT(*) FROM orders GROUP BY channel;   -- waits, then runs in DuckDB
```

While it waits, the session shows the progress, and any other session can
look at it:

```sql
SHOW PROCESSLIST;
-- State: Waiting for DuckDB copy refresh of shop.orders: 2400000 of about 5000000 rows (48%), 35 s
SELECT TABLE_NAME, STATE, REFRESH_ROWS_DONE, REFRESH_ROWS_TOTAL
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES WHERE STATE = 'REFRESHING';
-- Performance Schema stages, with WORK_COMPLETED / WORK_ESTIMATED
-- (enable stage/duckdb/% and the events_stages_current consumer):
SELECT EVENT_NAME, WORK_COMPLETED, WORK_ESTIMATED
  FROM performance_schema.events_stages_current WHERE EVENT_NAME LIKE 'stage/duckdb/%';
```

The stages are listed in [Performance Schema stages](../reference/stages.md);
how to enable them is shown in [Monitoring](../operations/monitoring.md).

- [`duckdb_ddl_wait_refresh_timeout`](../reference/variables.md#duckdb_ddl_wait_refresh_timeout)
  (seconds, 0 = until done) limits the wait, and `KILL QUERY` stops it. The
  DDL is committed either way: until the refresh is done, queries on the
  table run on InnoDB (under `duckdb_history_scope = FULL` they wait). The
  error log records a wait that took 1 s or more, or that stopped.
- `SET SESSION duckdb_ddl_wait_refresh = OFF` before a series of DDL
  statements skips the waits; each refresh still happens.
- A DDL on a table without a copy, and index-only changes, cause no wait
  worth noting: there is nothing to refresh.
- DML needs nothing similar: an offloaded query already waits for the
  session's last commit
  ([`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied),
  see [Queries in DuckDB](queries.md)).
- `SECONDARY_LOAD` shows its own progress in the same places (stage
  `stage/duckdb/copy load`).

## How a refresh runs {#refresh}

- A refresh reloads the whole table from InnoDB. It runs on the applier's
  refresh worker, one refresh at a time, in the order of the DDL
  statements. Meanwhile the applier goes on with the other tables and skips
  the table's own changes, which the refresh's load contains (the load
  blocks writes to the table until its position is recorded).
- Until the refresh is done (also while it is queued) the table is
  `REFRESHING`:
    - queries on it run on InnoDB (refusal `table_refreshing`; with
      `use_secondary_engine = FORCED` the error is "The DuckDB copy is being
      refreshed after a DDL");
    - under `duckdb_history_scope = FULL` they wait up to
      [`duckdb_offload_wait_timeout_ms`](../reference/variables.md#duckdb_offload_wait_timeout_ms);
    - history requests wait up to
      [`duckdb_history_request_wait_timeout`](../reference/variables.md#duckdb_history_request_wait_timeout);
    - a later DDL on the same table is applied after it.
- A refresh not finished at a stop or a crash runs again at the next start.
- [`duckdb_apply_refresh_queue`](../reference/status.md#duckdb_apply_refresh_queue)
  counts the refreshes queued or running.
- Column changes in place and attribute changes run on the applier itself,
  since they are short. A column change that the copy cannot take in place
  is queued as a refresh.

### Online schema change tools

If the table was renamed again before the applier read the first statement
(an online schema change tool runs `ALTER`, then `RENAME`), the refresh is
deferred to that rename and counted in `duckdb_apply_ddl_deferred`. While it
waits the copy is `REFRESH_PENDING`.

## When a copy cannot follow a DDL {#stale}

If a copy cannot follow a DDL (no primary key any more, an unsupported
type, an archived value that cannot be converted, `retain_history`
removed), it is marked stale, the error log says why,
`duckdb_apply_ddl_failures` grows, and the applier goes on with the other
tables. The applier never applies the removal of `retain_history` by DDL,
since the archived rows would be lost: the error log says
`retain_history cannot be removed by DDL, the archived rows would be lost`
and the copy becomes stale, its archived rows kept.

A stale copy is detached: DDL never refreshes it (a `RENAME` still renames
it). It comes back only with an explicit `SECONDARY_LOAD`: a classic table
needs `SECONDARY_UNLOAD` first, and a history table is reattached after the
structure check (see [Detach and reattach](detach-reattach.md#structure-check)).

To give a history to a table under a new name when the old table is gone,
see [adopt_history_from](detach-reattach.md#adopt-history-from).

!!! note "Replicas with super_read_only"
    With `super_read_only = ON`, the refresh after a replicated DDL works
    only while `duckdb_guard` is active.
