<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# Import and export

The copies can be written to Parquet, CSV or JSON files, for other tools or
another system, and archived rows can be imported from such files straight
into a history copy. Live rows are imported into InnoDB, from where the
binlog applier brings them to the copies and replication to the replicas.

## The files directory {#files-path}

DuckDB reads and writes files only in the repository directory, the spill
directory, [`duckdb_restore_path`](../reference/variables.md#duckdb_restore_path)
and [`duckdb_files_path`](../reference/variables.md#duckdb_files_path). Exports
go to the last one, and imports read from it, set in the configuration (read only: a restart applies
it):

```ini
[mysqld]
loose-duckdb_files_path = /data/duckdb-files
```

It must be apart from the datadir, the repository directory and the spill
directory: DuckDB writes there, and must never overwrite the repository. As
for `SELECT ... INTO OUTFILE` and `LOAD DATA INFILE`, an export or an import
needs the `FILE` privilege, and the files belong to the user mysqld runs
as.

## Export a batch of tables {#export}

[`duckdb_export`](../reference/functions.md#duckdb_export) writes the tables
listed, read from their copies, into a new directory:

```sql
SELECT duckdb_export('{"dir": "2026-12-24", "tables": ["shop.orders", "shop.customers"]}');
-- exported 2 table(s), 1520433 rows (parquet, scope LIVE) to 2026-12-24: manifest.json
```

```text
/data/duckdb-files/2026-12-24/
  manifest.json
  shop.orders.parquet
  shop.customers.parquet
```

- **One point for the whole batch.** The function waits for the binlog
  applier to reach the binary log end, then reads every table in one DuckDB
  transaction. The files agree with each other and with InnoDB at that point
  (the applied position in the manifest), while writes go on.
- **LIVE or FULL.** `"scope": "LIVE"` (the default) writes the live rows, as
  InnoDB has them. `"scope": "FULL"` also writes the archived rows of history
  tables, with their archive time as the last column, `__archived_at`
  (UTC). FULL needs `DUCKDB_HISTORY_READER`.
- **Formats.** Parquet (the default) keeps the types: DECIMAL with its scale,
  dates, timestamps marked as UTC, bytes. CSV (with a header) and JSON (one
  object per line) are text; the manifest's column types say how to read
  them.
- **Only tables with a copy.** A table without a copy is refused: it can be
  read only from InnoDB, at another point than the copies while writes go
  on.

### The manifest {#manifest}

```json
{
  "duckdb_se_export": 1,
  "created": "2026-12-24T13:21:46Z",
  "server_uuid": "...",
  "applied_position": {"file": "binlog.000042", "pos": 81930, "gtid": "...:5310",
                       "gtid_set": "...:1-5310,...:duckdb_avoid_purge:1-12"},
  "format": "parquet",
  "scope": "LIVE",
  "timestamps": "TIMESTAMP and __archived_at in UTC",
  "tables": [
    {"table": "shop.orders", "file": "shop.orders.parquet", "scope": "LIVE",
     "rows": 1520000, "sha256": "...",
     "columns": [{"name": "id", "mysql_type": "int"}, ...]}
  ]
}
```

`applied_position` is the point of the batch in the binary log of the
server that exported it: `file` and `pos` as a binary log coordinate,
`gtid` the last transaction applied to the copies, `gtid_set` every GTID
before that point (the files hold what those transactions wrote; see
[Replicate from the exporting server](#provision-replica)).
`sha256` lets a reader check that a file is the one written. File names are
the table names, with characters other than letters, digits, `_`, `-` and
`$` written as `%XX`.

### Values {#values}

Values are as MySQL returns them, except:

| Column | In the files |
|---|---|
| `TIMESTAMP`, `__archived_at` | UTC: Parquet timestamp marked as UTC; CSV and JSON text ending in `+00:00` |
| `TIME` | MySQL's text, for example `-838:59:59.000` (DuckDB's TIME holds only one day) |
| `ENUM`, `SET` | the value as text |
| `JSON` | JSON in JSON files, text in CSV and Parquet |
| `BINARY`, `VARBINARY`, `BLOB`, `GEOMETRY` | bytes in Parquet; DuckDB's text for bytes in CSV and JSON (`\x00\xFF`) |

In CSV a NULL is an unquoted empty field and an empty string is `""`. A
reader must keep them apart; with DuckDB:
`read_csv('t.csv', allow_quoted_nulls = false)`.

Rows pending an undoable `duckdb_history_delete` are not written.

## Import archived rows into a history copy {#history-import}

[`duckdb_history_import`](../reference/functions.md#duckdb_history_import)
reads a batch directory under `duckdb_files_path` and puts its archived rows
into the history copies: for example the archived rows of a FULL export
taken on another server, or before the history was deleted.

```sql
SELECT duckdb_history_import('{"dir": "2026-12-24"}');
-- shop.orders: request 14, 1520 archived rows imported, 0 already present, 0 different,
--   48210 live rows in the file not imported (they go through InnoDB),
--   undo for 7 day(s): SELECT duckdb_history_undo(14)
```

It follows the rules of the
[history restore](backup.md#history-restore): rows are matched on the
primary key and the archive time; missing rows are added, rows present with
the same values are left alone, rows that differ are listed in `SHOW
WARNINGS` (or replaced with `"mode": "replace"`); `"archived_from"` and
`"archived_to"` limit the archive times; `duckdb_history_check_only` only
counts; the request can be undone within the table's `history_undo_days`;
`"replicate": true` applies it on every server, each reading the batch from
its own `duckdb_files_path` (a server without the file stops its applier:
[Troubleshooting](troubleshooting.md#restore-file-missing)).

- **Nothing that MySQL would not keep.** Before anything is written, every
  value of every file is checked against its MySQL column: one value MySQL
  would round, truncate, convert or refuse, and the whole batch is refused,
  with the rows and their reasons in `SHOW WARNINGS` (the first 10 per
  table). So it is when a primary key and archive time appear twice in a
  file, or when a file's `sha256` or `rows` are not the manifest's.
- **Archived rows only.** Rows without an archive time are live rows: they
  are counted, not imported. They go into InnoDB.
- **The table as it is now.** The file's columns must be the copy's (names,
  in any order and case, plus `__archived_at`); the manifest's column types,
  when given, are compared with the table's and differences are warned
  about. Tables with generated or geometry columns are refused.
- **One transaction.** Locally the whole batch goes in one DuckDB
  transaction; replicated, each table is its own request.

## Import live rows into InnoDB {#live-import}

[`duckdb_import`](../reference/functions.md#duckdb_import) reads a batch
directory under `duckdb_files_path` and inserts its live rows into the
InnoDB tables, as ordinary transactions: the binlog applier brings them to
the copies, replication to the replicas, triggers fire and foreign keys are
checked. A table of the batch does not need a copy.

```sql
SELECT duckdb_import('{"dir": "2026-12-24"}');
-- shop.orders: 48210 live rows inserted, 1520 archived rows in the file
--   not imported (duckdb_history_import); shop.customers: 433 live rows inserted
```

- **Checked first, as the history import.** Every value of every file is
  checked against its MySQL column before the first row is written; one
  value MySQL would round, truncate, convert or refuse, and nothing is
  imported, with the rows and their reasons in `SHOW WARNINGS`. So it is
  for a primary key twice in a file, a file whose `sha256` or `rows` are
  not the manifest's, and the empty `ENUM` value (strict mode refuses it).
- **The table as it is now.** The file's columns must be the table's, in
  any order and case: a column missing from the file, or one the table does
  not have, is refused and listed in `SHOW WARNINGS`. Generated columns are
  computed by InnoDB: their values in the file are not used (a note says
  so). An `AUTO_INCREMENT` value of 0 is kept.
- **Live rows only.** Rows with an archive time are counted, not imported:
  they go into the history copy with
  [`duckdb_history_import`](#history-import).
- **Modes.** `"insert"` (the default) stops at a primary or unique key that
  exists; `"missing"` leaves the rows whose key exists alone and inserts
  the others; `"replace"` gives the rows whose key exists the file's
  values.
- **In chunks.** The rows go in the order of the manifest (or of
  `"tables"`) and of each file, in transactions of `"chunk_rows"` rows
  (default 10000). A chunk that fails (a duplicate key, a foreign key, a
  lock wait timeout, `KILL`) is rolled back and the import stops; the
  chunks before it stay committed, and the error gives the call that
  resumes after them:

```sql
SELECT duckdb_import('{"dir": "k", "chunk_rows": 2}');
-- ERROR: duckdb_import UDF failed; test.k: 4 of 9 live rows imported; the next
--   chunk failed, nothing of it written: Duplicate entry '6' for key
--   'k.PRIMARY' (error 1062). To resume: SELECT duckdb_import('{"dir": "k",
--   "tables": ["test.k"], "skip": {"test.k": 4}, "chunk_rows": 2}')
```

- **As the caller.** The rows are written with the caller's account and
  roles: `INSERT` on every table (and `UPDATE` for modes `missing` and
  `replace`), `read_only` and `super_read_only` apply, and the caller's
  `foreign_key_checks` is kept. With foreign keys, the manifest lists the
  parent tables first, or the import runs with `foreign_key_checks = 0`.
- **The binary log.** Each chunk is a transaction with its own GTID
  (`gtid_next` must be `AUTOMATIC`). With `sql_log_bin = 0` only tables
  without a copy can be imported: a copy follows the binary log, and would
  differ from InnoDB.

### Provision a server from an export {#provision}

A new server with the same schema gets the archived rows and the live rows
of a FULL export, in that order:

```sql
-- the tables created, with their copies loaded (empty)
SELECT duckdb_history_import('{"dir": "2026-12-24"}');   -- archived rows, into the copies
SELECT duckdb_import('{"dir": "2026-12-24"}');           -- live rows, into InnoDB
```

The two imports write to different places: the archived rows go straight
into the copies of this server (with `"replicate": true`, of every server),
the live rows into InnoDB and the binary log, and from there to the copies
and the replicas.

### Replicate from the exporting server {#provision-replica}

After the imports, the new server can replicate from the server that
exported the batch, from the batch's point on. With GTIDs (`gtid_mode = ON`
on both), the manifest's `gtid_set` tells the new server what it holds:

```sql
SET GLOBAL gtid_purged = '+<applied_position.gtid_set of the manifest>';
CHANGE REPLICATION SOURCE TO SOURCE_HOST = '<exporting server>', SOURCE_PORT = 3306,
  SOURCE_USER = '<replication user>', SOURCE_PASSWORD = '<password>',
  SOURCE_AUTO_POSITION = 1;
START REPLICA;
```

Without auto position, the same point as a coordinate:
`SOURCE_AUTO_POSITION = 0, SOURCE_LOG_FILE = '<file>', SOURCE_LOG_POS = <pos>`.

- **The source keeps its binary logs** from that point until the replica
  has read them: no `PURGE BINARY LOGS` past it, and a
  `binlog_expire_logs_seconds` long enough for the copy and the imports.
- **Only the batch's tables are on the new server.** A later transaction on
  another table of the source stops replication on it, unless that table is
  there too or filtered out (`CHANGE REPLICATION FILTER`).
- **The imports are the new server's own transactions.** The `CREATE TABLE`
  statements and the chunks of `duckdb_import` have GTIDs with the new
  server's `server_uuid`, which the source does not have. Replication does
  not mind, but for a failover or a GTID comparison they are errant
  transactions. We make them known to the other servers with one empty
  transaction per GTID on the source, which replication passes on:
  `SET gtid_next = '<uuid>:<n>'; BEGIN; COMMIT;` for each, then
  `SET gtid_next = 'AUTOMATIC'`.
- `gtid_purged = '+...'` is refused when the set overlaps the new server's
  `gtid_executed`: a new server, which never replicated from that source,
  does not.

## A batch written by hand {#import-manifest}

A batch from another system needs only a manifest and the files, for both
imports:

```json
{
  "format": "csv",
  "csv": {"delimiter": ",", "quote": "\""},
  "tables": [
    {"table": "shop.orders", "file": "orders.csv", "rows": 1520,
     "archived_at": "2010-06-30 12:00:00"}
  ]
}
```

- `"table"` (required) and `"file"` (a name in the batch directory) per
  table; `"format"` (`parquet`, `csv`, `json`) for the batch or per table,
  else the file's extension; `"rows"` and `"sha256"` are checked when
  given.
- `"archived_at"` (UTC) is the archive time of every row of a file without
  an `__archived_at` column (history import only; without it the rows are
  live rows).
- CSV files have a header; an unquoted empty field is NULL and `""` is an
  empty string. JSON files have one object per line.

Values are read as the [export writes them](#values): `TIMESTAMP` and
`__archived_at` in UTC (text without an offset is UTC; an offset is
converted), `TIME` as MySQL's text, `ENUM` and `SET` as text, bytes as
DuckDB's text for bytes (`\x00\xFF`) in CSV and JSON. JSON values are
kept as MySQL prints them (`{"b":1,"a":[1, 2.50]}` becomes
`{"a": [1, 2.5], "b": 1}`).
