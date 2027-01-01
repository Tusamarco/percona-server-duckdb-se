# History requests

Archived rows of a history table exist only in its DuckDB copy: InnoDB no
longer has them, so no DML reaches them. History requests are the plugin's
way to count, delete or update archived rows with MySQL's semantics. This
page describes how a request is checked, translated and applied, the local
and the replicated mode, undo, the request log and the waits. The
user-facing steps are in [History requests](../using/history-requests.md);
the functions' syntax is in [Functions](../reference/functions.md).

## The functions

The plugin registers loadable functions when it loads; they are available
in every database as long as the plugin is loaded.

| Function | Returns | Does |
|---|---|---|
| `duckdb_history_count(statement, force)` | integer | How many rows the DELETE or UPDATE would change. Nothing changes. |
| `duckdb_history_delete(statement, force [, replicate])` | text | Deletes the rows a `DELETE` statement selects. |
| `duckdb_history_update(statement, force [, replicate])` | text | Sets constant values on the rows an `UPDATE` statement selects. |
| `duckdb_history_undo(id)` | text | Undoes a request on this server, while its undo window is open. |
| `duckdb_history_undo_purge(id)` | text | Makes a request with undo final at once. |
| `duckdb_history_redact(id [, replicate])` | text | Replaces a finished request's statement in the log with `(redacted)` (erasure, DWL#17 17c). |
| `duckdb_history_restore(table, file [, options])` | text | Adds archived rows of one table from a backup copy of the repository ([Backup and restore](../operations/backup.md#history-restore)). |
| `duckdb_history_import(options)` | text | Adds archived rows from Parquet, CSV or JSON files ([Import and export](../operations/import-export.md#history-import)). |

```sql
SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- request 7: 1520 rows deleted
SELECT duckdb_history_update('UPDATE shop.orders_h SET obsolete = 1 WHERE created_at < ''2021-01-01''', FALSE);
-- request 8: 4310 rows updated
```

The arguments must be constants. In `SELECT f(...) FROM t` the function is
called once per row, but the request runs once and every row gets its
result.

### What a statement may contain

- `DELETE FROM [db.]table WHERE <condition>` or
  `UPDATE [db.]table SET col = <value> [, ...] WHERE <condition>`.
- One table with a loaded copy, without alias, `USING`, `JOIN` or
  `PARTITION`; no `ORDER BY`, `LIMIT`, subquery, modifier (`LOW_PRIORITY`,
  `QUICK`, `IGNORE`), executable comment or second statement.
- A `WHERE` clause is required. A constant one (`WHERE 1 = 1`) counts as
  none: such a statement is never executed.
- `UPDATE` values are constants (`SET flag = 1`, `SET note = 'x'`,
  `SET c = NULL`), not expressions of the row. Each column is set once; the
  primary key and generated columns cannot be set. Each value is converted
  as MySQL converts it into the column and stored exactly as a load stores
  it (collation weight, ENUM and SET index, CHAR without trailing spaces,
  TIMESTAMP in the session time zone). A value MySQL would accept only with
  a warning (out of range, truncated, NULL in a NOT NULL column) is refused.

### The force argument

- `FALSE`: only archived rows change. The condition becomes
  `(<condition>) AND __archived_at IS NOT NULL`, so the copy stays identical
  to InnoDB for LIVE queries. A table without `retain_history` has nothing
  to change and is refused.
- `TRUE`: live rows of the copy change too. If any live row changed, the
  copy no longer matches InnoDB: its state becomes `DIVERGED`
  (`INFORMATION_SCHEMA.DUCKDB_TABLES`), its queries are not offloaded (with
  `use_secondary_engine = ON` InnoDB answers; with `FORCED` they fail with
  the reason `diverged:`), the applier keeps applying, and
  `ALTER TABLE ... SECONDARY_LOAD` (a resync, history kept) brings it back.

## How a request runs

Every request goes through the same checks and the same translation, then
splits by mode.

1. **Checks.** Refused inside a transaction (`BEGIN`, or `autocommit = 0`
   with an open transaction): the change would not be part of it and could
   not roll back with it. Refused while the lake is closed
   (`duckdb_enable = OFF`), and without the
   [privileges](#privileges).
2. **Translation.** A plugin thread runs an internal session with the
   caller's `sql_mode`, `time_zone` and character sets. There the server's
   parser reads the statement, and a `SELECT` of the primary key with the
   statement's `WHERE` is prepared on the InnoDB table with offload forced
   and FULL scope. The offload translator (see
   [Query offload](offload.md)) turns the `WHERE` into DuckDB SQL and hands
   it back instead of running it. Collations, PAD SPACE and date constants
   therefore behave exactly as in InnoDB, and anything the offload cannot
   translate exactly is refused with the same reason. DuckDB's own dialect
   is never used on user text: `WHERE status = 'Obsolete'` on a `_ci`
   column would match other rows in DuckDB than in MySQL.
3. **Table privilege.** The table the server resolved needs `DELETE`
   (`duckdb_history_delete`), `UPDATE` (`duckdb_history_update`) or
   `SELECT` (`duckdb_history_count`).
4. **The copy.** If the copy is being refreshed after a DDL, the request
   waits for the refresh (see [Waits](#waits)). The table must then have a
   loaded copy.
5. **The change**, in local or replicated mode (next sections). The rows,
   the undo data and the request record are written in one DuckDB
   transaction under the applier's lock (`apply_mutex`), which serializes
   every write to the copies: a request never interleaves with a batch, a
   load or an undo.

```mermaid
flowchart TD
    A["SELECT duckdb_history_delete(...)"] --> B[Checks: no open transaction,<br/>lake open, privileges]
    B --> C[Translation in an internal session:<br/>WHERE and SET values as DuckDB SQL]
    C --> D{replicate?}
    D -->|FALSE: local| E[Wait for the applier<br/>up to the binary log end]
    E --> F[Under apply_mutex, one DuckDB transaction:<br/>undo data, DELETE or UPDATE, request record]
    D -->|TRUE: replicated| G[Plugin session inserts a row into<br/>__duckdb.history_requests, own GTID]
    G --> H[Binary log, then every replica]
    H --> I[Each server's applier applies it<br/>with its applied position]
    I --> J[The function waits for this<br/>server's applier and reports]
```

## Local mode

Local mode is the default (no third argument, or `FALSE`). Only this
server's copy changes; nothing is written to the binary log.

- Before the change, the function waits until the binlog applier has
  applied the binary log up to its current end, so the statement sees every
  row the copy will have.
- Run it on each server that has the copy, one at a time: replicas too,
  also with `super_read_only`, since nothing is written to InnoDB. We can
  stop after the first server, or undo there, before going on.
- Each server keeps its own request ids.

## Replicated mode

With the third argument `TRUE`, every server with the plugin and a copy of
the table applies the request, in binary log order.

```sql
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE, TRUE);
-- request 10: 1520 rows deleted (replicated)
```

- **The request travels as an InnoDB row.** A plugin session writes the
  request as a row of `__duckdb.history_requests` (an InnoDB table in the
  schema `__duckdb`, created at the first use) in a transaction of its own,
  with its own GTID. The row carries the source's translation: the rows to
  change and the new values as DuckDB SQL, the statement as written, who
  asked, the force flag and whether the session wanted undo.
- **Every applier applies it, the source's included.** When a server's
  binlog applier reads the row, it commits its pending batch and applies the
  request in one DuckDB transaction with its applied position, so a request
  is applied exactly once, also across a crash. Every server runs the SQL
  made on the source with the source's rules, and never parses MySQL syntax
  itself.
- **The function waits for this server's applier** and returns what it did
  here. After [`duckdb_history_request_wait_timeout`](#waits) it returns
  `request pending (replicated): in the binary log, applied by each server
  when its applier reaches it; see
  INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS (REQUEST_KEY <key>)` instead:
  the request is in the binary log and is applied when the applier gets
  there.
- **Run it on the source.** It is refused without the binary log
  (`log_bin`), with `sql_log_bin = 0` (the request would not reach the other
  servers), and on a server with `read_only` or `super_read_only`.
- **Replicas** need `log_replica_updates = ON` (the default): their applier
  reads their own binary log.
- **A server without the copy** records the request as failed and goes on;
  the applier does not stop.
- **A restore** (`duckdb_history_restore` with `'{"replicate": true}'`,
  [Backup and restore](../operations/backup.md#history-restore)) travels
  the same way, with no SQL to run: the row carries the backup file, the
  options, the source table and the counts the source found. Each applier
  restores from its own `duckdb_restore_path` and records the request as
  failed when its counts differ from the source's. A file it cannot read
  stops the applier: the restore must be applied everywhere, in binary log
  order.
- **An import** (`duckdb_history_import` with `"replicate": true`) travels
  the same way, one request per table: each server reads the batch from
  its own `duckdb_files_path`, and a file it cannot read stops the applier.
- **A redaction** (`duckdb_history_redact(id, TRUE)`, DWL#17 17c) travels
  the same way. In one transaction the plugin session writes a `REDACT` row
  that carries only the redacted request's key, and empties that request's
  own row of `__duckdb.history_requests` (statement, translation, values).
  Each applier replaces the statement of its record with that key by
  `(redacted)` and records the redaction; a server where the request can
  still be undone records it as failed. The applier reads only new rows of
  the table, so the emptied row is not applied again.
- Each server keeps its own undo and its own request ids. The `GTID` and
  `REQUEST_KEY` columns of `DUCKDB_HISTORY_REQUESTS` are the same on every
  server and link the records.

The tables of `__duckdb` are written by the plugin only: the
`duckdb_guard` plugin refuses `INSERT` and `UPDATE` on them by users,
because a row added by hand would be applied by every server. Deleting old
rows is housekeeping and is allowed.

## Undo

Undo is kept only for tables that ask for it, with the attribute
`history_undo_days`:

```sql
ALTER TABLE shop.orders_h SECONDARY_ENGINE_ATTRIBUTE =
  '{"retain_history": true, "history_undo_days": 1}';
```

N days can be at most
[`duckdb_history_undo_max_retention_days`](../reference/variables.md#duckdb_history_undo_max_retention_days)
(default 1, at most 3650); a lower maximum caps the tables above it for new
requests. The value in use is the `HISTORY_UNDO_DAYS` column of
`INFORMATION_SCHEMA.DUCKDB_TABLES`. Tables without the attribute have no
undo column, no filter and no cost.

How undo is kept:

- **A delete marks rows.** With undo, a delete sets the hidden column
  `__deleted_by` to the request id on the archived rows instead of deleting
  them: nothing is copied. While a table has marked rows, the generated SQL
  adds `"__deleted_by" IS NULL` for that table, so every query hides them.
- **An update keeps a narrow before-image**: the row key and the old values
  of the changed columns only, written in the same DuckDB transaction as
  the change.
- **Live rows changed with force are never undoable.** InnoDB has them: a
  reload restores them.
- **`duckdb_history_undo(id)`** clears the marks of a delete, or writes back
  the old values of an update. Requests on one table are undone newest
  first. Undo is local data: undoing on one server does not undo elsewhere.
- **The end of the window.** Each server's binlog applier makes requests
  final when their window has passed: it deletes the marked rows and drops
  the before-images, about once an hour and only when it has nothing to
  apply, so the apply lag never waits for it. While the plugin is off or the
  server is down nothing ends; the first idle pass after the restart catches
  up. `duckdb_history_undo_purge(id)` makes a request final at once.
- **DDL, resync, reattach and unload** first make the pending requests of
  the table final (state `final (DDL)`, `final (reload)` or
  `final (unload)`), so the rebuild of a copy never carries marks. Removing
  the attribute makes them final too (`final (undo removed)`).
- **Legal erasure.** `SET SESSION duckdb_history_undo = OFF` keeps no undo
  for this session's requests, even on a table with the attribute: the data
  must really go. The result says `undo skipped (session: duckdb_history_undo
  = OFF)`, the record has `UNDO_MODE = skipped (session)`, and the error log
  has a line. The variable cannot add undo to a table without the
  attribute.

The result of a request with undo says how to use it:

```text
request 9: 1520 rows deleted; undo possible for 1 day(s): SELECT duckdb_history_undo(9)
```

During a window, FULL queries of the table pay for hiding the marked rows.
Measured on a 30-million-row table: +3% to +14% when the deleted rows sit
together (a delete by date or key range), up to about +30% when they are
scattered over the whole table. Nothing outside the window, nothing on LIVE
queries (they exclude archived rows anyway), nothing on tables without the
attribute. During the window the deleted rows keep their space; after it,
DuckDB reuses the space at its next checkpoint.

## The request log

Every history request applied on this server (`duckdb_history_delete`,
`duckdb_history_update`, `duckdb_history_restore`, `duckdb_history_import`)
is recorded in the lake (`lake.__mysql.history_requests`), in the
same DuckDB transaction as the change, and shown by
`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`:

```sql
SELECT ID, MODE, KIND, TABLE_SCHEMA, TABLE_NAME, ROWS_CHANGED, STATE, UNDO_UNTIL
  FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS ORDER BY ID;
```

| Column | Content |
|---|---|
| `ID` | the request id on this server |
| `MODE` | `local` or `replicated` |
| `KIND` | `DELETE` or `UPDATE` |
| `TABLE_SCHEMA`, `TABLE_NAME` | the table |
| `FORCE_LIVE` | `YES` when force was TRUE |
| `ROWS_CHANGED`, `LIVE_ROWS_CHANGED` | rows changed, and of them live rows (the copy became `DIVERGED`) |
| `STATE` | `done`, `undone`, `final` (window ended), `final (purge)`, `final (DDL)`, `final (reload)`, `final (unload)`, `final (undo removed)`, or `failed: ...` for a replicated request this server could not apply |
| `REQUESTED_BY`, `REQUESTED_AT` | `user@host` and the time |
| `STATEMENT` | the statement as written |
| `UNDO_MODE` | `table`, `skipped (session)`, `none`, `none (live rows)`; NULL when not recorded |
| `UNDO_UNTIL` | end of the undo window; NULL without undo |
| `GTID`, `REQUEST_KEY` | replicated requests: the request's transaction and the source's key, the same on every server |

The table needs the `PROCESS` privilege, like `DUCKDB_TABLES`, and is empty
while the lake is closed. See
[INFORMATION_SCHEMA tables](../reference/information-schema.md). The
counters are status variables:
[`duckdb_history_requests`](../reference/status.md#duckdb_history_requests),
[`duckdb_history_request_rows`](../reference/status.md#duckdb_history_request_rows),
[`duckdb_history_request_failures`](../reference/status.md#duckdb_history_request_failures)
and
[`duckdb_history_undo_rows_final`](../reference/status.md#duckdb_history_undo_rows_final).

## Privileges

| Action | Needs |
|---|---|
| `duckdb_history_delete` | `DUCKDB_HISTORY_ADMIN` and `DELETE` on the table |
| `duckdb_history_update` | `DUCKDB_HISTORY_ADMIN` and `UPDATE` on the table |
| `duckdb_history_count` | `DUCKDB_HISTORY_ADMIN` and `SELECT` on the table |
| `duckdb_history_undo`, `duckdb_history_undo_purge`, `duckdb_history_redact` | `DUCKDB_HISTORY_ADMIN` |
| `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` | `PROCESS` |

`DUCKDB_HISTORY_ADMIN` is a dynamic privilege the plugin registers when it
loads. The translation runs with the caller's privileges, so the `WHERE`
and the values need what the same `SELECT` would need. See
[Privileges](../reference/privileges.md).

## Waits

[`duckdb_history_request_wait_timeout`](../reference/variables.md#duckdb_history_request_wait_timeout)
(session, seconds, default 300, 0 for no limit) bounds every wait of a
request:

| Wait | At the timeout |
|---|---|
| The copy is being refreshed after a DDL | error: the copy is still being refreshed; nothing changed |
| Local mode and `duckdb_history_count`: the applier must reach the binary log end | error: the applier did not reach the binary log end; nothing changed, try again |
| Replicated mode: this server's applier must apply the request | the result says the request is pending; it is in the binary log and every server applies it |

While a request waits, `SHOW PROCESSLIST` shows `Waiting for the DuckDB
binlog applier: ...` (or `Waiting for DuckDB copy refresh of db.t: ...`)
and the Performance Schema stage is `stage/duckdb/waiting for applier` (or
`stage/duckdb/waiting for copy refresh`). `KILL QUERY` ends the wait with
an error; in replicated mode it ends only the wait, not the request, which
is already in the binary log.
