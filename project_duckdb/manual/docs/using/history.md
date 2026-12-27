# History, purge and scope

This page describes how deletes reach a DuckDB copy: a plain `DELETE` is a
real delete everywhere, while a purge, a delete in a transaction tagged
`duckdb_avoid_purge`, removes rows from InnoDB and keeps them in a history
copy as archived rows. It also describes how queries choose between the
live rows and the full history with `duckdb_history_scope`.

History copies are declared with `retain_history` (see
[History copy](tables.md#history-copy)). Archived rows can be deleted or
corrected afterwards with the functions described in
[History requests](history-requests.md).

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

!!! warning "Partitions"
    `DROP PARTITION` and `TRUNCATE PARTITION` on a history table do not
    archive: the copy is refreshed and the partition's rows are gone. Purge
    the partition first (`DELETE ... PARTITION (p)` in a tagged
    transaction), then drop it. The [Tutorial](../tutorial.md) shows the
    sequence.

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
