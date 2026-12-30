# Load, unload and drop

This page describes how we create the DuckDB copy of a table
(`SECONDARY_LOAD`), how we remove it (`SECONDARY_UNLOAD`), what happens to
the copy when the MySQL table is dropped, and how we delete a history copy
and its archived rows for good.

## Load {#load}

```sql
ALTER TABLE orders SECONDARY_LOAD;
```

The load copies the current InnoDB rows into the lake in one operation and
records the binary log position. From then on the binlog applier applies
every change after that position (see [Binlog applier](../architecture/applier.md)).
Writes on the table wait while the load runs.

!!! warning "On a replica"
    Run `SET sql_log_bin = 0` first (and set `super_read_only = OFF` for the
    operation if it is set), or the load creates an errant GTID. The same
    holds for `SECONDARY_UNLOAD`. The reasons are explained in
    [Replicas](../config/replicas.md).

To check the result:

```sql
SELECT TABLE_NAME, CREATE_OPTIONS FROM information_schema.TABLES
 WHERE TABLE_SCHEMA = 'shop' AND TABLE_NAME = 'orders';
-- SECONDARY_ENGINE="duckdb" SECONDARY_LOAD="1"
```

The error log records the load:

```text
loaded shop.orders into the lake: N rows in X s
```

`INFORMATION_SCHEMA.DUCKDB_TABLES` lists every copy with its state (see
[Troubleshooting](../operations/troubleshooting.md#tables-in-the-lake)).
While a load runs, its progress is visible in `SHOW PROCESSLIST` and in the
Performance Schema stage `stage/duckdb/copy load` (see
[Performance Schema stages](../reference/stages.md)).

### Loading a table that already has a copy

| Table | Result |
|---|---|
| Classic | Refused: run `SECONDARY_UNLOAD` first. |
| History, copy stale | **Reattach**: see [Detach and reattach](detach-reattach.md). |
| History, copy loaded | **Resync**: the live rows are replaced from InnoDB, the archived rows are kept, and a warning is returned. |

## Unload {#unload}

```sql
-- classic table: drops the copy
ALTER TABLE orders SECONDARY_UNLOAD;

-- history table: refused unless confirmed, because the archived rows exist
-- only in the lake
SET SESSION duckdb_unload_history_confirm = ON;
ALTER TABLE orders_h SECONDARY_UNLOAD;    -- copy and archived rows dropped
SET SESSION duckdb_unload_history_confirm = OFF;
```

See [`duckdb_unload_history_confirm`](../reference/variables.md#duckdb_unload_history_confirm).

!!! warning "Unloading a history table on a source with replicas"
    `SECONDARY_UNLOAD` of a history table replicates, and it stops the
    replica's SQL thread there: `duckdb_unload_history_confirm` is a session
    variable and is not sent with the statement. Unload on the source with
    `sql_log_bin = 0` and on each replica separately, or drop the table.

## Drop the MySQL table {#drop}

```sql
DROP TABLE orders;     -- classic: its copy is dropped too
DROP TABLE orders_h;   -- history: its copy is KEPT, marked stale (warning)
```

A stale history copy can be reattached by a new table with the same name,
adopted by a table with another name (both in
[Detach and reattach](detach-reattach.md)), or deleted for good (below).

## Delete a history table and its history {#delete-history}

| Goal | Statements |
|---|---|
| Drop the table **and** its history | `SET SESSION duckdb_unload_history_confirm = ON;` `ALTER TABLE orders_h SECONDARY_UNLOAD;` `SET SESSION duckdb_unload_history_confirm = OFF;` then `DROP TABLE orders_h;` |
| Delete the history of a table already dropped | `SET SESSION duckdb_unload_history_confirm = ON;` `SET GLOBAL duckdb_discard_stale_copy = 'shop.orders_h';` `SET SESSION duckdb_unload_history_confirm = OFF;` |
| Delete the history of a table detached with `SECONDARY_ENGINE = NULL` (the table stays; `SECONDARY_UNLOAD` is no longer possible) | The same `duckdb_discard_stale_copy` statements. |
| Remove a copy that became stale because a refresh after DDL failed | `SECONDARY_UNLOAD` (for a history table, with the confirmation), or `duckdb_discard_stale_copy`. |
| Drop the table and keep the history for later | `DROP TABLE orders_h;` and nothing else. |

To list every stale copy in the lake:

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, RETAIN_HISTORY
  FROM information_schema.DUCKDB_TABLES WHERE STATE = 'STALE';
```

### duckdb_discard_stale_copy

[`duckdb_discard_stale_copy`](../reference/variables.md#duckdb_discard_stale_copy)
is a command variable: setting it to `'db.table'` removes that copy.

- It works on stale copies only. A copy that the applier keeps current is
  removed with `SECONDARY_UNLOAD`.
- It works whether the MySQL table still exists or not.
- History copies need `duckdb_unload_history_confirm = ON`; classic copies
  do not.
- If the MySQL table still has `SECONDARY_ENGINE = duckdb`, it is simply
  not loaded afterwards.

Until a stale history copy is discarded, a new table with the same name and
`retain_history` reattaches it on its first `SECONDARY_LOAD`, if the
structure is the same.

## Disk space

DuckDB reuses the space freed in `repository.duckdb` at checkpoints. The
file does not shrink by itself: [`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake) gives the space back. See [The lake on disk](../config/lake.md).
