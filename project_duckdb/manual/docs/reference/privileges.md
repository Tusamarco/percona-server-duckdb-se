# Privileges

This page lists the dynamic privileges the plugin registers and the server
privileges the plugin's features need. Dynamic privileges are described in
the MySQL manual under
[Privileges provided by MySQL](https://dev.mysql.com/doc/refman/9.7/en/privileges-provided.html).

## Privileges registered by the plugin

The `duckdb` plugin registers two dynamic privileges at startup. No account
has them until they are granted, `root` included. If they cannot be
registered, the plugin does not load.

| Privilege | Needed for |
|---|---|
| [`DUCKDB_HISTORY_READER`](#duckdb_history_reader) | `duckdb_history_scope = FULL`: queries that see the archived rows of history tables; the definer of a history view. |
| [`DUCKDB_HISTORY_ADMIN`](#duckdb_history_admin) | The history maintenance functions `duckdb_history_count`, `duckdb_history_delete`, `duckdb_history_update`, `duckdb_history_undo`, `duckdb_history_undo_purge`, `duckdb_history_redact`, `duckdb_history_restore`, `duckdb_history_import`. |

### DUCKDB_HISTORY_READER

Needed to set
[`duckdb_history_scope`](variables.md#duckdb_history_scope) to `FULL`, at
session or global level, or with a `SET_VAR` hint (Percona Server; MySQL
does not let `SET_VAR` set plugin variables, see [SET_VAR on Percona Server
and MySQL](../using/queries.md#set_var-on-percona-server-and-mysql)).

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
SET SESSION duckdb_history_scope = FULL;
SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ ...;   -- per query
```

- Without the privilege `SET` fails with error 1227
  (`ER_SPECIFIC_ACCESS_DENIED_ERROR`). The server would ignore the hint
  with a warning and run the query on live rows; the guard refuses the
  query instead (error 3877, "needs the DUCKDB_HISTORY_READER privilege").
- A query that runs under FULL scope without the privilege (for example
  when the global value is FULL) is refused with
  `history_scope_full_without_privilege`.
- `FULL` also requires the `duckdb_guard` plugin active: otherwise `SET`
  fails with "duckdb_history_scope=FULL requires the duckdb_guard plugin,
  which is not active".

- A [history view](../using/history.md#history-views) needs it for its
  definer (`SQL SECURITY DEFINER`, what `duckdb_history_view` creates):
  its readers need only `SELECT` on the view. For `SQL SECURITY INVOKER`,
  and for `duckdb_history()` written in a query, the reader needs it.
  Otherwise the query is refused with `history_view_without_privilege`.
  `duckdb_history_view` requires it of its caller.

See [History, purge and scope](../using/history.md).

### DUCKDB_HISTORY_ADMIN

Needed by the [history maintenance functions](functions.md#history-maintenance-functions),
together with a table privilege:

| Function | Also needs, on the table |
|---|---|
| `duckdb_history_count` | `SELECT` |
| `duckdb_history_delete` | `DELETE` |
| `duckdb_history_update` | `UPDATE` |
| `duckdb_history_undo`, `duckdb_history_undo_purge`, `duckdb_history_redact` | nothing more |
| `duckdb_history_restore` | `INSERT` (and `UPDATE` with mode `replace`; `SELECT` only, with `duckdb_history_check_only`) |
| `duckdb_history_import` | `FILE`, and on every table of the batch `INSERT` (and `UPDATE` with mode `replace`; `SELECT` only, with `duckdb_history_check_only`) |

The WHERE condition and the values of the request also need what the same
SELECT would need. Without the privilege the function fails with "the
DUCKDB_HISTORY_ADMIN privilege is required".

```sql
GRANT DUCKDB_HISTORY_ADMIN ON *.* TO 'dba'@'localhost';
GRANT SELECT, DELETE, UPDATE ON shop.orders_h TO 'dba'@'localhost';
```

!!! warning "Replicas: grant on the replica itself, with sql_log_bin = 0"
    A source without the plugin does not know these privileges and refuses
    the GRANT, so they cannot arrive through replication. Grant them on each
    replica that needs them, with `SET sql_log_bin = 0`: a GRANT written to
    the replica's binary log is an errant GTID. With `super_read_only = ON`
    the GRANT is refused (error 1290) even with `sql_log_bin = 0`; switch it
    off only for the operation. See [Replicas](../config/replicas.md).

    ```sql
    -- on the replica
    SET sql_log_bin = 0;
    GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
    SET sql_log_bin = 1;
    ```

## Server privileges the plugin's features need

| Operation | Privileges |
|---|---|
| Create a table with `SECONDARY_ENGINE = duckdb`, `ALTER TABLE ... SECONDARY_LOAD` / `SECONDARY_UNLOAD` / `SECONDARY_ENGINE = ...` | The server's privileges for `CREATE TABLE` / `ALTER TABLE` on the table. |
| A purge (`SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge'`) | `TRANSACTION_GTID_TAG` plus one of `SYSTEM_VARIABLES_ADMIN`, `SESSION_VARIABLES_ADMIN` or `REPLICATION_APPLIER`; requires `gtid_mode = ON`. See [History, purge and scope](../using/history.md). |
| Read [`INFORMATION_SCHEMA.DUCKDB_TABLES`](information-schema.md#duckdb_tables) and [`DUCKDB_HISTORY_REQUESTS`](information-schema.md#duckdb_history_requests) | `PROCESS`. Without it the tables are empty, as InnoDB's INFORMATION_SCHEMA tables. |
| [`duckdb_check_copy`](functions.md#duckdb_check_copy) | `SELECT` on the table. |
| [`duckdb_rewrite_copy`](functions.md#duckdb_rewrite_copy), [`duckdb_compact_lake`](functions.md#duckdb_compact_lake) | `BACKUP_ADMIN`. |
| [`duckdb_backup_begin`](functions.md#duckdb_backup_begin), [`duckdb_backup_end`](functions.md#duckdb_backup_end) | `BACKUP_ADMIN` and `FILE`; the target directory inside `secure_file_priv`. |
| [`duckdb_export`](functions.md#duckdb_export) | `FILE` and `SELECT` on every table; `DUCKDB_HISTORY_READER` for scope `FULL` on history tables. Files only under [`duckdb_files_path`](variables.md#duckdb_files_path). |
| [`duckdb_import`](functions.md#duckdb_import) | `FILE`, and `INSERT` on every table (and `UPDATE` with modes `missing` and `replace`); the rows are written with the caller's account, so `read_only` and `super_read_only` apply. Files only under [`duckdb_files_path`](variables.md#duckdb_files_path). |
| [`duckdb_history_import`](functions.md#duckdb_history_import) | `FILE`, `DUCKDB_HISTORY_ADMIN`, and `INSERT` on every table (see above). Files only under [`duckdb_files_path`](variables.md#duckdb_files_path). |
| Global plugin variables (`SET GLOBAL duckdb_...`, including the command variables `duckdb_apply_start_position` and `duckdb_discard_stale_copy`) | `SYSTEM_VARIABLES_ADMIN` (or `SUPER`), as for any global variable. |
| Session plugin variables and `SET_VAR` hints | None, except `duckdb_history_scope = FULL` (above). [`duckdb_query_lane`](variables.md#duckdb_query_lane) needs no privilege. |
| `SET sql_log_bin = 0` (loads and GRANTs on replicas) | `SYSTEM_VARIABLES_ADMIN` or `SESSION_VARIABLES_ADMIN`, as in the server. |
