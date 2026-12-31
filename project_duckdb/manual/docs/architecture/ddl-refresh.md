# DDL refresh

A DDL statement on a table with a DuckDB copy is never refused, locally or
through replication. The binlog applier brings the copy in line when it
reads the statement in the binary log, in binary log order. This page
describes how: which statements change the copy, the change in place, the
rebuild on the refresh worker with its two-transaction load, deferral until
a later `RENAME TABLE`, what happens to history copies, how the session's
next statement waits for the refresh, and the counters. The user view is in
[DDL](../using/ddl.md); the applier itself is described in
[Binlog applier](applier.md).

## DDL never blocks replication

The plugin declares that the secondary engine supports DDL, so the server
allows `ALTER TABLE`, `TRUNCATE TABLE`, `RENAME TABLE` and partition
statements on a table with a copy. The statement runs on InnoDB as usual
and is written to the binary log. The applier reads it like any other
event, after the changes that precede it, and adapts the copy.

A copy that cannot follow a statement is marked stale, with the reason in
the error log; the applier goes on with the other tables. A DDL never stops
the applier and never stops replication.

## What each statement does to the copy

The applier reads the statement text from the binary log (`duckdb_ddl`). It
does not need the whole MySQL grammar: only which tables change shape or
data, which are renamed, and which columns are renamed. An `ALTER TABLE`
clause it does not know counts as a change: a needless rebuild is safe, a
missed one is not.

| Statement | What happens to the copy |
|---|---|
| `RENAME TABLE a TO b` (also across schemas), `ALTER TABLE a RENAME TO b` | Renamed in the repository; data and history kept. |
| `ALTER TABLE` with only column clauses: `ADD [COLUMN]`, `DROP [COLUMN]`, `RENAME COLUMN`, `CHANGE`, `MODIFY` | Changed in place when the copy allows it, otherwise rebuilt (see [Change in place](#change-in-place)). |
| `MODIFY` / `CHANGE` with another type, nullability or collation, `CONVERT TO`, `ENGINE`, a primary key change (`ADD` / `DROP PRIMARY KEY`, `DROP INDEX PRIMARY`), `TRUNCATE TABLE`, `DROP` / `TRUNCATE` / `EXCHANGE PARTITION`, `DISCARD` / `IMPORT TABLESPACE`, unknown clauses | Rebuilt from InnoDB on the refresh worker. |
| `SECONDARY_ENGINE_ATTRIBUTE` alone | `history_undo_days` changed: metadata only. `retain_history` added: rebuilt. `retain_history` removed: refused, the copy becomes stale (the archived rows would be lost). |
| Index changes (`ADD` / `DROP INDEX`, `CREATE INDEX`, `RENAME INDEX`), `ALTER COLUMN ... SET` / `DROP DEFAULT`, `COMMENT`, `ALGORITHM`, `LOCK`, `FORCE`, table options, `DEFAULT CHARSET`, `ADD` / `REORGANIZE` / `COALESCE` / `REMOVE PARTITIONING`, `PARTITION BY`, foreign keys and checks | Nothing: the rows and columns of the copy do not change, and the copy has no partitions. |
| `DROP TABLE`, `SECONDARY_ENGINE = NULL` | Handled by the server through the plugin, not by the applier ([Load, unload and drop](../using/load-unload.md)). |

!!! note "Partitions and history"
    `TRUNCATE`, `DROP PARTITION` and `TRUNCATE PARTITION` in a transaction
    tagged `duckdb_avoid_purge` keep the removed rows of a history copy as
    archived rows. The refresh finds them by replaying the binary log
    between the statement and its load per primary key, and by comparing
    the old copy with InnoDB for the keys no row change touched; the rows
    are written with the rebuilt copy, in its first transaction
    ([Archiving partitions](../using/history.md#archiving-partitions),
    DWL-17).

## Order of operations

When the reader meets a DDL statement that concerns loaded tables:

1. It waits until no refresh of the same tables is queued or running on the
   refresh worker: the statement applies to the copy that refresh builds.
2. It ignores tables whose copy was loaded (or refreshed) after the
   statement: their load already has its effect. A stale copy is renamed
   with its table but never refreshed.
3. It commits the pending batch and waits for it, so the changes before the
   statement reach the copy as it was.
4. It applies the renames.
5. For each table to refresh, it tries a change in place on the reader; if
   the copy cannot take it, it queues a rebuild on the refresh worker.
6. It applies attribute-only changes.

```mermaid
flowchart TD
    D[DDL event read] --> W[Wait for queued refreshes<br/>of the same tables]
    W --> P[Commit the pending batch]
    P --> R{RENAME?}
    R -->|yes| RN[Rename the copy]
    R -->|no| C{Only column clauses?}
    RN --> C
    C -->|yes| IP{Copy allows<br/>a change in place?}
    IP -->|yes| IPD[ALTER the DuckDB table<br/>on the reader]
    IP -->|no| Q
    C -->|no| Q[Mark REFRESHING<br/>queue to the refresh worker]
    Q --> RW[Refresh worker:<br/>internal SECONDARY_LOAD]
    RW --> OK[Copy LOADED<br/>at a new load position]
    RW -->|table not found| DEF[REFRESH_PENDING<br/>until a later RENAME]
    RW -->|cannot follow| ST[STALE]
```

Both the change in place and the rebuild run through an internal
`ALTER TABLE db.t SECONDARY_LOAD` in a plugin session, with
`sql_log_bin = 0`, so nothing is written to the binary log. On a replica
with `super_read_only = ON` the `duckdb_guard` plugin lets that internal
session pass the read-only check, as the replication applier does; with the
guard turned off, refreshes on such a replica fail and the copies become
stale ([Replicas](../config/replicas.md)).

## Change in place

A refresh reloads the whole table. A column change instead is applied to
the copy with `ALTER TABLE` in DuckDB, in a fraction of a second whatever
the table size, when the copy allows it. The applier tries this on the
reader thread itself (it is short) when every changing clause of the
statement is a column clause.

The copy's column definitions are recorded at its load. The change is made
in place only if those definitions, with the statement's changes, give
exactly the table's columns now: names, types, nullability, collation,
ENUM and SET values, and primary key. Otherwise the copy is rebuilt. In
particular:

- an added column whose existing rows MySQL computes is rebuilt:
  `AUTO_INCREMENT`, a generated column, an expression or
  `CURRENT_TIMESTAMP` default, `NOT NULL` without a default;
- when the applier is behind and the table has changed again since the
  statement, the rebuild brings the copy to the current definition;
- a copy loaded by an earlier version has no recorded definitions: its
  first column change is a rebuild, the next ones can be in place;
- a stale or diverged copy is never changed in place.

In place, the existing rows get the added column's default, converted as
the load converts a row; the archived rows of a history copy keep NULL, as
a rebuild gives them. Hidden weight and ENUM / SET index columns follow
their column. The change, the defaults and the registry row are written in
one DuckDB transaction under the repository's apply lock. The load position
does not change: the changes after the statement are still to apply.
Pending history requests on the table become final first, as with a
rebuild. [`duckdb_apply_ddl_in_place`](../reference/status.md#duckdb_apply_ddl_in_place)
counts these changes.

## Rebuild on the refresh worker

Any other change is a rebuild, which reads the whole table from InnoDB. It
runs on the applier's refresh worker so that the other tables keep being
applied meanwhile.

**Queueing.** The reader marks the copy `refreshing` in the repository's
registry (state `REFRESHING` in
[`INFORMATION_SCHEMA.DUCKDB_TABLES`](../reference/information-schema.md))
and queues a refresh job. The mark is durable: a refresh not finished at a
stop or a crash is queued again at the next start. The worker runs the jobs
one at a time, in the order of the DDL statements, with its own DuckDB
connection.

**No change is lost.** While the copy is refreshing, the reader skips the
table's row events. The internal `SECONDARY_LOAD` blocks writes to the
table (`MDL_SHARED_NO_WRITE`) from before it reads its binary log position
until its registry write, so every change to the table is either before
that position, and in the load, or after it, and applied as usual.

**The two-transaction load.** The rebuild is the same load as
`SECONDARY_LOAD`:

1. **T1, the data.** In a first DuckDB transaction the load creates a build
   table `<table>__duckdb_build`, scans the InnoDB table and appends every
   row with the DuckDB Appender, converted as the copy stores it. It checks
   that the row count matches, then commits. No registry write happens in
   T1, so a long load does not conflict with the applier.
2. **T2, the swap.** In a short second transaction, under the repository's
   apply lock: for a history copy the archived rows are copied from the old
   copy into the build table; the old copy is dropped; the build table is
   renamed to the table's name; the registry row is written with the new
   load position. Then it commits.

Until T2 commits, the old copy stays as it was. A crash between T1 and T2
leaves only the build table, which is dropped when the repository opens.

**Meanwhile.**

- Queries on the table run on InnoDB (refusal `table_refreshing`); with
  `use_secondary_engine = FORCED` they fail with "The DuckDB copy is being
  refreshed after a DDL".
- Under `duckdb_history_scope = FULL` queries wait for the refresh up to
  `duckdb_offload_wait_timeout_ms`, then fail: InnoDB has no archived rows
  to offer.
- History requests on the table wait up to
  `duckdb_history_request_wait_timeout`.
- A later DDL on the same table is applied after the refresh.
- Pending history requests on the table become final before the swap
  (`final (DDL)` in `DUCKDB_HISTORY_REQUESTS`).

**Progress.** `DUCKDB_TABLES` shows `REFRESH_ROWS_DONE` and
`REFRESH_ROWS_TOTAL` (InnoDB's estimate) while the table is `REFRESHING`;
the worker's internal session reports no stage, but a statement that waits
for the refresh shows `stage/duckdb/waiting for copy refresh`
([Performance Schema stages](../reference/stages.md)).
[`duckdb_apply_refresh_queue`](../reference/status.md#duckdb_apply_refresh_queue)
counts the refreshes queued or running.

## History copies across DDL

A history copy holds rows that exist nowhere else, so every refresh keeps
them:

- The archived rows are copied into the new copy, converted to the new
  column types. Renamed columns keep their values (the statement's
  `RENAME COLUMN` and `CHANGE` clauses are followed). ENUM and SET indexes
  are recomputed with the new definition (a value no longer in it gets 0),
  and collation weights are computed again.
- `TRUNCATE TABLE` on a history table rebuilds the copy: the live rows are
  replaced by InnoDB's (none), the archived rows stay.
- Rows purged between the DDL and the refresh's load are no longer in
  InnoDB, and the old copy never received their purges (the reader skips a
  refreshing table). The load therefore reads the binary log from the DDL
  to its own position, under every name the table had meanwhile, takes the
  rows deleted by transactions tagged `duckdb_avoid_purge`, and adds them as
  archived rows with their last values and the purge's commit time. The
  error log reports `... rows purged since the DDL kept as archived rows`.
  Those binary logs must still exist: if one was purged, the refresh fails
  and the copy becomes stale, with its archived rows kept.
- An archived value that cannot be converted to the new type makes the
  refresh fail: the copy becomes stale and keeps its archived rows.
- Removing `retain_history` through DDL is always refused.

## RENAME TABLE and deferred refreshes

`RENAME TABLE` (and `ALTER TABLE ... RENAME TO`) renames the copy in the
repository, across schemas too, with its data and history. The copy is
renamed even when it is stale.

A rebuild finds the table by its current name. When the applier is behind,
the table may have been renamed since the statement, for example
`ALTER TABLE t ...` followed by `RENAME TABLE t TO t_old, t_new TO t`, as
online schema change procedures do. The internal load then finds no table.
The copy is marked `refresh_pending` (state `REFRESH_PENDING`) with the
column renames and the position of the DDL, and the refresh is **deferred**:
when the reader reaches the `RENAME TABLE` of that table, it renames the
copy and refreshes it under the new name. Column renames of several
statements in between are composed. A table dropped meanwhile has no copy
any more: the server unloaded it at the `DROP TABLE`.
[`duckdb_apply_ddl_deferred`](../reference/status.md#duckdb_apply_ddl_deferred)
counts deferred refreshes.

## When a copy cannot follow

The copy is marked stale, the error log says why, and
[`duckdb_apply_ddl_failures`](../reference/status.md#duckdb_apply_ddl_failures)
grows, when:

- the table has no primary key any more, or a column type is not supported;
- an archived value cannot be converted;
- `retain_history` is removed;
- a binary log needed to keep the rows purged since the DDL was purged;
- the refresh fails otherwise (for example under `super_read_only` with the
  guard plugin off).

A stale copy is detached: a later DDL never refreshes it (a `RENAME TABLE`
still renames it). It comes back only with an explicit `SECONDARY_LOAD`: a
classic copy after `SECONDARY_UNLOAD`, a history copy reattached after a
structure check ([Detach and reattach](../using/detach-reattach.md)).

## The session's next statement waits

The DDL statement itself cannot wait for the refresh: it holds the table's
metadata lock until the server answers, and the refresh needs that lock.
With [`duckdb_ddl_wait_refresh`](../reference/variables.md#duckdb_ddl_wait_refresh)
`= ON` (default) the **next statement** of the session waits instead, so
whatever the session runs after a DDL sees the copy in DuckDB, and scripts
need no waiting loop:

1. At the end of a successful DDL on a table with a copy, the `duckdb_guard`
   plugin records the binary log position of the statement for the session.
2. At the start of the session's next statement, before it takes any lock,
   the session waits until the applier has passed that position, then until
   the refresh worker has finished the table's rebuild, both within one
   timeout.

```sql
ALTER TABLE orders ADD COLUMN channel VARCHAR(10) NOT NULL DEFAULT 'web';
SELECT channel, COUNT(*) FROM orders GROUP BY channel;   -- waits, then runs in DuckDB
```

- [`duckdb_ddl_wait_refresh_timeout`](../reference/variables.md#duckdb_ddl_wait_refresh_timeout)
  (seconds, default 0: until done) limits the wait; `KILL QUERY` ends it.
  Either way the DDL is committed; until the refresh is done, queries on the
  table run on InnoDB (under `duckdb_history_scope = FULL` they wait).
- Both variables are session and global, and can be set with a `SET_VAR`
  hint. `SET SESSION duckdb_ddl_wait_refresh = OFF` before a series of DDL
  statements skips the waits; each refresh still happens.
- The replication applier and the plugin's own sessions never wait; neither
  do `SECONDARY_LOAD` and `SECONDARY_UNLOAD` (they are synchronous), nor a
  session under `LOCK TABLES`.
- While it waits, `SHOW PROCESSLIST` shows the progress, for example
  `Waiting for DuckDB copy refresh of shop.orders: 2400000 of about 5000000
  rows (48%), 35 s`, and the Performance Schema stage is
  `stage/duckdb/waiting for copy refresh`, with `WORK_COMPLETED` and
  `WORK_ESTIMATED`.
- The error log records a wait of one second or more, and a wait that
  stopped (`KILL QUERY`, the timeout, or the applier not running).

DML needs nothing similar: an offloaded query already waits for the
session's last commit (`duckdb_offload_wait_applied`, see
[Binlog applier](applier.md#freshness-for-queries)).

## Counters

| Status variable | Meaning |
|---|---|
| [`duckdb_apply_ddl_refreshes`](../reference/status.md#duckdb_apply_ddl_refreshes) | Copies rebuilt after DDL. |
| [`duckdb_apply_ddl_in_place`](../reference/status.md#duckdb_apply_ddl_in_place) | Column changes made in place. |
| [`duckdb_apply_ddl_renames`](../reference/status.md#duckdb_apply_ddl_renames) | Copies renamed. |
| [`duckdb_apply_ddl_deferred`](../reference/status.md#duckdb_apply_ddl_deferred) | Refreshes deferred to a later rename. |
| [`duckdb_apply_ddl_failures`](../reference/status.md#duckdb_apply_ddl_failures) | Copies marked stale because they could not follow a statement (also partial row images and DML logged as text). |
| [`duckdb_apply_refresh_queue`](../reference/status.md#duckdb_apply_refresh_queue) | Rebuilds queued or running on the refresh worker. |
| [`duckdb_apply_time_refresh_worker_us`](../reference/status.md#duckdb_apply_time_refresh_worker_us) | Time of the refresh worker's loads, in microseconds. |
| [`duckdb_apply_time_refresh_us`](../reference/status.md#duckdb_apply_time_refresh_us) | Time of the changes in place and attribute updates made by the reader itself, in microseconds. |

The error log notes each outcome: `DuckDB copy of db.t renamed to ...`,
`... changed in place after DDL`, `... refreshed after DDL`, or the reason a
copy became stale.
