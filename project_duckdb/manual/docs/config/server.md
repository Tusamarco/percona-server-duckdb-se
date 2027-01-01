# Server configuration

This page describes how to configure mysqld for DUCKDB_SE: the `my.cnf`
settings that load the plugin, the server settings it requires and why,
durability, how to check that the plugin runs, and how to turn it off and
on at runtime. On a replica, read [Replicas](replicas.md) before loading
any table.

## my.cnf

A complete example. The two `duckdb_` options without a `#` are mandatory;
the commented ones show their defaults.

```ini
[mysqld]
# the plugin
plugin-load-add                 = ha_duckdb.so
loose-duckdb_memory_limit       = 1G     # mandatory, at least 256M
loose-duckdb_threads            = 2      # mandatory, 1 .. CPUs available
# optional (defaults shown)
# loose-duckdb_data_path          =        # empty: <datadir>/duckdb_data
# loose-duckdb_executor_threads   = 0      # 0: one per CPU available
# loose-duckdb_max_concurrent_queries = 0  # 0: max(2, CPUs available / 4)
# loose-duckdb_short_queries_reserved = 1  # of them kept for short queries
# loose-duckdb_short_query_time  = 500    # ms: shapes faster than this are short
# loose-duckdb_short_query_cost  = 0      # 0: InnoDB cost not used for first runs
# loose-duckdb_lane_history_size = 1M     # bytes for the shapes' times (about 8,600)
# loose-duckdb_tmp_path           =        # empty: <duckdb_data_path>/tmp
# loose-duckdb_checkpoint_threshold = 256M # WAL size that triggers a checkpoint
# loose-duckdb_apply_batch_max_bytes = 1G  # memory cap of an applier batch (0: none)
# loose-duckdb_executor_stack_size = 8M

# required by SECONDARY_LOAD (the copies are kept current from the binary log)
log_bin                   = binlog
binlog_format             = ROW
binlog_row_image          = FULL
binlog_row_metadata       = FULL
gtid_mode                 = ON
enforce_gtid_consistency  = ON
binlog_order_commits      = ON       # required (the default)
sync_binlog               = 1        # both required for tables with retain_history,
innodb_flush_log_at_trx_commit = 1   # recommended for all tables: see below
binlog_encryption         = OFF      # encrypted binary logs are not supported
# binlog_transaction_compression = ON  is supported

# recommended
binlog_expire_logs_seconds = 604800  # at least one day: the applier must be able
                                     # to read every binary log it has not applied
                                     # (while it runs the server keeps them anyway;
                                     # this covers the applier off, the server down)
log_error_verbosity        = 3       # the plugin's progress messages are notes
```

!!! warning "Use the `loose-` prefix"
    Write every `duckdb_*` option with the `loose-` prefix. Without it the
    server refuses to start when the plugin is not loaded, for example when
    `plugin-load-add` is removed or the library is missing.

`plugin-load-add = ha_duckdb.so` loads the four plugins of the library:
the engine `duckdb`, the audit plugin `duckdb_guard` and the
INFORMATION_SCHEMA tables `DUCKDB_TABLES` and `DUCKDB_HISTORY_REQUESTS`
(see [Building](../install/building.md)).

### Mandatory plugin options

[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit) and
[`duckdb_threads`](../reference/variables.md#duckdb_threads) have no
default on purpose: the right values depend on the machine and on what
else mysqld runs. If one of them is missing, the plugin logs
`... is not set ... Plugin not loaded` and the server starts without it.

- `duckdb_memory_limit` is the memory limit of DuckDB, at least 256 MiB.
  How to size it against the InnoDB buffer pool: [Resources](resources.md).
- `duckdb_threads` is the number of DuckDB worker threads, from 1 to the
  CPUs available to the server (CPU affinity and cgroup CPU quota). A
  configured value above the CPUs available is lowered at startup with
  warnings, not refused: see
  [Resources: the CPUs available](resources.md#the-cpus-available).

The other options are described in
[System variables](../reference/variables.md); the lake directories
(`duckdb_data_path`, `duckdb_tmp_path`) in
[The lake on disk](lake.md).

### Required server settings

The copies are kept current from the server's own binary log: a binlog
reader inside the plugin reads each transaction after its InnoDB commit
and applies its row changes to DuckDB (see
[Binlog applier](../architecture/applier.md)). The binary log must
therefore hold every change, in full, in commit order. `SECONDARY_LOAD`
checks the settings below and refuses to load a table when a required one
does not match (`SECONDARY_LOAD requires binlog_format=ROW`, for example).
For a classic table, `sync_binlog` other than 1 gives a warning instead;
`innodb_flush_log_at_trx_commit` is checked only for tables with
`retain_history`.
`enforce_gtid_consistency = ON` is needed by the server itself for
`gtid_mode = ON`.

| Setting | Required value | Why |
|---|---|---|
| [`log_bin`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#option_mysqld_log-bin) | on | The binary log is the only way changes reach the copies. |
| [`binlog_format`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_format) | `ROW` | The applier applies row changes, not statements. |
| [`binlog_row_image`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_row_image) | `FULL` | Every column of every changed row is needed. |
| [`binlog_row_metadata`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_row_metadata) | `FULL` | Column names and types to decode the rows. |
| [`gtid_mode`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-gtids.html#sysvar_gtid_mode), [`enforce_gtid_consistency`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-gtids.html#sysvar_enforce_gtid_consistency) | `ON` | The applied position is kept by GTID; purges are recognized by their GTID tag. |
| [`binlog_order_commits`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_order_commits) | `ON` (the default) | Transactions reach the applier in binary log order. |
| [`sync_binlog`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_sync_binlog) | `1` | Required for tables with `retain_history`, recommended for all (see [Durability](#durability)). |
| [`innodb_flush_log_at_trx_commit`](https://dev.mysql.com/doc/refman/9.7/en/innodb-parameters.html#sysvar_innodb_flush_log_at_trx_commit) | `1` | Required for tables with `retain_history`, recommended for all (see [Durability](#durability)). |
| [`binlog_encryption`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_encryption) | `OFF` | Encrypted binary logs are not supported. |

[`binlog_transaction_compression`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_transaction_compression)
= ON is supported.

Recommended settings:

| Setting | Recommended value | Why |
|---|---|---|
| [`binlog_expire_logs_seconds`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_expire_logs_seconds) | at least one day (86400); the example uses 7 days | The applier must be able to read every binary log it has not applied yet. While the applier runs the server keeps those logs anyway; the expiry period covers the applier switched off and the server down. Below one day (with automatic purge on), `SECONDARY_LOAD` and the applier give a warning. |
| [`log_error_verbosity`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_log_error_verbosity) | `3` | The plugin's progress messages are notes, visible only at level 3. |

The optimizer variables `use_secondary_engine` and
`secondary_engine_cost_threshold` decide when queries are offloaded; see
[Queries in DuckDB](../using/queries.md).

### The settings stay required after the load

The settings above stay required after `SECONDARY_LOAD`, because the
binary log is the only way changes reach the copy.

A session cannot write to a table with a copy while it has
`sql_log_bin = 0`, `binlog_format` set to `STATEMENT` or `MIXED`, or
`binlog_row_image` set to `MINIMAL` or `NOBLOB`. The statement fails:

```text
... the DuckDB copy of db.t follows the binary log and would silently differ from InnoDB
```

Tables without a copy are not affected, nor statements that only read a
table with a copy.

If such a change reaches the applier anyway (for example on a replica whose
source has other settings), the copy is marked stale: the error log says
so and `INFORMATION_SCHEMA.DUCKDB_TABLES` shows `STATE = STALE`.

Other settings changed while the server runs:

- `binlog_order_commits = OFF` stops the applier with the reason. Set it
  back to `ON`, then run `SET GLOBAL duckdb_enable = OFF` and
  `SET GLOBAL duckdb_enable = ON`: the applier resumes from its applied
  position.
- `sync_binlog` other than 1 gives a warning in the error log. While
  tables with `retain_history` have a copy, it cannot be changed: see
  [Durability](#durability).
- `binlog_row_metadata` other than `FULL` stops the applier at the first
  change it cannot decode.

## Durability

The copy follows the binary log, so after an operating system crash or a
power loss it matches InnoDB only if both are durable:

- `sync_binlog = 1`; otherwise the copy can keep transactions that InnoDB
  rolled back.
- `innodb_flush_log_at_trx_commit = 1`; otherwise InnoDB can lose
  transactions that the copy has.

A crash of mysqld alone loses nothing with any of these settings. With
other settings, after an operating system crash, reload classic tables
(`SECONDARY_UNLOAD`, then `SECONDARY_LOAD`; see
[Load, unload and drop](../using/load-unload.md)).

### History copies

A history copy holds archived rows that exist nowhere else, so it cannot be
reloaded after a crash. Tables with `retain_history` therefore require both
`sync_binlog = 1` and `innodb_flush_log_at_trx_commit = 1`, and the plugin
keeps them so while any history copy exists (stale copies included):

- `SECONDARY_LOAD` of a table with `retain_history` is refused otherwise:

  ```text
  SECONDARY_LOAD of a table with retain_history requires innodb_flush_log_at_trx_commit=1
  ```

- `SET GLOBAL`, `SET PERSIST` and `SET PERSIST_ONLY` of either variable to
  anything but the constant `1` are refused by `duckdb_guard`. Expressions
  and user variables are refused too, even when their value is 1: the
  check sees the text of the value, not its result. `SET GLOBAL sync_binlog
  = DEFAULT` is accepted (the default is 1).

  ```text
  duckdb_guard: sync_binlog must stay 1 while history copies exist (db.h is one): with another value a crash can lose history that exists only in DuckDB
  ```

- A server started with other values (configuration file, command line)
  stops writes within about five seconds, whatever
  `duckdb_binlog_disk_action` says: a source becomes `super_read_only`, a
  replica stops receiving (`STOP REPLICA IO_THREAD`; its SQL thread applies
  the relay log it already has). The error log gives the reason and the
  way out:

  ```text
  sync_binlog = 0, innodb_flush_log_at_trx_commit = 1 while history copies exist (db.h is one): a crash can lose history that exists only in DuckDB. We ran 'SET GLOBAL super_read_only = ON'. ...
  ```

  We never undo the stop: set both variables to 1 (and fix the
  configuration file), then `SET GLOBAL super_read_only = OFF` (on a
  replica, `START REPLICA IO_THREAD`). If the stop is undone without fixing
  the values, we do not stop again until both have been 1.

When the last history copy is unloaded, the variables can change again.

DuckDB never shows a transaction before InnoDB does: the applier reads a
transaction only after its InnoDB commit. With semi-synchronous
replication (`AFTER_SYNC`) that is after the replica's acknowledgement.

What happens to the copies after a crash, and how the applied position
gives exactly-once recovery, is described in
[Binlog applier](../architecture/applier.md) and
[Troubleshooting](../operations/troubleshooting.md).

## Check that it runs

```sql
SELECT PLUGIN_NAME, PLUGIN_STATUS, PLUGIN_AUTHOR
  FROM information_schema.PLUGINS WHERE PLUGIN_NAME = 'duckdb';  -- ACTIVE, Marco Tusa
SHOW ENGINES;                                       -- DUCKDB listed
SHOW GLOBAL STATUS LIKE 'duckdb_enabled';           -- ON
SHOW GLOBAL STATUS LIKE 'duckdb_lake_path';         -- the lake directory
SHOW GLOBAL STATUS LIKE 'duckdb_apply_reader_state';  -- idle
```

The status variables are described in
[Status variables](../reference/status.md):
[`duckdb_enabled`](../reference/status.md#duckdb_enabled),
[`duckdb_lake_path`](../reference/status.md#duckdb_lake_path),
[`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state).
[`duckdb_version`](../reference/status.md#duckdb_version) shows the plugin
version, the git commit it was built from and the DuckDB library version.

At startup the error log shows the repository and the binlog reader, for
example:

```text
DuckDB repository: file=.../repository.duckdb, created=yes|no, executor threads=N
binlog reader started at ...
```

It also shows the CPUs the plugin sized itself for (see
[Resources](resources.md#the-cpus-available)). What the lake directory
contains is described in [The lake on disk](lake.md).

## Turn it off and on at runtime

[`duckdb_enable`](../reference/variables.md#duckdb_enable) switches the
plugin off and on without a restart:

```sql
SET GLOBAL duckdb_enable = OFF;  -- closes the lake, stops the applier; data kept
SET GLOBAL duckdb_enable = ON;   -- reopens it; the applier resumes where it stopped
```

With `duckdb_enable = OFF` the server behaves as if the plugin were not
loaded: queries run on InnoDB, and queries in FULL history scope fail. No
lake data is ever deleted. When it is switched on again, the applier
resumes from its applied position, stored in the lake, and applies what
the binary log holds since then; this is why the binary logs must be kept
long enough (`binlog_expire_logs_seconds` above).
