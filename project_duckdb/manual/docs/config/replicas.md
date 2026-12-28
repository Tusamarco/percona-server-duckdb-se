# Replicas

This page describes how DUCKDB_SE works on a replica, which statements must
run with `sql_log_bin = 0` there and why, what an errant GTID breaks and how
to repair it, and how to work with `super_read_only`. Read it before loading
anything on a replica.

!!! warning "On a replica, run these statements with `sql_log_bin = 0`"
    Run `ALTER TABLE ... SECONDARY_LOAD`, `ALTER TABLE ... SECONDARY_UNLOAD`,
    `ALTER TABLE ... SECONDARY_ENGINE = ...` and
    `GRANT DUCKDB_HISTORY_READER` with `SET sql_log_bin = 0`. Otherwise each
    of them creates an **errant GTID** on the replica, which can break a
    later failover.

    ```sql
    -- on the replica
    SET sql_log_bin = 0;
    ALTER TABLE orders SECONDARY_LOAD;
    GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
    SET sql_log_bin = 1;
    ```

## How a replica works with the plugin

The plugin reads the replica's own binary log. Set the same options on the
replica as on a source (see [Server configuration](server.md)), plus
[`log_replica_updates = ON`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_log_replica_updates)
(the default), so that replicated transactions are written to the
replica's binary log.

The source does not need the plugin. Create the tables on the source with
`SECONDARY_ENGINE = duckdb` (and the `retain_history` attribute if needed;
see [Tables with a DuckDB copy](../using/tables.md)): the server accepts
the clause without the plugin, and the table definition reaches the replica
through replication. Then load the copy on the replica.

Replicated DML, replicated DDL, large transactions, the multi-threaded
replication applier, restarts and tagged purges all work on a replica.

A source that also runs the plugin, with copies on both servers, is
covered by the MTR tests of replicated history requests, restores and
imports (the `*_rpl` tests). A load on the source is then replicated and
loads the copy on the replica too.

### A managed source (Amazon RDS, Aurora)

The plugin cannot be loaded into a managed service, but a self-managed
server with the plugin can be a replica of one. This setup is **not tested
yet**. From the services' documentation:

- The source must be a version that MySQL supports replicating to 9.7:
  RDS for MySQL 8.4 or 9.7, or Aurora MySQL 8.4. A source based on 8.0
  (RDS for MySQL 8.0, Aurora MySQL 3) is not supported, because 8.0 to
  9.7 skips 8.4 LTS.
- On the source, set `binlog_format = ROW`, `gtid_mode = ON` and
  `enforce_gtid_consistency = ON` in its parameter group (RDS 8.4 defaults
  to `gtid_mode = OFF_PERMISSIVE`), and keep the binary logs long enough
  for the replica to catch up (RDS keeps none by default and at most
  7 days).
- History tables need tagged purges on the source. Aurora MySQL documents
  tagged GTIDs from 8.4.10; RDS for MySQL does not document them.

## Why loads need `sql_log_bin = 0`

This is server behavior, not a choice of the plugin. MySQL writes
`ALTER TABLE ... SECONDARY_LOAD`, `SECONDARY_UNLOAD` and
`SECONDARY_ENGINE = ...` to the binary log, so that its replicas stay
consistent with it (`sql/sql_table.cc` in the server source). On a replica
the statement is written to the replica's binary log with a GTID that
carries the replica's own `server_uuid`: a transaction the source never
had, an *errant GTID*. The plugin cannot suppress it without a change to
the server.

The plugin's own internal statements (the refresh of a copy after DDL)
already run with `sql_log_bin = 0`.

## Why the GRANT is needed on every replica

`DUCKDB_HISTORY_READER` is a dynamic privilege registered by the plugin
(see [Privileges](../reference/privileges.md)). A source without the plugin
does not know it and refuses the GRANT, so the GRANT cannot arrive through
replication. Grant it on each replica that serves queries with
`duckdb_history_scope = FULL`, with `sql_log_bin = 0` for the reason above.
The accounts themselves can still be created on the source.

## What an errant GTID breaks

Nothing at first: replication continues. The problem comes when the
topology changes. If this replica is promoted, or another replica is
pointed to it, the other servers ask for the errant transaction:

- If it is still in the binary log, it is replayed there. A
  `SECONDARY_LOAD`, or a GRANT of a privilege the server does not know,
  fails on a server without the plugin and stops replication.
- If its binary log has been purged, replication fails with error 1236
  (the source has purged binary logs containing GTIDs that the replica
  requires).

Failover tools (Orchestrator and others) report errant GTIDs and may refuse
to promote the replica.

## Check and repair

Compare the replica with the source:

```sql
-- on the replica: should be empty
SELECT GTID_SUBTRACT(@@gtid_executed, '<gtid_executed of the source>');
```

If the result is not empty, commit an empty transaction with each errant
GTID on the source. It then replicates to all servers:

```sql
-- on the source, for each errant GTID
SET gtid_next = '<replica server_uuid>:<n>';
BEGIN; COMMIT;
SET gtid_next = 'AUTOMATIC';
```

## Replicas with `super_read_only = ON`

[`super_read_only = ON`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_super_read_only)
is recommended on replicas: it prevents local writes, and so errant GTIDs.
With it, `SECONDARY_LOAD`, `SECONDARY_UNLOAD` and the GRANT are refused with
error 1290, even with `sql_log_bin = 0`. Switch it off only for the
operation:

```sql
SET GLOBAL super_read_only = OFF;
SET sql_log_bin = 0;
ALTER TABLE orders SECONDARY_LOAD;
SET sql_log_bin = 1;
SET GLOBAL super_read_only = ON;
```

The plugin itself is not blocked by `super_read_only`. The applier writes
only to DuckDB, and its refresh after a replicated DDL (an internal
`ALTER TABLE ... SECONDARY_LOAD`, run with `sql_log_bin = 0`) passes the
read-only check as the replication applier does. Only statements issued by
users need the sequence above.

!!! warning "The refresh after DDL under `super_read_only` needs `duckdb_guard`"
    The `duckdb_guard` plugin is loaded with the engine and is on by
    default. The server clears the read-only exemption at the start of
    every statement; the guard sets it again, for the plugin's internal
    session only, at the pre-parse event.

    With `--duckdb-guard=OFF` on a replica with `super_read_only = ON`,
    every replicated DDL on a loaded table fails to refresh its copy, and
    the copy becomes **stale** (error log:
    `refresh after DDL failed ... super-read-only`). A stale classic copy
    is recovered with `SECONDARY_UNLOAD` followed by `SECONDARY_LOAD`. A
    stale **history** copy can be reattached only while the table still has
    the copy's structure, which a DDL usually changed: its archived rows are
    then lost. Keep the guard on.

    Side effect: the internal session is audited like any connection, so an
    audit plugin (for example `audit_log`) records the plugin's internal
    `ALTER TABLE ... SECONDARY_LOAD` statements.

See also [DDL refresh](../architecture/ddl-refresh.md) and
[FULL scope guard](../architecture/guard.md).
