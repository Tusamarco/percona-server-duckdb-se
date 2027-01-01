# Tables with a DuckDB copy

This page describes how we declare a table that gets a columnar copy in
DuckDB, which tables qualify, how each MySQL data type and collation is
stored in the copy, and the two kinds of copy: the classic copy, which
follows InnoDB exactly, and the history copy, which keeps rows purged from
InnoDB.

Declaring the secondary engine does not copy any data. The copy is created
by `ALTER TABLE ... SECONDARY_LOAD` (see [Load, unload and drop](load-unload.md)).

## Requirements

A table can have a DuckDB copy when:

- It has a primary key. Tables without a primary key are refused.
- Its foreign keys follow the rules below.
- Its column types are supported (see [Data types](#data-types)). Other
  types (`VECTOR`, `DECIMAL` above 38 digits) make the load fail, and the
  error names the column.
- Its data holds no zero dates and no zero timestamps.

Columns marked `NOT SECONDARY` are not copied.

String columns whose collation DuckDB cannot compare natively (`_ci`,
`_as_cs`, `general_ci`, latin1 and other non-UTF-8 collations) get a hidden
weight column in the copy: MySQL's sort weight of each value. Queries run in
DuckDB then follow the MySQL collation (see [Collations](#collations)).

!!! note "Copies loaded before 2026-11-14"
    Copies loaded before 2026-11-14 have no weight columns. Reload them: a
    classic table with `SECONDARY_UNLOAD` followed by `SECONDARY_LOAD`, a
    history table with `SECONDARY_LOAD` (a resync, which keeps the archived
    rows).

### Foreign keys

Foreign keys are allowed, cascading ones included, with the default
`innodb_native_foreign_keys = OFF`. MySQL 9.7 then runs cascades in the SQL
layer and writes the cascaded rows to the binary log, so the copies follow
them. A tagged purge on a parent table archives the cascaded rows of a
history child table.

With `innodb_native_foreign_keys = ON`, InnoDB applies cascades without
logging them. A table that is the child of an `ON DELETE` or `ON UPDATE`
key with `CASCADE`, `SET NULL` or `SET DEFAULT` is then refused.

!!! warning
    Do not switch `innodb_native_foreign_keys` to `ON` while such copies are
    loaded. The variable is read-only and needs a restart, and after the
    restart the copies would miss the cascaded changes.

## Data types {#data-types}

The rule behind every row of the tables below: a query that runs in DuckDB
returns exactly what InnoDB returns. What cannot be translated exactly is
refused and runs on InnoDB; with `use_secondary_engine = FORCED` it fails
with an error that gives the reason (see
[Refusal reasons](../reference/refusals.md)).

| MySQL type | DuckDB type in the lake | Notes |
|---|---|---|
| `TINYINT`, `SMALLINT`, `MEDIUMINT`, `INT`, `BIGINT` | `TINYINT`, `SMALLINT`, `INTEGER`, `INTEGER`, `BIGINT`; `UTINYINT` ... `UBIGINT` when `UNSIGNED` | Unsigned `+` and `*` run in DuckDB only when the result cannot leave 0..2^64-1. Unsigned `-` runs in DuckDB: we compute the exact difference, and a row out of range stops the run, so the statement runs on InnoDB and gets MySQL's own answer (in FULL scope, error 1690). |
| `DECIMAL(p,s)`, p ≤ 38 | `DECIMAL(p,s)` | Exact. Results that MySQL declares with more than 38 digits: see [`duckdb_decimal_overflow`](../reference/variables.md#duckdb_decimal_overflow) and [Queries in DuckDB](queries.md). |
| `DECIMAL(p,s)`, p > 38 | not supported | The table cannot be loaded. |
| `FLOAT`, `DOUBLE` | `FLOAT`, `DOUBLE` | FLOAT values are sent as FLOAT (MySQL's shortest digits). For `SUM` and `AVG` the last digits can differ; see [`duckdb_offload_float_aggregates`](../reference/variables.md#duckdb_offload_float_aggregates). |
| `DATE` | `DATE` | Zero dates (`0000-00-00`, month or day 0) cannot be loaded. |
| `DATETIME(n)` | `TIMESTAMP` (microseconds) | Zero dates cannot be loaded. |
| `TIMESTAMP(n)` | `TIMESTAMP`, in UTC | MySQL stores UTC too. Constants are converted in the session time zone, as MySQL does. Functions on TIMESTAMP columns run in the session time zone: fixed offsets, and zones with daylight saving time through MySQL's own time zone tables. Zero timestamps cannot be loaded. |
| `TIME(n)` | `BIGINT`, signed microseconds | Keeps MySQL's full range, -838:59:59 to 838:59:59 (DuckDB's `TIME` covers only one day). Compared, grouped and ordered as MySQL does; most functions on TIME are refused (see [SQL support](sql-support.md)). |
| `YEAR` | `USMALLINT` (the year number) | Shown as MySQL shows it, `0000` included. |
| `BIT(n)` | `UBIGINT` (the value) | Sent to the client as bytes, as MySQL does. |
| `ENUM` | `VARCHAR` (the value) and a hidden `__n_<col>` `USMALLINT` (the element position) | `ORDER BY e`, `e = 2` and `e + 0` use the position; string comparisons and `MIN` / `MAX` use the string, as in MySQL. |
| `SET` | `VARCHAR` (the value) and a hidden `__n_<col>` `UBIGINT` (the bitmask) | As ENUM, with the bitmask. |
| `CHAR`, `VARCHAR`, `TINYTEXT` ... `LONGTEXT` | `VARCHAR` (UTF-8) and, for some collations, a hidden `__w_<col>` `BLOB` (see [Collations](#collations)) | Every character set is converted to UTF-8 at load. |
| `BINARY`, `VARBINARY`, `TINYBLOB` ... `LONGBLOB` | `BLOB` | The bytes as they are. |
| `JSON` | `JSON` (DuckDB's JSON type: validated text) | The text MySQL prints for the value, the same from the load and from the binary log (the applier converts MySQL's binary JSON with the server's own code). Selecting the column, `IS [NOT] NULL` and `COUNT(j)` run in DuckDB. Comparisons, `->` / `->>`, JSON functions, `GROUP BY`, `ORDER BY`, `DISTINCT`, other aggregates and set operations on a JSON column are refused. |
| Spatial types (`GEOMETRY`, `POINT`, `POLYGON` ...) | `BLOB` (SRID and WKB, MySQL's bytes) | Selecting the column, `IS [NOT] NULL` and `COUNT(g)` run in DuckDB; spatial functions and comparisons are refused. |
| Generated columns (`VIRTUAL`, `STORED`), expression defaults | the column's own type | The values InnoDB computed: the load and the binary log row images carry them, virtual columns included. Queries on them run in DuckDB. |
| `VECTOR` | not supported | The table cannot be loaded. |

!!! warning "Partial JSON updates"
    With `binlog_row_value_options = PARTIAL_JSON` the binary log carries
    only the changed part of a JSON value, and the copy becomes stale. Keep
    that variable empty on servers with DuckDB copies.

### Hidden columns

The hidden columns (`__w_<col>`, `__n_<col>`, and `__archived_at` in history
copies) exist in the lake only. MySQL users see only the table's own
columns. The hidden columns are visible when we read the lake directly with
DuckDB (see
[Reading the lake while MySQL is down](../operations/troubleshooting.md#reading-the-lake)).

## Collations {#collations}

String comparisons in DuckDB follow the MySQL collation of the column:

| MySQL collation | In DuckDB | Behavior |
|---|---|---|
| Binary strings (`BINARY`, `VARBINARY`, `BLOB`), NO PAD binary collations (`utf8mb4_0900_bin`) | the bytes | Exact. |
| PAD SPACE binary collations (`utf8mb4_bin`, `utf8mb3_bin`) | CHAR columns: the value itself (stored without trailing spaces). VARCHAR columns and expressions: the value without trailing spaces (`rtrim`). A padded key for sorting. | `'a' = 'a '` is true, as in MySQL. |
| `latin1_bin`, `ascii_bin` | the hidden weight column; for expressions (which have no weight column) the value, since the bytes and their order match | Exact. |
| Every other collation: `_ci`, `_ai_ci`, `_as_cs`, `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci` and the other non-UTF-8 collations | the hidden weight column `__w_<col>`: MySQL's own sort weight of each value, computed at load and by the applier | Comparisons, `GROUP BY`, `ORDER BY`, joins and `COUNT(DISTINCT ...)` behave exactly as in InnoDB, accents and non-ASCII text included. `LIKE` runs through MySQL's own LIKE code inside DuckDB; string expressions (`SUBSTRING(name, 1, 3) = ...`, `GROUP BY LEFT(name, 1)`) through MySQL's weight function inside DuckDB; `SELECT DISTINCT` and `UNION` / `INTERSECT` / `EXCEPT` on the collation keys. Not supported yet: `UPPER` / `LOWER`. |

How the MySQL functions run inside DuckDB is described in
[Collations and MySQL functions](../architecture/collations.md).

### The spelling shown for a group

Under a collation such as `_ci`, a group (`GROUP BY name`) can hold several
values that the collation calls equal, for example `'José'` and `'jose'`.
MySQL shows the first row it meets, which depends on its plan.

- With [`duckdb_grouped_spelling`](../reference/variables.md#duckdb_grouped_spelling)
  `= ANY` (the default), DuckDB shows one of them: the same value for the
  collation, but maybe not the same bytes as InnoDB.
- With `STRICT`, DuckDB checks each group of the result, and the query runs
  on InnoDB when a group holds more than one stored spelling.

See [Queries in DuckDB](queries.md) for the other offload settings.

## Classic copy {#classic-copy}

A classic copy follows InnoDB exactly: rows deleted in InnoDB are deleted in
DuckDB.

```sql
CREATE TABLE orders (
  id BIGINT PRIMARY KEY,
  amount DECIMAL(12,2),
  created_at DATETIME
) SECONDARY_ENGINE = duckdb;

-- an existing table:
ALTER TABLE orders SECONDARY_ENGINE = duckdb;
```

## History copy (retain_history) {#history-copy}

In a history copy, rows removed from InnoDB by a **purge** are kept in
DuckDB as archived rows, with the time of the purge in the hidden column
`__archived_at`. InnoDB keeps only the recent data; DuckDB keeps everything.
How to purge, and how queries choose between live data and full history, is
described in [History, purge and scope](history.md).

```sql
CREATE TABLE orders_h (
  id BIGINT PRIMARY KEY,
  amount DECIMAL(12,2),
  created_at DATETIME
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';

-- an existing table:
ALTER TABLE orders_h SECONDARY_ENGINE = duckdb,
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
```

!!! warning
    With a history copy, DuckDB holds the only copy of the archived rows.
    Back up the lake (see [The lake on disk](../config/lake.md)), and note
    that unloading or discarding the copy needs an explicit confirmation
    (see [Load, unload and drop](load-unload.md)).

## SECONDARY_ENGINE_ATTRIBUTE {#secondary-engine-attribute}

`SECONDARY_ENGINE_ATTRIBUTE` is a JSON object with these possible keys:

| Key | Type | Meaning |
|---|---|---|
| `retain_history` | boolean | Keep purged rows as archived rows. Requires `sync_binlog = 1` and `innodb_flush_log_at_trx_commit = 1` ([kept so](../config/server.md#history-copies) while history copies exist). |
| `history_undo_days` | integer ≥ 1 | Days during which [`duckdb_history_delete`](history-requests.md) and `duckdb_history_update` on this table can be undone. Requires `retain_history`. At most [`duckdb_history_undo_max_retention_days`](../reference/variables.md#duckdb_history_undo_max_retention_days) (default 1): above it, an explicit `SECONDARY_LOAD` is refused, and a value set through DDL is capped. Absent: no undo. Changing only this attribute does not reload the copy. |
| `adopt_history_from` | string `"db.table"` or `"table"` | At the next `SECONDARY_LOAD`, take over the stale history copy of another table (see [Detach and reattach](detach-reattach.md#adopt-history-from)). Requires `retain_history`. |
| `cluster_by` | string, a column name | Sort the copy's rows by this column at every load (see [Row order](#cluster-by)). |

Any other key is an error at load time.

### Row order (cluster_by) {#cluster-by}

DuckDB keeps the minimum and maximum of every column for each group of
about 122,880 rows, and a scan skips the groups a filter cannot match. A
copy is written in primary key order, so a filter on another column (a
date range, a customer) usually finds matching rows in every group and
skips nothing. With `cluster_by` the load sorts the rows by that column,
then by the primary key: the rows of a range sit in a few groups and
DuckDB reads only those.

```sql
CREATE TABLE orders (id BIGINT PRIMARY KEY, created DATE, ...)
  SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"cluster_by": "created"}';
```

- The order is made by the load: `SECONDARY_LOAD`, a reload, and the
  rebuild of the copy after a DDL. Rows the applier writes later are
  appended in commit order, so the order degrades with changes until the
  next load.
- NULLs come last. A column whose collation DuckDB cannot compare is
  sorted by its hidden weight column, which is the order MySQL uses.
- Large tables are sorted in runs. A run holds at most a quarter of
  [`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit)
  (estimated from InnoDB's mean row length), so its sort never spills to
  disk and the temporary directory never has to hold the table. A table
  that fits in one run is fully sorted. With several runs, a filter on the
  column reads about one row group (122,880 rows) per run instead of every
  row group: for example 10 billion rows in runs of 10 million read about
  1,000 of 81,000 row groups for a narrow range.
  [`DUCKDB_TABLES.CLUSTER_RUNS`](../reference/information-schema.md) shows
  the number of runs (1: fully sorted). A larger memory limit gives fewer,
  longer runs.
- History copies: the live rows are sorted, and the archived rows follow,
  sorted in runs of their own (by the value).
- An explicit `SECONDARY_LOAD` refuses a column that does not exist and
  JSON, spatial and VECTOR columns. A rebuild after a DDL (for example the
  column was dropped) never fails for this: it loads the copy in primary
  key order and writes a warning to the error log.
- Renaming the column with a change made in place keeps the order and
  [`DUCKDB_TABLES.CLUSTER_BY`](../reference/information-schema.md) shows
  the new name; update the attribute too, or the next load refuses (or,
  for a rebuild, loads in primary key order). Dropping the column clears
  `CLUSTER_BY`.
- Changing only the attribute does not reload the copy: it applies at the
  next load.
- A top-N (`ORDER BY created DESC LIMIT 10`) on a number or a date is
  fast without `cluster_by` when the values are spread over the table:
  DuckDB reads the row groups by their minimum and maximum and stops
  early. Clustering helps it when the LIMIT is large, with an OFFSET, a
  second ORDER BY column or a range filter (about 10x on 30 million
  rows). A top-N on a string column reads every row group, clustered or
  not.
- The sort costs time at the load. Each run is staged in a temporary
  table in memory and committed into the copy being built, so neither
  [`duckdb_tmp_path`](../reference/variables.md#duckdb_tmp_path) nor the
  lake file holds a second copy of the table.
