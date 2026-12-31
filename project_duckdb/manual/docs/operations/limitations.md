# Limitations

This page lists the limitations of the current version of DUCKDB_SE: what
is not offloaded, what is not supported, and behaviors that need care in
operation.

## Query offload

- Offload covers the queries and constructs described in
  [Queries in DuckDB](../using/queries.md) and
  [SQL support](../using/sql-support.md); everything else runs on InnoDB.
  Still refused, for example: `UPPER` / `LOWER`, `CAST` of strings,
  `REGEXP` / `RLIKE`, `<=>`, bit operators, JSON functions and
  `JSON_TABLE`, `CONVERT ... USING`, recursive CTEs, `LATERAL`, row
  constructors (`(a, b) IN (...)`), `TABLESAMPLE`, `VALUES` and `TABLE`
  statements, an `IN` subquery whose sides have different collations. The
  reasons are listed in [Refusal reasons](../reference/refusals.md).
- A grouped string in a join whose groups mix values that are equal under
  the collation (`'a'` / `'a '` / `'A'`) runs in DuckDB with the default
  `duckdb_grouped_spelling = ANY` (any spelling of the group), and on
  InnoDB with `STRICT` (see
  [The spelling shown for a group](../using/tables.md#collations)).
- MySQL never offloads a query inside a multi-statement transaction
  (`autocommit = 0`, or after `BEGIN` / `START TRANSACTION`): such queries
  run on InnoDB. For example, HammerDB's TPROC-H driver must run with
  autocommit on; a patched driver is in the source tree,
  `project_duckdb/tpch/mysql_tproch_run.tcl`.

## Not supported

- `binlog_encryption = ON`.
- [`duckdb_encryption`](../reference/variables.md#duckdb_encryption)
  (encryption of the lake).
- XA transactions on loaded tables: the applier stops.
- Partial JSON updates (`binlog_row_value_options = PARTIAL_JSON`): the copy
  becomes stale.
- The column types listed as not supported in
  [Data types](../using/tables.md#data-types): `VECTOR` and `DECIMAL` above
  38 digits. Zero dates and zero timestamps cannot be loaded.
- Tables without a primary key.

## History tables

- `TRUNCATE`, `DROP PARTITION` and `TRUNCATE PARTITION` archive the
  rows they remove only in a transaction tagged `duckdb_avoid_purge`
  ([Archiving partitions](../using/history.md#archiving-partitions));
  untagged, the rows are gone from the copy too. `EXCHANGE PARTITION` is
  refused by the server for tables with a secondary engine.
- Archived rows can be deleted and updated (`duckdb_history_delete`,
  `duckdb_history_update`) with constant values only, locally or on every
  server; undo is per server (see
  [History requests](../using/history-requests.md)).
- `SECONDARY_UNLOAD` of a history table replicates, and it stops the
  replica's SQL thread there: `duckdb_unload_history_confirm` is a session
  variable and is not sent with the statement. Unload on the source with
  `sql_log_bin = 0` and on each replica separately, or drop the table.

## Storage and DDL

- The lake file does not shrink by itself: DuckDB reuses the space of
  deleted rows at checkpoints (see [The lake on disk](../config/lake.md)).
- A refresh after DDL reloads the whole table. It runs beside the applier,
  one refresh at a time, and the table is answered by InnoDB until it is
  done. Column changes that keep the other columns as they are change the
  copy in place instead (see [DDL](../using/ddl.md)).
- XtraBackup does not back up the copy by itself: an online backup runs
  `duckdb_backup_begin` before XtraBackup and `duckdb_backup_end` after it,
  with no DDL on tables with a copy meanwhile (XtraBackup's default
  `--lock-ddl=ON`). `CLONE INSTANCE` does not copy it either: the same
  functions go around the CLONE and the copy is moved to the recipient by
  hand. XtraBackup or CLONE handling the copy by themselves and a logical
  backup of history tables are not available yet (see
  [Backup and restore](backup.md)).

## Replicas

- Replicas are tested with a source without the plugin, and with the
  plugin on both servers (see [Replicas](../config/replicas.md)).
- Loads, unloads and the grant of the history privilege need
  `sql_log_bin = 0` on the replica (server behavior).
- With `super_read_only = ON`, the refresh after a replicated DDL works only
  while `duckdb_guard` is active.

## Testing

The MTR suite (`storage/duckdb/mysql-test/duckdb`, 114 tests) covers the
features, replication from a source to a replica included (the `*_rpl`
tests). Restarts with special options, semi-synchronous replication and
performance are tested by hand.

## Upgrade note: CHAR values loaded with PAD_CHAR_TO_FULL_LENGTH

Since 2026-11-26, CHAR columns are compared without `rtrim()`, which needs
CHAR values stored without trailing spaces. A table loaded by an earlier
version from a session whose `sql_mode` contained `PAD_CHAR_TO_FULL_LENGTH`
may hold padded CHAR values. Reload it (`ALTER TABLE ... SECONDARY_UNLOAD`,
then `SECONDARY_LOAD`). For a history table, `SECONDARY_LOAD` again resyncs
the live rows; archived rows loaded that way keep their padding, and
equality on such a CHAR value then misses them.
