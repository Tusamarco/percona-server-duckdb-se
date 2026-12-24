<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# Import and export

The copies can be written to Parquet, CSV or JSON files, for other tools or
another system. Importing files back (live rows through InnoDB, archived rows
straight into a history copy) is being built (DWL#14 14g) and is not
available yet.

## The files directory {#files-path}

DuckDB reads and writes files only in the repository directory, the spill
directory, [`duckdb_restore_path`](../reference/variables.md#duckdb_restore_path)
and [`duckdb_files_path`](../reference/variables.md#duckdb_files_path). Exports
go to the last one, set in the configuration (read only: a restart applies
it):

```ini
[mysqld]
loose-duckdb_files_path = /data/duckdb-files
```

It must be apart from the datadir, the repository directory and the spill
directory: DuckDB writes there, and must never overwrite the repository. As
for `SELECT ... INTO OUTFILE`, an export needs the `FILE` privilege, and the
files belong to the user mysqld runs as.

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
