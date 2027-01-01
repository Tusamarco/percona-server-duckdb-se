# FULL scope guard

This page describes how the plugin makes sure that a query reading a history
table under `duckdb_history_scope = FULL` never returns InnoDB's answer:
the two query scopes, the `duckdb_guard` audit plugin, the table access
events it listens to, how it marks a statement to run only in the secondary
engine, what it stops with an error, and the privilege that FULL scope
requires. How history tables are created, purged and queried is described in
[History, purge and scope](../using/history.md).

## Two scopes

A table declared with `SECONDARY_ENGINE_ATTRIBUTE '{"retain_history": true}'`
is a history table: InnoDB keeps only the live rows, while its DuckDB copy
also keeps the rows purged from InnoDB, marked with `__archived_at`.
[`duckdb_history_scope`](../reference/variables.md#duckdb_history_scope)
decides what a query sees in such a table. It exists at global and session
level and can be set for one statement with the `SET_VAR`
[optimizer hint](https://dev.mysql.com/doc/refman/9.7/en/optimizer-hints.html)
on Percona Server (on MySQL with `SET SESSION`: see below, "The guard's
other duties").
It affects only history tables; other tables behave as a classic secondary
engine copy.

| | `LIVE` (default) | `FULL` |
|---|---|---|
| The table name means | the live rows only | live and archived rows |
| Where the query can run | InnoDB or DuckDB, same result | DuckDB only |
| How DuckDB reads the table | `WHERE "__archived_at" IS NULL` added | no filter |
| If DuckDB cannot run the query | InnoDB answers (same rows) | an error, never InnoDB |

Under `LIVE` a fallback to InnoDB is safe: both engines hold the same live
rows, so the answer is the same. Under `FULL` it is not: InnoDB has no
archived rows, and an InnoDB answer would silently return the live rows
only. Returning 90 days of data when the query asked for five years is the
worst possible outcome, so under `FULL` a query that cannot run in DuckDB
must fail.

## Why an audit plugin

The engine's own hooks are not enough to prevent the silent fallback. With
`use_secondary_engine = OFF`, or when the server decides not to try the
secondary engine (the cost is below `secondary_engine_cost_threshold`), the
engine's hooks are never called, and the query runs on InnoDB.

The library `ha_duckdb.so` therefore contains a second plugin,
`duckdb_guard`, an audit plugin loaded by the same `plugin-load-add`. It
closes the gap without changes to the server, with two facilities the server
already has:

- **Table access events.** The server raises table access events in
  `open_tables()`, before it decides between the primary and the secondary
  engine and before any row is read.
- **Secondary-only statements.** The server supports statements that can
  execute only in a secondary engine
  (`LEX::set_execute_only_in_secondary_engine()`; MySQL uses it for
  `CUBE` and `GROUPING SETS`). Such a statement is treated as with
  `use_secondary_engine = FORCED`: no cost threshold, and a failure to
  offload is an error, never a fallback.

The engine refuses `SET duckdb_history_scope = FULL` while the guard plugin
is not active (`duckdb_history_scope=FULL requires the duckdb_guard plugin,
which is not active`).

## What the guard checks

The guard subscribes to table access events of the subclasses READ, INSERT,
UPDATE and DELETE. The server raises them as follows: a SELECT raises READ
for every table; an UPDATE raises UPDATE for the updated tables and READ for
the others; a DELETE (and TRUNCATE) raises DELETE for every table of the
statement, including tables read in a subquery; INSERT ... SELECT raises
INSERT for the target and READ for the others.

On each READ, UPDATE or DELETE event, `on_table_access()` in
`duckdb_guard.cc` runs these checks in order:

1. Replication applier threads and other system threads are ignored: they
   read and write InnoDB as they must. FULL scope concerns user reads only.
2. A table without a copy in the plugin's registry, or whose copy is not a
   history copy, is ignored.
3. If the effective scope is not `FULL` (including a `SET_VAR` hint), the
   statement is not touched. A prepared statement the guard marked
   secondary-only under `FULL` and executed again under `LIVE` gets its
   mark cleared, since the server never clears it.
4. An UPDATE or DELETE event (UPDATE, DELETE or TRUNCATE of a history
   table, or reading one in such a statement) is stopped: these statements
   first read the rows to change, and InnoDB has only the live ones. FULL is
   a read scope; rows are changed under `LIVE`.
5. A statement that is not a SELECT is stopped: INSERT ... SELECT,
   CREATE TABLE ... SELECT and other statements that read a history table
   and also write. Only a SELECT can read archived rows.
6. With `use_secondary_engine = OFF` the statement is stopped.
7. With the DuckDB repository closed (`duckdb_enable = OFF`) the statement
   is stopped.
8. If the copy is being rebuilt after a DDL, the statement waits for the
   rebuild, at most
   [`duckdb_offload_wait_timeout_ms`](../reference/variables.md#duckdb_offload_wait_timeout_ms),
   and is stopped if the rebuild is not done by then (see
   [DDL refresh](ddl-refresh.md)).
9. If the copy is not usable (stale, or waiting for a refresh), the
   statement is stopped.
10. Otherwise the guard marks the statement secondary-only with
    `set_execute_only_in_secondary_engine()`, once per statement, and
    increments [`duckdb_guard_forced`](../reference/status.md#duckdb_guard_forced).

A plain INSERT reads nothing and is not checked for scope.

History views (DWL#17 17d) get the same treatment under `LIVE`. When a
statement reads a history table through a view whose definition names
`duckdb_history(` (or names the marker in its own text), step 3 does not
skip it: checks 4 to 10 apply as under `FULL`, with messages that name the
view ("the history view db.v ..."). On an INSERT event, an INSERT or
REPLACE whose target is a history view is stopped too: MySQL would evaluate
the view's `WITH CHECK OPTION`, and a history view is read-only. The guard
only forces DuckDB execution; the offload translator decides which table
reference loses the archived filter, and checks the marker's place and the
definer's privilege. See [History views](../using/history.md#history-views).

Each stop raises error 3877 with a message that names the table and the
reason, for example
`duckdb_history_scope=FULL requires DuckDB execution, but use_secondary_engine=OFF (db.orders is a history table)`,
and increments [`duckdb_guard_rejected`](../reference/status.md#duckdb_guard_rejected).
The checks run before the server has read any row.

## After the mark

A marked statement goes through the normal [query offload](offload.md)
path, with these differences:

- The cost threshold and `duckdb_offload_min_rows` do not apply: the query
  is tried in DuckDB whatever its cost.
- The translation reads the history table without the `__archived_at`
  filter.
- The wait for the session's own writes
  ([`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied))
  has no time limit, because there is no InnoDB answer to fall back to;
  `KILL QUERY` and `max_execution_time` stop it.
- Any refusal is an error. The server asks the engine for the reason
  (`find_secondary_engine_offload_fail_reason`), so the client gets the
  plugin's reason, for example `unsupported_function:upper`, not a generic
  message.
- An unsigned subtraction that goes below 0 on a row DuckDB evaluates ends
  with MySQL's error 1690, where a `LIVE` query would be answered by
  InnoDB.

## Rules for FULL scope

- **No silent fallback.** A query touching a history table under `FULL`
  runs in DuckDB or fails with a clear error.
- **Reads only.** Writes always go to InnoDB. UPDATE, DELETE and TRUNCATE
  of a history table, and statements that write and also read one
  (INSERT ... SELECT, UPDATE or DELETE with a subquery, CREATE TABLE ...
  SELECT), are rejected under `FULL`. Rows are changed under `LIVE`;
  archived rows are changed with the history functions described in
  [History requests](../using/history-requests.md).
- **Own writes.** DuckDB sees only committed and applied changes. A query
  in a transaction that has already written is refused
  (`written_in_transaction`), and MySQL does not use a secondary engine in
  a multi-statement transaction at all, so under `FULL` such a read fails.
- **Resolution time.** The scope is resolved when the statement executes,
  not when it is prepared or when a view or a stored routine is created.
- **Same global value everywhere.** Different global values on different
  servers would make the same query return different answers depending on
  where it is routed. Set the global value in the configuration file of
  every server.

## The DUCKDB_HISTORY_READER privilege

Archived rows were removed from InnoDB on purpose, so reading them needs a
dynamic privilege, `DUCKDB_HISTORY_READER`, registered by the plugin. No
account has it until it is granted, `root` included.

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
SET SESSION duckdb_history_scope = FULL;
SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ COUNT(*) FROM orders_h;
```

The privilege is checked twice:

- when the variable is set (`SET SESSION`, `SET GLOBAL`): without it the
  statement fails with error 1227. For a `SET_VAR` hint the server turns
  that error into a warning and would run the statement on live rows; the
  guard refuses it at its first table access (see "The guard's other
  duties");
- when a query is translated: a session can inherit `FULL` from the global
  value, so the generator refuses the query without the privilege
  (`history_scope_full_without_privilege`).

On a replica the GRANT must run on the replica itself, with
`SET sql_log_bin = 0`: a source without the plugin does not know the
privilege, and a GRANT written to the replica's binary log would be an
errant transaction. See [Replicas](../config/replicas.md) and
[Privileges](../reference/privileges.md).

## The guard's other duties

The same audit plugin carries five checks that are not about scope,
because they need the same server events:

- **`SET_VAR` hints the server would ignore.** A `SET_VAR` hint on a
  `duckdb_` variable either applies or the statement fails. MySQL never
  lets `SET_VAR` set a plugin variable (Percona Server does): it ignores
  the hint with warning 3637 (`ER_NOT_HINT_UPDATABLE_VARIABLE`) and runs
  the statement with the session value, so `SET_VAR(duckdb_history_scope =
  FULL)` would read live rows only. Both servers also ignore a misspelled
  name (`ER_UNRESOLVED_HINT_NAME`). At the post-parse event, before the
  statement runs, the guard looks for these warnings on a `duckdb_` name
  among the parser's conditions of the current statement and refuses it,
  pointing to `SET SESSION`. An error at that point also fails a `PREPARE`,
  and a `CREATE PROCEDURE` whose body has such a hint. Only the current
  statement's parser warnings count (the server marks them with
  `DA_KEEP_PARSE_ERROR`): a warning kept from the previous statement for
  `SHOW WARNINGS` does not. On Percona Server a hint that does reach the
  variable can still be dropped when it is applied, at the start of
  execution: the server turns the variable's check error into a warning,
  for `duckdb_history_scope = FULL` without `DUCKDB_HISTORY_READER` or a
  wrong value. At the statement's first table access, before anything is
  read, the guard looks for those warnings (on a `duckdb_` variable or
  naming the privilege) and refuses the statement too. See [SET_VAR on
  Percona Server and MySQL](../using/queries.md#set_var-on-percona-server-and-mysql).

- **Writes the binary log would not carry in full.** A copy follows the
  binary log only, so on a server with the binary log enabled a write to a
  table with a copy is refused before
  anything changes when it would not reach the binary log as full row
  images: `sql_log_bin = 0`, `binlog_format` other than ROW, or
  `binlog_row_image` other than FULL. TRUNCATE is logged as a statement in
  any format, so only `sql_log_bin` matters for it. The replication applier,
  system threads and the plugin's own sessions are not checked.
- **The statement after a DDL.** At the end of a DDL on a table with a
  copy, the guard records the binary log position to wait for; at the start
  of the session's next statement (the pre-parse event, before any lock is
  held) it waits for the copy's refresh
  ([`duckdb_ddl_wait_refresh`](../reference/variables.md#duckdb_ddl_wait_refresh)).
  See [DDL refresh](ddl-refresh.md).
- **Durability of history copies.** While history copies exist, the
  guard refuses `SET GLOBAL`, `SET PERSIST` and `SET PERSIST_ONLY` of
  `sync_binlog` or `innodb_flush_log_at_trx_commit` to anything but the
  constant 1, at the global variable set event, before the value changes.
  The event carries the text of the value, not its result, so an
  expression or a user variable is refused even when it is 1. See
  [Durability of history copies](../config/server.md#history-copies).
- **Internal sessions and read-only servers.** The plugin's internal
  sessions (the refresh after a DDL) write only to DuckDB; at their
  pre-parse event the guard lets them pass `read_only` and
  `super_read_only`, as the replication applier does.

The tables of the history requests schema are written by the plugin only:
the guard also refuses user inserts and updates there (see
[History requests](history-requests.md)).

## Monitoring

```sql
SHOW GLOBAL STATUS LIKE 'duckdb_guard%';
```

| Status variable | Counts |
|---|---|
| [`duckdb_guard_forced`](../reference/status.md#duckdb_guard_forced) | statements marked secondary-only (FULL scope reads sent to DuckDB) |
| [`duckdb_guard_rejected`](../reference/status.md#duckdb_guard_rejected) | statements the guard stopped with an error: the scope checks above and the other duties (writes the binary log would not carry in full, ignored `SET_VAR` hints, history requests tables, durability settings) |

A `FULL` query that the guard let through but DuckDB could not run is
counted in
[`duckdb_offload_refused`](../reference/status.md#duckdb_offload_refused),
with its reason in
[`duckdb_offload_last_refusal`](../reference/status.md#duckdb_offload_last_refusal).
