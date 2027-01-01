# History requests

This page describes how we delete or correct archived rows. Archived rows
exist only in the DuckDB copy of a history table, so no DML statement
reaches them. Three functions, available as soon as the plugin is loaded,
change or count them with MySQL's semantics: `duckdb_history_delete`,
`duckdb_history_update` and `duckdb_history_count`. A table can also keep
an undo window for these requests.

The function signatures are listed in [Functions](../reference/functions.md);
the internals are described in
[History requests](../architecture/history-requests.md).

## Overview

```sql
-- how many rows a DELETE or UPDATE would change; nothing changes
SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- delete them in this server's copy
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- -> request 7: 1520 rows deleted
-- correct a historical flag
SELECT duckdb_history_update('UPDATE shop.orders_h SET obsolete = 1, note = ''migrated'' WHERE created_at < ''2021-01-01''', FALSE);
-- -> request 8: 4310 rows updated
```

Archived rows deleted by mistake, after their undo window, come back from a
backup with `duckdb_history_restore`: see
[Restore one table's history](../operations/backup.md#history-restore).
To erase a person's data everywhere, see
[Erasure requests](../operations/erasure.md).

## The statement

The first argument is one statement, as a string:

- `DELETE FROM [db.]table WHERE <condition>`
- `UPDATE [db.]table SET col = <value> [, ...] WHERE <condition>`

Rules:

- One table, with no alias, `ORDER BY`, `LIMIT`, subquery or second
  statement.
- A statement without `WHERE`, or with a constant one (`WHERE 1 = 1`), is
  never executed.
- `UPDATE` values are constants (`SET flag = 1`, `SET note = 'x'`,
  `SET d = '2020-02-29'`, `SET c = NULL`), not expressions of the row
  (`SET a = b`).
- Each value is converted as MySQL converts it into the column, and stored
  exactly as a load stores it: collation weight, ENUM / SET index, CHAR
  without trailing spaces, TIMESTAMP in the session time zone, TIME,
  DECIMAL. A value that MySQL would accept only with a warning (out of
  range, truncated, NULL in a NOT NULL column) is refused.
- The primary key and generated columns cannot be set, and each column can
  be set only once.
- The `WHERE` condition is translated by the query offload translator, in
  the caller's session settings (`sql_mode`, `time_zone`, character sets)
  and **with the caller's privileges**. Collations, PAD SPACE and dates
  behave as in InnoDB, and anything the translator cannot translate exactly
  is refused with its reason (see [Refusal reasons](../reference/refusals.md)).
- Arguments must be constants. In `SELECT ... FROM t` the request runs once.

## The force argument

The second argument, `force`:

- `FALSE` changes archived rows only. The copy stays identical to InnoDB
  for `LIVE` queries.
- `TRUE` also changes live rows of the copy. The copy then becomes
  `DIVERGED` (see `STATE` in `INFORMATION_SCHEMA.DUCKDB_TABLES`): its
  queries run on InnoDB (`use_secondary_engine = ON`) or fail with
  `diverged:` (`FORCED`), and `ALTER TABLE ... SECONDARY_LOAD` (a resync,
  which keeps the history) brings it back.

## Local and replicated requests

### Local (default)

Only this server's copy changes; nothing goes to the binary log. Run the
request on each server (replicas too, also with `super_read_only`), one at
a time: we can stop, or undo, after the first one.

### Replicated

With a third argument `TRUE`, every server with the plugin and a copy of the
table applies the request, in binary log order:

```sql
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE, TRUE);
-- -> request 10: 1520 rows deleted (replicated)
```

How it works:

- The request is written as a row of `__duckdb.history_requests` (an
  InnoDB table created at the first use) by a plugin session, in a
  transaction of its own with its own GTID.
- Each server's binlog applier, the source's included, applies it with the
  source's translation (the rows and the new values as DuckDB SQL), in one
  DuckDB transaction together with its applied position.
- The function waits for this server's applier and returns what it did
  here. After [`duckdb_history_request_wait_timeout`](../reference/variables.md#duckdb_history_request_wait_timeout)
  seconds (default 300) it returns
  `request pending (replicated): ... (REQUEST_KEY <key>)` instead: the
  request is in the binary log and is applied when the applier gets there.
  `KILL QUERY` also ends the wait, not the request.
- A server whose copy is missing records the request as `failed: ...` and
  goes on.
- Each server keeps its own undo and its own request ids. The `GTID`
  column of `DUCKDB_HISTORY_REQUESTS` links them.
- `__duckdb` is written by the plugin only: `INSERT` and `UPDATE` by users
  are refused; deleting old rows is allowed.

Requirements:

- Run it on the source. It is refused with `sql_log_bin = 0`, with
  `read_only` / `super_read_only`, or without the binary log.
- Replicas need `log_replica_updates = ON` (the default), since their
  applier reads their own binary log.

## Privileges

- `duckdb_history_delete`: `DUCKDB_HISTORY_ADMIN` and `DELETE` on the table.
- `duckdb_history_update`: `DUCKDB_HISTORY_ADMIN` and `UPDATE` on the table.
- `duckdb_history_count`: `DUCKDB_HISTORY_ADMIN` and `SELECT` on the table.

The `WHERE` condition and the values need the privileges that the same
`SELECT` would need. See [Privileges](../reference/privileges.md).

## Execution

- Refused inside a transaction (`BEGIN`, or `autocommit = 0` with an open
  transaction): the change is not part of it and could not roll back with
  it.
- Before it runs, the request waits until the binlog applier has applied
  the binary log up to now, at most `duckdb_history_request_wait_timeout`
  seconds (default 300). After that: an error, and nothing changed.
- It then runs under the applier's lock, in one DuckDB transaction together
  with its record.
- While a copy is being refreshed after a DDL, requests on it wait up to
  `duckdb_history_request_wait_timeout` (see [DDL](ddl.md)).

## The record of each request

Each request is recorded in `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`
(id, mode, table, force, rows and live rows changed, state, undo, who, when,
the statement); see
[History requests table](../operations/troubleshooting.md#history-requests-table)
and [INFORMATION_SCHEMA tables](../reference/information-schema.md).
The status variables
[`duckdb_history_requests`](../reference/status.md#duckdb_history_requests),
[`duckdb_history_request_rows`](../reference/status.md#duckdb_history_request_rows)
and [`duckdb_history_request_failures`](../reference/status.md#duckdb_history_request_failures)
count the requests done on this server, the rows they changed, and the
requests refused or failed.

## Undo {#undo}

Undo is kept only for tables that ask for it. A table with
`"history_undo_days": N` in its `SECONDARY_ENGINE_ATTRIBUTE` (see
[SECONDARY_ENGINE_ATTRIBUTE](tables.md#secondary-engine-attribute)) keeps N
days to undo its history requests on the server where they ran. N is at most
[`duckdb_history_undo_max_retention_days`](../reference/variables.md#duckdb_history_undo_max_retention_days)
(default 1).

```sql
ALTER TABLE shop.orders_h SECONDARY_ENGINE_ATTRIBUTE =
  '{"retain_history": true, "history_undo_days": 1}';   -- no reload of the copy
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- -> request 9: 1520 rows deleted; undo possible for 1 day(s): SELECT duckdb_history_undo(9)
SELECT duckdb_history_undo(9);          -- the rows are back
SELECT duckdb_history_undo_purge(9);    -- or: final now, the rows are gone
```

How undo works:

- A delete with undo marks the archived rows instead of deleting them
  (hidden column `__deleted_by`); every query hides the marked rows. An
  update keeps the old values of the changed columns. Nothing is copied.
- A [restore from a backup](../operations/backup.md#history-restore) keeps
  the keys of the rows it added and the old values of the rows it replaced;
  its undo removes the first and puts the second back. When it becomes
  final, the restored rows stay.
- Live rows changed with `force` are never undoable: InnoDB has them, and a
  reload restores them.
- The requests on a table are undone newest first.
- When the window ends, the binlog applier makes the request final (the
  marked rows deleted, the old values dropped) when it is idle, about once
  an hour. `duckdb_history_undo_purge` does it at once. The status variable
  [`duckdb_history_undo_rows_final`](../reference/status.md#duckdb_history_undo_rows_final)
  counts the rows made final.
- `SET SESSION duckdb_history_undo = OFF` keeps no undo for this session's
  requests, even on such a table. This is for legal erasure, when the data
  must really go. The result, the record (`UNDO_MODE = skipped (session)`)
  and the error log say so. See
  [`duckdb_history_undo`](../reference/variables.md#duckdb_history_undo)
  and the full procedure in [Erasure requests](../operations/erasure.md).
- `duckdb_history_redact(id [, TRUE])` replaces a finished request's
  statement in the log with `(redacted)`, for statements that hold data
  that must go ([`duckdb_history_redact`](../reference/functions.md#duckdb_history_redact)).
- A DDL that reloads the copy, a resync or reattach, and an unload first
  make the pending requests final (`final (DDL)`). A column change applied
  in place does the same.

!!! note "Cost of an undo window"
    During a window, `FULL` queries of that table hide the marked rows.
    Measured: +3% to +14% when the deleted rows sit together (a delete by
    date or key range), up to about +30% when they are scattered over the
    whole table. There is no cost outside the window, none on `LIVE`
    queries, and none on tables without the attribute.
