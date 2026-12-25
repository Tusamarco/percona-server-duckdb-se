<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# Import and export

The copies can be written to Parquet, CSV or JSON files, for other tools or
another system, and archived rows can be imported from such files straight
into a history copy. Importing live rows through InnoDB is being built
(DWL#14 14g-3) and is not available yet.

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
  "applied_position": {"file": "binlog.000042", "pos": 81930, "gtid": "...:1-5310"},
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

### A batch written by hand {#import-manifest}

A batch from another system needs only a manifest and the files:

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
  an `__archived_at` column.
- CSV files have a header; an unquoted empty field is NULL and `""` is an
  empty string. JSON files have one object per line.

Values are read as the [export writes them](#values): `TIMESTAMP` and
`__archived_at` in UTC (text without an offset is UTC; an offset is
converted), `TIME` as MySQL's text, `ENUM` and `SET` as text, bytes as
DuckDB's text for bytes (`\x00\xFF`) in CSV and JSON. JSON values are
kept as MySQL prints them (`{"b":1,"a":[1, 2.50]}` becomes
`{"a": [1, 2.5], "b": 1}`).
