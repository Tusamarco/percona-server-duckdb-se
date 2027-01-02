# History, purge and scope

This page describes how deletes reach a DuckDB copy: a plain `DELETE` is a
real delete everywhere, while a purge, a delete in a transaction tagged
`duckdb_avoid_purge`, removes rows from InnoDB and keeps them in a history
copy as archived rows. It also describes how queries choose between the
live rows and the full history with `duckdb_history_scope`.

History copies are declared with `retain_history` (see
[History copy](tables.md#history-copy)). Archived rows can be deleted or
corrected afterwards with the functions described in
[History requests](history-requests.md). A history copy holds rows that
exist nowhere else, so it requires `sync_binlog = 1` and
`innodb_flush_log_at_trx_commit = 1`, and the plugin keeps them so while
history copies exist (see
[Durability of history copies](../config/server.md#history-copies)).

## Plain DELETE {#plain-delete}

```sql
DELETE FROM orders   WHERE id = 7;   -- classic: removed from DuckDB too
DELETE FROM orders_h WHERE id = 7;   -- history: the row is a real delete, removed
                                     -- from DuckDB too (no archived row)
```

A plain `DELETE` is a correction (the row should not exist), so it is
applied as a delete everywhere, history copies included. `UPDATE` is
applied as it is, also on history tables.

## DELETE with purge {#purge}

A purge removes old rows from InnoDB while DuckDB keeps them as archived
rows. The transaction must carry the GTID tag `duckdb_avoid_purge`:

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM orders_h WHERE created_at < '2025-01-01';
SET gtid_next = 'AUTOMATIC';
```

In DuckDB the rows stay, with `__archived_at` set to the commit time of the
purge. Queries on live data skip them.

Requirements:

- `gtid_mode = ON`.
- Privileges: `TRANSACTION_GTID_TAG`, plus one of `SYSTEM_VARIABLES_ADMIN`,
  `SESSION_VARIABLES_ADMIN` or `REPLICATION_APPLIER`. These are MySQL
  privileges for setting a tagged `gtid_next`; see
  [Replication and GTIDs](https://dev.mysql.com/doc/refman/9.7/en/replication-options-gtids.html).

How the tag works:

- The tag is always `duckdb_avoid_purge`. It is fixed and cannot be
  configured.
- The tag applies to the whole transaction: put only the purge in it. On a
  classic table a tagged `DELETE` is a normal delete.
- The tag affects only the transactions of the session that set it. Other
  connections that delete at the same time do not purge: `gtid_next` is a
  session variable, and every transaction has its own GTID in the binary
  log.
- It stays in effect in that session until `gtid_next` is set back to
  `AUTOMATIC`. Do that right after the purge, or a later business delete in
  the same session would be archived instead of deleted.
- A purge that forgets the tag is a plain delete: the rows are removed from
  DuckDB too.

Behavior:

- A row purged and then inserted again with the same key: the old version
  stays archived, the new one is live.
- Large purges are fine. Transactions larger than
  [`duckdb_apply_batch_max_rows`](../reference/variables.md#duckdb_apply_batch_max_rows)
  (or [`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes))
  are applied in pieces inside one DuckDB transaction.

### Archiving partitions and truncating {#archiving-partitions}

`TRUNCATE TABLE`, `ALTER TABLE ... DROP PARTITION` and `ALTER TABLE ...
TRUNCATE PARTITION` in a transaction tagged `duckdb_avoid_purge` keep the
rows they remove as archived rows, as a purge does:

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
ALTER TABLE orders_h DROP PARTITION p2024;
SET gtid_next = 'AUTOMATIC';
```

- Untagged, these statements remove the rows from DuckDB too, as a plain
  DELETE does.
- `__archived_at` is the commit time of the statement.
- The copy is refreshed after the statement, as after other DDL; the
  removed rows are written with the refreshed copy, in one transaction.
- Rows changed after the statement and before the refresh are followed:
  a row whose key is inserted again keeps its old version archived; a
  plain DELETE in between still deletes.
- When tagged and untagged statements removed rows of the same table
  before its refresh ran (an applier far behind the source), which
  statement removed which row is unknown: every removed row is kept,
  with a warning in the error log, and
  [`duckdb_history_ddl_mixed_windows`](../reference/status.md#duckdb_history_ddl_mixed_windows)
  counts it. [History requests](history-requests.md) remove the rows that
  should be gone.
- The rows are matched by primary key: a tagged removal and a change of
  the primary key's columns before the same refresh make the refresh
  fail; the copy is kept as it was (stale), with every archived row.
- `EXCHANGE PARTITION` is refused by the server for tables with a
  secondary engine.

### Checking a purge

The status variables
[`duckdb_apply_purge_transactions`](../reference/status.md#duckdb_apply_purge_transactions)
and [`duckdb_apply_archived_rows`](../reference/status.md#duckdb_apply_archived_rows)
count the tagged purge transactions on loaded tables and the rows kept as
archived rows.

For testing, [`duckdb_apply_debug_log`](../reference/variables.md#duckdb_apply_debug_log)
writes each applied batch to the error log:

```sql
SET GLOBAL duckdb_apply_debug_log = ON;
```

```text
... deleted=0 archived=N ...; DuckDB now L live, A archived
```

## Live data or full history (duckdb_history_scope) {#scope}

[`duckdb_history_scope`](../reference/variables.md#duckdb_history_scope)
decides what queries run in DuckDB see in history tables:

| Value | Rows of a history table |
|---|---|
| `LIVE` (default) | The rows InnoDB has: archived rows are filtered out, so results match InnoDB and a query may safely run on InnoDB instead. |
| `FULL` | The live rows and the archived rows. |

`FULL` requires the `DUCKDB_HISTORY_READER` privilege, registered by the
plugin. No account has it until it is granted, root included (see
[Privileges](../reference/privileges.md)):

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
SET SESSION duckdb_history_scope = FULL;
SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ ...;   -- per query (Percona Server)
```

Without the privilege, `SET` fails with error 1227. With the hint the server
would only warn and run the query on live rows: the plugin refuses the
query instead, so a query never returns live rows when it asked for
`FULL`. The hint is the MySQL `SET_VAR` optimizer hint; see
[Optimizer hints](https://dev.mysql.com/doc/refman/9.7/en/optimizer-hints.html).
It works on Percona Server only: MySQL does not let `SET_VAR` set plugin
variables, and there the statement is refused instead of running on live
rows; use `SET SESSION` ([SET_VAR on Percona Server and
MySQL](queries.md#set_var-on-percona-server-and-mysql)).

!!! warning "On a replica"
    The `GRANT` must run on the replica itself, with `SET sql_log_bin = 0`.
    A source without the plugin does not know the privilege, so the grant
    cannot come through replication, and a `GRANT` written to the replica's
    binary log is an errant GTID. See [Replicas](../config/replicas.md).

### FULL scope never falls back to InnoDB

Under `FULL`, a query that reads a history table never runs on InnoDB,
which has only the live rows. The `duckdb_guard` plugin, loaded with the
engine, sends it to DuckDB whatever its cost, or stops it with an error:

- with `use_secondary_engine = OFF`;
- for a statement that is not a `SELECT`: `INSERT ... SELECT`,
  `CREATE ... SELECT`, and every `UPDATE`, `DELETE` or `TRUNCATE` of a
  history table or that reads one. These statements first read the rows to
  change, and InnoDB has only the live ones. `FULL` is a read scope: change
  rows under `LIVE`. A plain `INSERT` is not affected;
- when DuckDB cannot run the query (the error gives the reason);
- with `duckdb_enable = OFF`;
- when the copy is stale.

With the archived rows a primary key is no longer unique: a purged row
and a row inserted later with its key are both there. A query that shows
a column neither grouped nor aggregated because it depends on the grouped
key (`SELECT id, status FROM orders GROUP BY id`, accepted by MySQL under
`ONLY_FULL_GROUP_BY`) has no single answer there, and is refused with
[`history_key_not_unique`](../reference/refusals.md#aggregates-grouping-and-windows);
group by the column too, or aggregate it. For the same reason a statement
that reads archived rows runs without semi-joins: MySQL would turn `WHERE
x IN (SELECT id FROM orders)` into a plain join on the key, which repeats
rows when the key is there twice; the subquery stays a subquery.

`FULL` cannot be set while the guard is disabled. How the guard works is
described in [FULL scope guard](../architecture/guard.md).

```sql
SET SESSION duckdb_history_scope = FULL;
SELECT COUNT(*) FROM orders_h;             -- live + archived, or an error
SHOW GLOBAL STATUS LIKE 'duckdb_guard%';   -- forced, rejected
```

[`duckdb_guard_forced`](../reference/status.md#duckdb_guard_forced) counts
the statements sent to DuckDB only, and
[`duckdb_guard_rejected`](../reference/status.md#duckdb_guard_rejected) the
statements stopped with an error.

## A name for the full history: history views {#history-views}

`FULL` changes what the table's own name means for a whole query. To read
the live rows and the full history in the same query, or to give readers a
separate name such as `orders_history`, we create a history view:

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO 'dba'@'localhost';   -- the view's definer
SELECT duckdb_history_view('shop.orders', 'orders_history');
```

[`duckdb_history_view`](../reference/functions.md#duckdb_history_view)
creates, in the table's database (or the one named in the second argument,
`'db.view'`), the view

```sql
CREATE OR REPLACE SQL SECURITY DEFINER VIEW shop.orders_history AS
  SELECT *, CAST(duckdb_archived_at() AS DATETIME(6)) AS archived_at
    FROM shop.orders WHERE duckdb_history() = 1
  WITH CHECK OPTION;
```

`duckdb_history()` is a marker: DuckDB reads every row of the view's table
for that table reference, live and archived, and drops the condition. The
other references to `orders` in the query keep the scope of the session:

```sql
SELECT h.id, h.status, o.id IS NOT NULL AS still_live
  FROM orders_history h LEFT JOIN orders o ON o.id = h.id;
SELECT COUNT(*) FROM orders_history WHERE id NOT IN (SELECT id FROM orders);
```

Rules:

- The view's definer needs `DUCKDB_HISTORY_READER`, as under `FULL`; the
  users who read a `SQL SECURITY DEFINER` view need only `SELECT` on it.
  `duckdb_history_view` makes the caller the definer, and refuses a caller
  without the privilege. For `SQL SECURITY INVOKER`, and for the marker
  written in a query, the reader needs it. Without it the query is refused
  with [`history_view_without_privilege`](../reference/refusals.md#session-statement-and-freshness).
- A history view runs only in DuckDB, as a `SELECT`. The guard sends every
  query that reads one to DuckDB, or stops it: with `use_secondary_engine
  = OFF`, `duckdb_enable = OFF`, a stale copy, and for a statement that
  writes through the view (`INSERT`, `REPLACE`, `UPDATE`, `DELETE`) or
  reads it in a write (`INSERT ... SELECT`). Rows change through the table.
- A view that calls the marker reads exactly one table, a history table
  (what `duckdb_history_view` creates); otherwise the query is refused
  (`history_view_shape`, `history_marker_not_history`). In a view the
  marker has no argument: the view's table is the one that reads the
  history, whatever the optimizer does with the query's equalities.
- In a query, without a view, the marker names its table with a column:
  `WHERE duckdb_history(o.id) = 1`. MySQL may replace a column in a
  condition by an equal one (`JOIN ... ON l.id = o.id`) or by a constant
  (`WHERE o.id = 5`), so the marker's column must not be linked by an
  equality to another table (refused `history_marker_ambiguous`), and
  with a constant the query fails with the marker's error. A history view
  has neither limit.
- The marker is accepted only as a condition of `WHERE` or of a join's
  `ON`, combined with `AND`, as `... = 1`, `<> 0` or alone. Anywhere else
  the query is refused (`history_marker_misplaced`,
  `history_marker_argument`). If MySQL evaluates the marker (a query not
  sent to DuckDB), it fails with "a history view (or duckdb_history()) can
  be read only in DuckDB": a history view never returns live rows only.
- The history's rows repeat a primary key (a purged row and a later row
  with its key): a column shown because it depends on the grouped key is
  refused (`history_key_not_unique`), and a statement that reads a history
  view runs without semi-joins, so a subquery on the key never repeats
  outer rows.
- `archived_at` is when the row was archived: the commit time of the
  purge, `NULL` for a live row. It is shown in the session's `time_zone`,
  as MySQL shows a `TIMESTAMP` (a `DATETIME(6)` column, because MySQL has
  no cast to `TIMESTAMP`). A third argument of `duckdb_history_view` gives
  the column another name (`'purged_at'`), or leaves it out (`''`), for a
  table that has a column of that name. We use it like any column:

    ```sql
    SELECT id, archived_at FROM orders_history
      WHERE archived_at >= '2026-12-01';
    SELECT DATE(archived_at) AS day, COUNT(*) FROM orders_history
      WHERE archived_at IS NOT NULL GROUP BY DATE(archived_at);
    ```

    After `GROUP BY` it is shown only grouped or in an aggregate
    (`ungrouped_column:archived_at`). `duckdb_archived_at()` works only in
    the view, inside that cast (`history_archived_at_cast`); MySQL never
    runs it: a query that is not sent to DuckDB fails.
- `SELECT *` is expanded when the view is created: after `ALTER TABLE ...
  ADD COLUMN` the view keeps its columns until we call
  `duckdb_history_view` again, which replaces it. A `RENAME` or `DROP` of
  the table breaks the view, as for any view.
- `duckdb_history_view` requires the `duckdb_guard` plugin active, as
  `FULL` does, and is refused inside a transaction.

!!! warning "Replicas"
    The `CREATE VIEW` is written to the binary log like any other. Every
    replica that applies it needs the plugin loaded (the view names
    `duckdb_history`; without it replication stops with error 1305), and
    the view's definer needs `DUCKDB_HISTORY_READER` there too. When the
    source has no plugin (a DuckDB replica of a plain source), we create
    the view on each replica with `SET sql_log_bin = 0`:
    `duckdb_history_view` follows the session's `sql_log_bin`.
