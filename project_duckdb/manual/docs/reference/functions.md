# Functions

The plugin registers seventeen loadable functions when it is loaded, and removes
them when it is unloaded. There is no `CREATE FUNCTION` to run. This page
gives the syntax, arguments, result, privileges and errors of each.

| Function | Result | Purpose |
|---|---|---|
| [`duckdb_check_copy`](#duckdb_check_copy) | string | Compare a copy with InnoDB, row by row. |
| [`duckdb_rewrite_copy`](#duckdb_rewrite_copy) | string | Rebuild one copy in load order: archived rows after the live ones, `cluster_by` order restored. |
| [`duckdb_compact_lake`](#duckdb_compact_lake) | string | Copy the DuckDB repository into a new file without free space. |
| [`duckdb_backup_begin`](#duckdb_backup_begin) | string | Start an online backup: copy the DuckDB repository and hold the binary logs. |
| [`duckdb_backup_end`](#duckdb_backup_end) | string | End it after XtraBackup or CLONE: copy the binary log segment for the restore. |
| [`duckdb_export`](#duckdb_export) | string | Write tables from their copies to Parquet, CSV or JSON files, at one point. |
| [`duckdb_import`](#duckdb_import) | string | Insert the live rows of Parquet, CSV or JSON files into InnoDB tables. |
| [`duckdb_history_view`](#duckdb_history_view) | string | Create a history view: a second name for the full history of a table. |
| [`duckdb_history`](#duckdb_history) | integer | The marker of a history view; never evaluated by MySQL. |
| [`duckdb_archived_at`](#duckdb_archived_at) | string | The `archived_at` column of a history view; never evaluated by MySQL. |
| [`duckdb_history_count`](#duckdb_history_count) | integer | Count the rows a history DELETE or UPDATE would change. |
| [`duckdb_history_delete`](#duckdb_history_delete) | string | Delete archived rows of a history table. |
| [`duckdb_history_update`](#duckdb_history_update) | string | Update archived rows of a history table. |
| [`duckdb_history_undo`](#duckdb_history_undo) | string | Undo a history request within its undo window. |
| [`duckdb_history_undo_purge`](#duckdb_history_undo_purge) | string | Make a history request final now. |
| [`duckdb_history_redact`](#duckdb_history_redact) | string | Remove a finished request's statement from the request log (erasure). |
| [`duckdb_history_restore`](#duckdb_history_restore) | string | Bring back archived rows of one table from a backup copy of the repository. |
| [`duckdb_history_import`](#duckdb_history_import) | string | Put archived rows from Parquet, CSV or JSON files into history copies. |

Common rules:

- The arguments must be constants. In `SELECT f(...) FROM t` the function
  runs once per statement, and every row gets the same result.
- The functions are refused inside a transaction (`BEGIN`, or `autocommit =
  0` with an open transaction): their changes are not part of it and could
  not roll back with it.
- They need the DuckDB repository open (`duckdb_enable = ON`); otherwise they
  fail with "the DuckDB repository is not open (duckdb_enable)".
- Errors are returned as MySQL's loadable function error (`ER_UDF_ERROR`,
  "<function> UDF failed; <reason>"), unless the server already reported a
  more precise error.
- Text results are `utf8mb4` strings (collation `utf8mb4_0900_ai_ci`), so
  the client prints them as text and they compare like any other string.
- `KILL QUERY` stops them with the reason `interrupted`; `duckdb_import`
  also says how many rows it committed and gives the call that resumes.

## duckdb_check_copy

```sql
duckdb_check_copy('db.table')
duckdb_check_copy('table')        -- in the current database
```

Compares the DuckDB copy of a table with InnoDB, row by row, and answers in
one line.

```sql
SELECT duckdb_check_copy('sales.orders');
-- sales.orders: identical, 4 rows in InnoDB and in the copy at binlog.000012:4711
```

How it works: the function waits for the applier to reach the end of the
binary log, blocks writes on the table while it reads it (as
`SECONDARY_LOAD` does: a large table blocks its writers for the whole scan),
copies InnoDB's rows into a DuckDB temporary table with the conversion the
load uses, and compares both ways (`EXCEPT ALL`): every column, NULLs,
DECIMAL digits, the weights of non-binary collations, ENUM and SET values.
Other tables and the applier are not stopped. The check runs in an internal
session as an `ALTER TABLE ... SECONDARY_LOAD` of the table, so an audit
plugin records that statement.

| Answer | Meaning |
|---|---|
| `identical, N rows in InnoDB and in the copy at <file>:<pos>` | Nothing to do. |
| `... (M archived rows not compared)` | A history copy: only live rows have an InnoDB counterpart. |
| `DIFFERENT, ...; X InnoDB rows missing or different in the copy (first key K), Y copy rows not in InnoDB (first key K)` | The copy is wrong; the error log has the same line. |
| `the binlog applier is refreshing the copy after a DDL: nothing compared ...` | The applier reached a DDL on the table while the check waited; its refresh needs the table, so the check stops. Run it again when the refresh is done. |
| `the copy is not in use (being refreshed after a DDL): nothing to compare` | The copy's refresh after a DDL is queued or running. Run the check again when the table is `LOADED`. |

- **Argument**: one constant string, `'db.table'` or `'table'` (then a
  current database is needed).
- **Result**: a string, the line above; also written to the error log.
- **Privileges**: `SELECT` on the table.
- **Errors**: inside a transaction; without the `SELECT` privilege ("the
  SELECT privilege on db.table is required"); a table without a copy
  ("db.table has no DuckDB copy"); the repository closed; no database
  selected for a bare table name.

Repair a `DIFFERENT` copy: a classic copy with `SECONDARY_UNLOAD` and
`SECONDARY_LOAD`; a history copy with `SECONDARY_LOAD` (the resync keeps the
archived rows). Then run the check again, and report the case: a difference
is a bug. After a crash, run it for the tables that matter once
[`DUCKDB_TABLES`](information-schema.md#duckdb_tables) shows them `LOADED`.

## duckdb_rewrite_copy

```sql
duckdb_rewrite_copy('db.table')
duckdb_rewrite_copy('table')      -- in the current database
```

Rebuilds the DuckDB copy of a table from itself, in the order a load gives
it: the live rows first, sorted by
[`cluster_by`](../using/tables.md) when the table has one, otherwise by
the primary key; then, for a history copy, the archived rows, sorted by
`cluster_by` or else by `__archived_at`. Over time the applier appends new
rows in commit order and leaves archived rows among the live ones, so a
clustered copy loses its order and LIVE queries read row groups full of
archived rows; the rewrite gives both back.

```sql
SELECT duckdb_rewrite_copy('sales.orders');
-- rewrote sales.orders: 1000000 rows in 2.1 s, live rows in 1 run(s) by
-- primary key, archived rows in 1 run(s) by __archived_at
```

How it works: the copy is read and written inside DuckDB; InnoDB is not
read, so writes on the table never wait. The binlog applier waits for the
rewrite (its lag grows meanwhile) and catches up after it; queries read the
old copy until the new one takes its place in one transaction. Rows are
sorted in runs of about a quarter of
[`duckdb_memory_limit`](variables.md#duckdb_memory_limit), as in a load
(`CLUSTER_RUNS` in [`DUCKDB_TABLES`](information-schema.md#duckdb_tables)).
Pending [history requests](#undo) on the table become final first (their
undo is not carried through a rebuild, as for a load). The old blocks
become free space inside the lake file, reused by later writes; to give
the space back to the file system, run `duckdb_compact_lake` afterwards.
The lake file needs room for a second copy of the table while it runs.
The order key is the one the copy was built with
([`DUCKDB_TABLES.CLUSTER_BY`](information-schema.md#duckdb_tables)): a
`cluster_by` attribute changed since the last load applies at the next
load, not at a rewrite.

- **Argument**: one constant string, `'db.table'` or `'table'`.
- **Result**: a string, the line above; also written to the error log.
- **Privileges**: `BACKUP_ADMIN`.
- **Errors**: inside a transaction; without `BACKUP_ADMIN`; a table
  without a copy; a copy that is stale or waiting for its refresh after a
  DDL; the repository closed. On an error the copy is unchanged.

## duckdb_compact_lake

```sql
duckdb_compact_lake()
```

Copies the DuckDB repository (`repository.duckdb`) into a new file, checks
the new file and puts it in place. The new file has no free space: the file
shrinks to about
[`duckdb_lake_used_bytes`](status.md#duckdb_lake_used_bytes). DuckDB reuses
free space inside the file but never gives it back to the file system; run
the compaction when
[`duckdb_lake_free_bytes`](status.md#duckdb_lake_free_bytes) is a large
part of the file, typically after unloading or rewriting large copies.

```sql
SELECT duckdb_compact_lake();
-- compacted the DuckDB repository: 3202887680 bytes before, 1902116864
-- after, 31 tables checked, in 41.3 s
```

How it works, and what the server does meanwhile:

1. The repository closes, as with `duckdb_enable = OFF`: the applier stops
   (the binary logs it has not read are kept), queries run on InnoDB in
   LIVE scope and fail in FULL scope, `SECONDARY_LOAD` and the other
   functions are refused. Writes on InnoDB go on.
2. The repository is copied with DuckDB's `COPY FROM DATABASE` into
   `repository.duckdb.compact`, next to it, with
   [`duckdb_memory_limit`](variables.md#duckdb_memory_limit) and
   [`duckdb_threads`](variables.md#duckdb_threads); spills go to the
   [`duckdb_tmp_path`](variables.md#duckdb_tmp_path) directory. Every
   table's row count is compared, and the plugin's own tables (registry,
   applied position, history requests) row by row.
3. The old file becomes `repository.duckdb.old`, the new one takes its
   name, and the repository opens again; the applier applies what was
   written meanwhile. The old file is removed once the new one opened. If
   the new file does not open, the old one goes back (the new one is kept
   as `repository.duckdb.failed`).

The time is about the time to read and write the used part of the file
(51.7 s for 0.9 GB of data on a probe with 4 threads). A crash during the
compaction loses nothing: at the next start a leftover
`repository.duckdb.compact` is removed, and when the crash came between
the two renames `repository.duckdb.old` is renamed back, with a warning in
the error log each time.

- **Arguments**: none.
- **Result**: a string, the line above; also written to the error log.
- **Privileges**: `BACKUP_ADMIN`.
- **Errors**: inside a transaction; without `BACKUP_ADMIN`; the repository
  closed; a backup in progress (between `duckdb_backup_begin` and
  `duckdb_backup_end`); less free space on the repository's file system
  than the file and its WAL ("not enough free space next to the
  repository"); a failed copy or check (the repository is unchanged and
  opens again). `KILL QUERY` does not stop it.

## duckdb_backup_begin

```sql
duckdb_backup_begin('/absolute/backup/directory')
```

Starts an online backup: copies the DuckDB repository into the directory, at
the applier's position, and holds the binary logs from there against purge.
Percona XtraBackup (or a `CLONE INSTANCE` from a recipient) runs next,
then [`duckdb_backup_end`](#duckdb_backup_end) with the same directory.
The procedures and the restore are in
[Backup and restore](../operations/backup.md#xtrabackup) and
[New replica with CLONE](../operations/backup.md#clone).

```sql
SELECT duckdb_backup_begin('/backups/2026-12-22/duckdb');
-- backup begun at binlog.000042:1537: /backups/2026-12-22/duckdb/repository.duckdb
-- (1323008 bytes). Run the InnoDB backup now (XtraBackup), then
-- SELECT duckdb_backup_end('/backups/2026-12-22/duckdb')
```

How it works: with the applier held, the function reads the applied
position P, records a cut marker (P and `gtid_executed`) in
`lake.__mysql.backup_cut`, checkpoints the repository, copies
`repository.duckdb` to the directory (as `repository.duckdb.tmp`, synced to
disk, then renamed) and removes the marker again: only the copy keeps it.
It then registers a hold on P's binary log file, so that no binary log from
P on is purged until `duckdb_backup_end`. Writes and offloaded queries go
on; the applier waits for the copy and catches up after. The backup stays
pending in memory
([`duckdb_backup_state`](status.md#duckdb_backup_state)); a new
`duckdb_backup_begin` replaces a pending one (with a warning in the error
log). The line is also written to the error log.

- **Argument**: one constant string, an existing directory given as an
  absolute path, inside `secure_file_priv`. It must not hold a
  `repository.duckdb` or a `binlog_segment` already.
- **Result**: a string, the line above.
- **Privileges**: `BACKUP_ADMIN` and `FILE`.
- **Errors**: inside a transaction; without the privileges ("the
  BACKUP_ADMIN and FILE privileges are required"); the binary log disabled;
  the repository closed; a relative or missing directory ("'<dir>' is not
  an existing directory (absolute path)"); outside `secure_file_priv`, or
  `secure_file_priv` NULL; a backup already in the directory ("... holds a
  backup already"); another `duckdb_backup_begin` or `duckdb_backup_end`
  running; no applied position yet; a copy being refreshed after a DDL
  ("try again when INFORMATION_SCHEMA.DUCKDB_TABLES shows it LOADED"); a
  checkpoint that left the WAL not empty ("try again").

## duckdb_backup_end

```sql
duckdb_backup_end('/absolute/backup/directory')
```

Ends the online backup begun with
[`duckdb_backup_begin`](#duckdb_backup_begin) into the same directory, after
the InnoDB backup or the clone: copies the binary log from the copy's position to the
current end into `<directory>/binlog_segment`, and releases the hold. At
restore, the applier replays this segment up to InnoDB's point
([Backup and restore](../operations/backup.md#restore-rule)).

```sql
SELECT duckdb_backup_end('/backups/2026-12-22/duckdb');
-- binary log segment binlog.000042:1537 to binlog.000043:52310 (2 files,
-- 1210442 bytes): /backups/2026-12-22/duckdb/binlog_segment. Restore it
-- with the InnoDB backup: repository.duckdb and binlog_segment into the
-- lake directory
```

How it works: the function waits (up to 60 seconds) until the applier has
applied everything committed up to the current end E, and checks that no
table with a copy was changed by DDL, loaded, unloaded or dropped since
`duckdb_backup_begin`. It copies each binary log file from P's file to E's
(the last one up to E) into `binlog_segment.tmp`, checks that no event in
the range is DDL on a table with a copy, writes a `manifest` (start, end,
the server's `gtid_purged`, each file and its size), syncs and renames the
directory to `binlog_segment`, and releases the hold. The line is also
written to the error log.

- **Argument**: the directory given to `duckdb_backup_begin`.
- **Result**: a string, the line above.
- **Privileges**: `BACKUP_ADMIN` and `FILE`.
- **Errors**: as for `duckdb_backup_begin` (transaction, privileges,
  directory); no backup pending ("no backup begun: run duckdb_backup_begin
  first (a backup begun before a restart of mysqld cannot be ended)");
  another directory than the begin's ("the backup was begun into ..., not
  ..."); `binlog_segment` already in the directory; the applier not
  running, or behind for more than 60 seconds ("... try again", the backup
  stays pending); a table with a copy changed meanwhile, or DDL on one in
  the range ("take the backup again (XtraBackup with --lock-ddl=ON)": the
  backup is ended, its hold released); P's binary log file no longer in
  the index.

## duckdb_export

```sql
duckdb_export('{"dir": "<directory>", "tables": ["db.table", ...]
                [, "format": "parquet" | "csv" | "json"] [, "scope": "LIVE" | "FULL"]}')
```

Writes a batch of tables, read from their DuckDB copies, into a new
directory under [`duckdb_files_path`](variables.md#duckdb_files_path): one
file per table and a `manifest.json`. Guide:
[Import and export](../operations/import-export.md).

- `dir`: the new directory, relative to `duckdb_files_path` (subdirectories
  are created); without `..`, not absolute; it must not exist.
- `tables`: the tables (`db.table`, or `table` in the current database);
  each must have a usable copy.
- `format`: `parquet` (default), `csv` (with a header) or `json` (one object
  per line).
- `scope`: `LIVE` (default) writes the live rows; `FULL` also writes the
  archived rows of history tables, with their `__archived_at` as the last
  column (other tables: live rows).

All tables are read at one point: the function waits for the binlog applier
to reach the binary log end (at most
[`duckdb_offload_wait_timeout_ms`](variables.md#duckdb_offload_wait_timeout_ms)),
then reads every table in one DuckDB transaction begun while no batch
commits. The manifest records that applied position (binary log file,
position, and `gtid_set`, the GTIDs of every transaction before it), and per
table the
file, scope, rows, SHA-256 and columns with their MySQL types. Rows pending
an undoable history delete are not written. Each file is read back after
writing: the rows it holds must be the rows written. On an error the
directory is removed.

```sql
SELECT duckdb_export('{"dir": "2026-12-24", "tables": ["shop.orders", "shop.customers"]}');
-- exported 2 table(s), 1520433 rows (parquet, scope LIVE) to 2026-12-24: manifest.json
```

Values are written as MySQL returns them, except:

- `TIMESTAMP` and `__archived_at`: in UTC. Parquet: a timestamp marked as
  UTC (`isAdjustedToUTC`); CSV and JSON: text ending in `+00:00`.
- `TIME`: MySQL's text (`-838:59:59.000000`), since DuckDB's TIME holds
  only one day.
- `BINARY`, `VARBINARY`, `BLOB`, `GEOMETRY`: bytes in Parquet; in CSV and
  JSON, DuckDB's text for bytes (`\x00\xFF`, printable ASCII as is).
- JSON columns: JSON in JSON files, text elsewhere.
- CSV: NULL is an unquoted empty field, an empty string is `""`. Readers
  must keep them apart (DuckDB: `read_csv(..., allow_quoted_nulls = false)`).

- **Result**: `exported <n> table(s), <n> rows (<format>, scope <scope>) to
  <dir>: manifest.json`.
- **Privileges**: `FILE`; `SELECT` on every table; `DUCKDB_HISTORY_READER`
  when `scope` is `FULL` and a table keeps history.
- **Errors**: `duckdb_files_path is not set ...`; `... exists: an export
  writes a new directory`; `"dir" must be a path relative to
  duckdb_files_path ...`; options (`unknown key`, `format is ...`, `scope is
  ...`, `"tables" is required ...`, `... listed twice`); `db.t has no DuckDB
  copy: an export reads the copies ...`; `the DuckDB copy of db.t is not
  usable now ...`; `the structure of db.t is not recorded ...: reload it to
  export it`; `the binlog applier did not reach the binary log end ...`;
  `another export is running`.

## duckdb_import

```sql
duckdb_import('{"dir": "<directory>"[, "tables": ["db.table", ...]]
                [, "mode": "insert" | "missing" | "replace"]
                [, "chunk_rows": <n>] [, "skip": {"db.table": <n>, ...}]}')
```

Inserts the live rows of a batch directory under
[`duckdb_files_path`](variables.md#duckdb_files_path) (an export, or a
[batch written by hand](../operations/import-export.md#import-manifest))
into the InnoDB tables, as ordinary transactions: the binlog applier brings
them to the copies, replication to the replicas. Guide:
[Import live rows into InnoDB](../operations/import-export.md#live-import).

- `dir`: the batch directory, relative to `duckdb_files_path`, with its
  `manifest.json`.
- `tables`: import only these tables of the batch, in this order (default:
  every table, in manifest order). A table does not need a copy.
- `mode`: `insert` (default) stops at a key that exists; `missing` leaves
  the rows whose key exists alone (`INSERT ... ON DUPLICATE KEY UPDATE` that
  changes nothing); `replace` gives them the file's values.
- `chunk_rows`: rows per transaction, 1 to 1000000 (default 10000).
- `skip`: per table, the number of live rows of its file not imported (the
  first ones, in file order): to resume after a stop.

Every file is checked before the first row is written, as in
[`duckdb_history_import`](#duckdb_history_import): every value against its
MySQL column, keys twice in a file, `sha256` and `rows` of the manifest,
the file's columns against the table's (missing or extra columns are
refused). The rows are then inserted table by table, in file order, in
multi-row `INSERT` statements, one transaction per chunk, with the
caller's account and roles, `sql_mode`
`STRICT_ALL_TABLES,NO_AUTO_VALUE_ON_ZERO`, `time_zone = '+00:00'` and the
caller's `foreign_key_checks`. Generated columns are left to InnoDB. Rows
with an archive time are counted, not imported. A chunk that fails is
rolled back and the import stops: the chunks before it stay committed, and
the error gives the call that resumes. `KILL` is acted on between chunks.

```sql
SELECT duckdb_import('{"dir": "2026-12-24"}');
-- shop.orders: 48210 live rows inserted, 1520 archived rows in the file
--   not imported (duckdb_history_import); shop.customers: 433 live rows inserted
```

- **Result**: per table, `<db.t>: <n> live rows inserted`, then, when not
  zero, `<n> already there (key exists)` (mode `missing`), `<n> skipped
  ("skip")` and `<n> archived rows in the file not imported
  (duckdb_history_import)`; mode `replace` says `<n> live rows written (new
  or replaced)`. Tables are separated by `; `. Notes for generated columns.
- **Privileges**: `FILE`; on every table `INSERT`, and `UPDATE` for modes
  `missing` and `replace`.
- **Errors**: those of `duckdb_history_import` for the batch and its
  values (`... row(s) of the batch cannot be imported exactly (see SHOW
  WARNINGS ...)`, `the columns of <file> are not the columns of <db.t> (see
  SHOW WARNINGS)`); `<db.t>: <n> of <n> live rows imported; the next chunk
  failed, nothing of it written: <error>`, followed by `To resume: SELECT
  duckdb_import(...)` or, when nothing was written, `nothing imported`;
  `"skip" for <db.t> is <n>, the file has <n> live rows`; `"skip" names
  <db.t>, which is not a table of this import`; `chunk_rows is a number of
  rows from 1 to 1000000`; `gtid_next must be AUTOMATIC: each chunk is a
  transaction with its own GTID`; `sql_log_bin = 0: the rows of <db.t>
  would not be written to the binary log, and its DuckDB copy follows the
  binary log ...`.

## duckdb_history_view

```sql
duckdb_history_view(table, view [, column])
```

Creates a history view of `table` (`'db.t'` or `'t'` in the current
database), named `view` (`'db.v'` or `'v'` in the table's database):

```sql
CREATE OR REPLACE SQL SECURITY DEFINER VIEW db.v AS
  SELECT *, CAST(duckdb_archived_at() AS DATETIME(6)) AS archived_at
    FROM db.t WHERE duckdb_history() = 1 WITH CHECK OPTION
```

`column` names the archived time column (default `archived_at`); `''`
creates the view without it.

Reading the view
returns the live and the archived rows of `t`, under LIVE scope and next to
the table itself in one query. How it works and its rules: [History
views](../using/history.md#history-views).

- **Result**: `view db.v: the full history of db.t, archived time in
  column archived_at (definer user@host)` (without the column part for
  `''`).
  Calling it again replaces the view (after `ALTER TABLE ... ADD COLUMN`,
  to add the new columns).
- **Privileges**: `DUCKDB_HISTORY_READER`, because the caller becomes the
  view's definer, and what `CREATE VIEW` needs (`CREATE VIEW`, `SELECT` on
  the table, `DROP` to replace a view). With `sql_log_bin = 0` in the
  session the view is not written to the binary log.
- **Errors**: `the DUCKDB_HISTORY_READER privilege is required (the caller
  becomes the view's definer, whose privilege the view needs)`; `<db.t>
  has no DuckDB copy`; `<db.t> does not keep history (retain_history)`; `a
  history view requires the duckdb_guard plugin, which is not active`;
  `not accepted inside a transaction`; the server's `CREATE VIEW` errors
  (`Duplicate column name` when the table has a column of the archived
  time column's name: we pass another name, or `''`).

## duckdb_history

```sql
duckdb_history()          -- in a history view
duckdb_history(column)    -- in a query: a column of the history table
```

The marker of a history view, written as a condition `duckdb_history() =
1`. The offload translator reads the view's table reference without the
archived filter and drops the condition; the guard sends the query to
DuckDB. Written in a query, its column names the table reference (refused
when an equality links the column to another table). MySQL never evaluates it for a valid
query: when it does (the query was not sent to DuckDB), it fails with
`a history view (or duckdb_history()) can be read only in DuckDB, with a
SELECT ...`, so the query never returns live rows in place of the history.
Where it is accepted, and the refusals: [History
views](../using/history.md#history-views).

## duckdb_archived_at

```sql
CAST(duckdb_archived_at() AS DATETIME(6))   -- in a history view
```

The archived time column of a history view. The offload translator
writes the view's table's `__archived_at` in the session's `time_zone`
(`NULL` for a live row). Anywhere else, or cast otherwise, the query is
refused (`history_archived_at_cast`). MySQL never evaluates it for a valid
query: when it does, it fails with `a history view's archived_at column
can be read only in DuckDB, with a SELECT on the view ...`.

## History maintenance functions

Archived rows of a history table exist only in the DuckDB copy: no DML
reaches them. These functions delete or update them with MySQL's semantics.
The concepts (force, local and replicated requests, undo) are explained in
[History requests](../using/history-requests.md) and
[History requests architecture](../architecture/history-requests.md); this
section is the reference.

### Statement argument

The first argument of `duckdb_history_count`, `duckdb_history_delete` and
`duckdb_history_update` is the text of one statement:

- `DELETE FROM [db.]table WHERE <condition>`
- `UPDATE [db.]table SET col = <value> [, ...] WHERE <condition>`

Rules:

- one table, no alias, no ORDER BY, LIMIT, subquery or second statement;
- a statement without WHERE, or with a constant one (`WHERE 1 = 1`), is never
  executed;
- UPDATE values are constants (`SET flag = 1`, `SET note = 'x'`, `SET d =
  '2020-02-29'`, `SET c = NULL`), not expressions of the row (`SET a = b`).
  Each value is converted as MySQL converts it into the column and stored
  exactly as a load stores it (collation weight, ENUM / SET index, CHAR
  without trailing spaces, TIMESTAMP in the session time zone, TIME,
  DECIMAL). A value MySQL would only accept with a warning (out of range,
  truncated, NULL in a NOT NULL column) is refused. The primary key and
  generated columns cannot be set; each column only once;
- the WHERE is translated by the query offload translator in the caller's
  session settings (`sql_mode`, `time_zone`, character sets) and with the
  caller's privileges: collations, PAD SPACE and dates behave as in InnoDB,
  and anything the translator cannot translate exactly is refused with its
  [reason](refusals.md).

Before it runs, a request waits until the binlog applier has applied the
binary log up to now (at most
[`duckdb_history_request_wait_timeout`](variables.md#duckdb_history_request_wait_timeout)
seconds, default 300; then an error, nothing changed), then runs under the
applier's lock in one DuckDB transaction with its record in
[`DUCKDB_HISTORY_REQUESTS`](information-schema.md#duckdb_history_requests).

### Privileges

| Function | Privileges |
|---|---|
| `duckdb_history_count` | `DUCKDB_HISTORY_ADMIN` and `SELECT` on the table |
| `duckdb_history_delete` | `DUCKDB_HISTORY_ADMIN` and `DELETE` on the table |
| `duckdb_history_update` | `DUCKDB_HISTORY_ADMIN` and `UPDATE` on the table |
| `duckdb_history_undo`, `duckdb_history_undo_purge`, `duckdb_history_redact` | `DUCKDB_HISTORY_ADMIN` |
| `duckdb_history_restore` | `DUCKDB_HISTORY_ADMIN` and `INSERT` on the table (`INSERT` and `UPDATE` with mode `replace`, `SELECT` with `duckdb_history_check_only`) |
| `duckdb_history_import` | `FILE`, `DUCKDB_HISTORY_ADMIN` and, on every table of the batch, the privileges of `duckdb_history_restore` |

The WHERE and the values also need what the same SELECT would need. See
[Privileges](privileges.md#duckdb_history_admin).

### duckdb_history_count

```sql
duckdb_history_count(statement, force)
```

Returns how many rows the DELETE or UPDATE would change; nothing changes.

- `statement`: a DELETE or an UPDATE, as above.
- `force`: FALSE counts archived rows only; TRUE also live rows of the copy.
- **Result**: an integer.

```sql
SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
```

### duckdb_history_delete

```sql
duckdb_history_delete(statement, force [, replicate])
```

Deletes the rows the DELETE statement selects in the copy.

- `statement`: a DELETE, as above.
- `force`: FALSE changes archived rows only, and the copy stays identical to
  InnoDB for LIVE queries. TRUE also changes live rows of the copy: the copy
  becomes `DIVERGED` (its queries run on InnoDB with `ON`, or fail with
  `diverged:` with `FORCED`) until `ALTER TABLE ... SECONDARY_LOAD` (resync,
  history kept) brings it back.
- `replicate` (optional, default FALSE): FALSE changes only this server's
  copy and writes nothing to the binary log. TRUE writes the request to the
  binary log, and every server with the plugin and a copy of the table
  applies it, in binary log order.
- **Result**: a string, `request <id>: <n> rows deleted`, with
  `(replicated)`, the undo hint, or the number of live rows changed when they
  apply.

```sql
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- request 7: 1520 rows deleted

SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE, TRUE);
-- request 10: 1520 rows deleted (replicated)
```

### duckdb_history_update

```sql
duckdb_history_update(statement, force [, replicate])
```

Updates the rows the UPDATE statement selects in the copy. Arguments and
result as for `duckdb_history_delete`, with `rows updated`.

```sql
SELECT duckdb_history_update('UPDATE shop.orders_h SET obsolete = 1, note = ''migrated'' WHERE created_at < ''2021-01-01''', FALSE);
-- request 8: 4310 rows updated
```

### Local and replicated requests

- **Local** (default): run the function on each server (replicas too, also
  with `super_read_only`), one at a time; we can stop, or undo, after the
  first.
- **Replicated** (`replicate` TRUE): the request is written as a row of
  `__duckdb.history_requests` (an InnoDB table, created at the first use) by
  a plugin session, in a transaction of its own with its own GTID. Each
  server's binlog applier, the source's included, applies it with the
  source's translation, in one DuckDB transaction with its applied position.
  The function waits for this server's applier and returns what it did here;
  after `duckdb_history_request_wait_timeout` seconds it returns `request
  pending (replicated): ... (REQUEST_KEY <key>)` instead: the request is in
  the binary log and is applied when the applier gets there (KILL QUERY also
  ends the wait, not the request).
- A replicated request must run on the source: it is refused with
  `sql_log_bin = 0`, with `read_only` / `super_read_only`, or without the
  binary log. Replicas need `log_replica_updates = ON` (the default), since
  their applier reads their own binary log. A server whose copy is missing
  records the request as `failed: ...` and goes on. Each server keeps its own
  undo and its own request ids; the `GTID` column of
  `DUCKDB_HISTORY_REQUESTS` links them.
- `__duckdb` is written by the plugin only: INSERT and UPDATE by users are
  refused; deleting old rows is allowed.

### Undo

A table with `"history_undo_days": N` in its `SECONDARY_ENGINE_ATTRIBUTE`
keeps N days (at most
[`duckdb_history_undo_max_retention_days`](variables.md#duckdb_history_undo_max_retention_days),
default 1) to undo its history requests on the server where they ran. The
result of the request then says so.

```sql
ALTER TABLE shop.orders_h SECONDARY_ENGINE_ATTRIBUTE =
  '{"retain_history": true, "history_undo_days": 1}';   -- no reload of the copy
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- request 9: 1520 rows deleted; undo possible for 1 day(s): SELECT duckdb_history_undo(9)
SELECT duckdb_history_undo(9);          -- the rows are back
SELECT duckdb_history_undo_purge(9);    -- or: final now, the rows are gone
```

`SET SESSION duckdb_history_undo = OFF` keeps no undo for the session's
requests even on such a table (legal erasure: the data must really go); the
result says `undo skipped (session: duckdb_history_undo = OFF)`.

### duckdb_history_undo

```sql
duckdb_history_undo(request_id)
```

Undoes a request made on this server, within its undo window.

- `request_id`: the integer id the request returned (the `ID` column of
  `DUCKDB_HISTORY_REQUESTS`).
- **Result**: `request <id> undone: <n> rows restored`; for a
  [restore](#duckdb_history_restore), `request <id> undone: <n> restored
  rows removed, <n> replaced rows given their values back`; for an
  [import](#duckdb_history_import), `... <n> imported rows removed, ...`.
- **Errors**: no such request on this server; a request that is not `done`
  (already undone or final); a request without undo (its table has no
  `history_undo_days`, the session had `duckdb_history_undo = OFF`, or it
  changed live rows only); a window that has ended (it becomes final at the
  next pass). Requests on a table are undone newest first.

Live rows changed with `force` are never undoable (InnoDB has them: a reload
restores them).

### duckdb_history_undo_purge

```sql
duckdb_history_undo_purge(request_id)
```

Makes a pending request final now: the marked rows are deleted (DELETE) or
the old values dropped (UPDATE, RESTORE, IMPORT: the added rows stay). Without it, the binlog applier makes a
request final when its window ends, when the applier is idle, about once an
hour.

- **Result**: `request <id> is final: <n> marked rows deleted` or `... <n>
  before-image rows dropped` or `... <n> undo rows dropped` (RESTORE, IMPORT).
- **Errors**: as for `duckdb_history_undo`, except the window check.

### duckdb_history_redact

```sql
duckdb_history_redact(request_id)
duckdb_history_redact(request_id, TRUE)   -- replicated
```

Removes a request's statement from the request log. The log keeps the
statement of every request, with the values an UPDATE wrote and the
literals of its WHERE, so after an erasure it can still hold the subject's
data ([Erasure requests](../operations/erasure.md)). The redaction
replaces `STATEMENT` (and the DuckDB translation the log keeps) with
`(redacted)`; the id, kind, table, rows, state, undo mode, who and when
stay, as the audit trail. The redaction is recorded as a request of kind
`REDACT`, whose statement names only the request id.

- `request_id`: the request's id on this server (`ID` in
  [`DUCKDB_HISTORY_REQUESTS`](information-schema.md#duckdb_history_requests)).
- Second argument `TRUE`: the request must be a replicated one. Run on the
  source, the redaction is written to `__duckdb.history_requests`, which
  also loses the request's statement and values, and every server's binlog
  applier redacts its own record of the request (matched by
  `REQUEST_KEY`), in binary log order. The function waits for this server's
  applier, as a replicated request does. Same requirements as replicated
  requests: the binary log, `sql_log_bin = 1`, a server that is not
  read-only.
- Without it, only this server's log changes. A local request is redacted
  on each server where it ran.
- A request that can still be undone (state `done` with an undo window) is
  refused: make it final first with
  [`duckdb_history_undo_purge`](#duckdb_history_undo_purge), on every
  server for a replicated request (undo is per server). A server where it
  is still undoable records the replicated redaction as `failed: ...` and
  goes on; redact it there locally once it is final.
- **Result**: `request <id> redacted: ...; request <n> records the
  redaction`; `... was already redacted ...` when there is nothing left.
  Redacting locally a replicated request adds that the other servers and
  `__duckdb.history_requests` still keep it.
- **Errors**: no such request on this server; a request that can still be
  undone; a `REDACT` record; `TRUE` with a local request; the common errors
  above.

```sql
SELECT duckdb_history_undo_purge(12);
SELECT duckdb_history_redact(12, TRUE);
-- request 12 redacted (replicated): its statement is no longer kept here,
-- on the other servers or in __duckdb.history_requests; request 15 records
-- the redaction
```

The binary logs and backups taken before keep the statement until they
expire: see [Erasure requests](../operations/erasure.md#outside-the-lake).

### duckdb_history_restore

```sql
duckdb_history_restore('db.table', 'file' [, 'options'])
```

Brings back archived rows of one history table from a backup copy of the
repository: rows deleted from the history by mistake (beyond their undo
window, or without undo), or lost. The procedure is in
[Backup and restore](../operations/backup.md#history-restore).

- `db.table`: the table (or `table`, in the current database); it must
  have a loaded copy that keeps history.
- `file`: the backup's `repository.duckdb` (for example the one
  [`duckdb_backup_begin`](#duckdb_backup_begin) wrote), as a path relative
  to [`duckdb_restore_path`](variables.md#duckdb_restore_path); DuckDB reads
  no other directory. Without `..`, not absolute.
- `options` (optional), a JSON object:
    - `"mode"`: `"missing"` (default) adds the backup's archived rows the
      copy does not have; `"replace"` also gives the rows that differ the
      backup's values;
    - `"archived_from"`, `"archived_to"`: only rows archived in that range
      (UTC, as the binary log times the archive times come from);
    - `"source_table"`: the table's name in the backup, for a table renamed
      since;
    - `"replicate"`: `true` restores on every server (replicated mode, below);
      `false` (default) on this server only.

Rows are matched on the primary key and the archive time. Each archived row
of the backup is:

- **missing** in the copy: added;
- **present** with the same values: left alone;
- **different** (changed since, for example by `duckdb_history_update`):
  left alone and listed in `SHOW WARNINGS` (the first 10), or replaced with
  `"mode": "replace"`;
- **pending a delete** (marked by an undoable `duckdb_history_delete`):
  left alone; `duckdb_history_undo` brings it back.

Live rows are never touched: they follow InnoDB. The table's structure must
be the same in the backup and now (every column's type, MySQL type,
nullability and collation, and the primary key); every difference is listed
in `SHOW WARNINGS` and nothing is restored. The restore runs under the
applier's lock in one DuckDB transaction, recorded in
[`DUCKDB_HISTORY_REQUESTS`](information-schema.md#duckdb_history_requests)
with `KIND = 'RESTORE'`. On a table with `history_undo_days` it can be
undone like the other requests ([Undo](#undo)): `duckdb_history_undo`
removes the rows it added and gives the replaced rows their values back.
With
[`duckdb_history_check_only`](variables.md#duckdb_history_check_only) `ON`
it only counts, on this server, also with `"replicate": true`.

In replicated mode the request goes through the binary log, like a
[replicated history request](../architecture/history-requests.md#replicated-mode):
it is run on the source (binary log on, `sql_log_bin = 1`, not read only).
The source counts its copy against the backup, then every server's applier,
the source's included, restores from the same `file` under its own
`duckdb_restore_path`. Each server must find the source's counts: a copy
whose history differs records the request as `failed: the backup's rows
compare differently here ...` and the applier goes on (a local restore
there repairs it). A server that cannot read the file stops its applier
until the file is there and the applier is restarted
([Troubleshooting](../operations/troubleshooting.md#restore-file-missing)).

```sql
SELECT duckdb_history_restore('sales.orders', '2026-12-22/duckdb/repository.duckdb');
-- request 12: 1520 archived rows restored, 48210 already present, 0 different
```

- **Result**: `request <id>: <n> archived rows restored, <n> already
  present, <n> different` (with `(replaced)`, `(replicated)`, and `<n> pending a delete`
  when there are some), then the undo window or `undo skipped (session:
  duckdb_history_undo = OFF)` as for the other requests; replicated, after
  `duckdb_history_request_wait_timeout`, `request pending (replicated) ...`
  as for the other requests; with check only, `check only: <n> archived rows
  would be restored, ...`.
- **Errors**: `duckdb_restore_path is not set ...`; `the file must be a
  path relative to duckdb_restore_path ...`; `... is not a file`; `cannot
  open ... as a DuckDB repository`; `the backup ... has no copy of db.t`;
  `... does not keep history`; `the structure of db.t does not match its
  copy in the backup (n differences, see SHOW WARNINGS); nothing
  restored`; `the structure of ... is not recorded (a copy loaded before
  2026-12-13 ...)`: such a backup cannot be used by the restore; options (`unknown key`, `mode is "missing" ... or
  "replace"`, `... is not a time`, `replicate is true or false`); replicated
  mode refused without the binary log, with `sql_log_bin = 0` or on a
  read-only server; `the replicated restore was not applied on this server
  (failed: ...)`).

### duckdb_history_import

```sql
duckdb_history_import('{"dir": "<directory>"[, "tables": ["db.table", ...]]
                       [, "mode": "missing" | "replace"]
                       [, "archived_from": "<time>"] [, "archived_to": "<time>"]
                       [, "replicate": true | false]}')
```

Puts the archived rows of a batch of files (a directory with a
`manifest.json`, as [`duckdb_export`](#duckdb_export) writes it with scope
FULL, or written by hand) straight into the history copies, with the rules
of [`duckdb_history_restore`](#duckdb_history_restore). The procedure and
the manifest are in
[Import and export](../operations/import-export.md#history-import).

- `"dir"`: the batch directory, relative to
  [`duckdb_files_path`](variables.md#duckdb_files_path). Without `..`, not
  absolute.
- `"tables"`: only these tables of the manifest (default: all of them).
- `"mode"`, `"archived_from"`, `"archived_to"`, `"replicate"`: as for
  `duckdb_history_restore`.

Every value is checked against the MySQL column before anything is written:
a value MySQL would round, truncate, convert or refuse (a DECIMAL with more
digits, a string longer than the column or with a character the column's
character set does not have, a date out of range, a TIME beyond 838 hours,
an ENUM or SET value not in the list, invalid JSON, a NULL in a NOT NULL
column, ...) refuses the whole batch, with the first 10 rows per table and
their reasons in `SHOW WARNINGS`. So are a primary key and archive time
twice in a file, and a file whose `sha256` or `rows` differ from the
manifest's. JSON values are kept as MySQL prints them; the hidden weight,
ENUM and SET columns of the copy are computed as a load computes them.

Live rows of the file (no archive time) are not imported: they are counted
in the result; they belong in InnoDB. Each table is recorded in
[`DUCKDB_HISTORY_REQUESTS`](information-schema.md#duckdb_history_requests)
with `KIND = 'IMPORT'` and can be undone like a restore. Locally the whole
batch is one DuckDB transaction. In replicated mode each table is its own
request in the binary log, and every server's applier reads the same file
under its own `duckdb_files_path`, checks it again and must find the
source's counts (as for a replicated restore).

```sql
SELECT duckdb_history_import('{"dir": "2026-12-24"}');
-- shop.orders: request 14, 1520 archived rows imported, 0 already present, 0 different,
--   48210 live rows in the file not imported (they go through InnoDB),
--   undo for 7 day(s): SELECT duckdb_history_undo(14)
```

- **Result**: per table, joined by `; `: `db.t: request <id>, <n> archived
  rows imported, <n> already present, <n> different` (with `(replaced)`,
  `<n> pending a delete`, `<n> live rows in the file not imported` when
  there are some), then the undo window; ` (replicated)` at the end; with
  check only, `check only: db.t: <n> archived rows would be imported, ...`.
- **Errors**: `duckdb_files_path is not set ...`; `"dir" must be a path
  relative to duckdb_files_path ...`; `... is not a file: a batch directory
  holds a manifest.json`; `... is not a manifest`; `db.t is not in the
  batch's manifest`; `... does not keep history`; `column ... is
  generated`; `geometry columns cannot be imported yet ...`;
  `the columns of ... are not the columns of db.t's copy (see SHOW
  WARNINGS)`; `... has no __archived_at column and the manifest gives no
  "archived_at"`; `<n> row(s) of the batch cannot be imported exactly (see
  SHOW WARNINGS ...); nothing imported`; `<n> file(s) of the batch are not
  the files of the manifest ...`; the options and the replicated mode as for
  `duckdb_history_restore`.

### Counters

[`duckdb_history_requests`](status.md#duckdb_history_requests),
[`duckdb_history_request_rows`](status.md#duckdb_history_request_rows) and
[`duckdb_history_request_failures`](status.md#duckdb_history_request_failures)
count the requests, the rows they changed and the failures.
