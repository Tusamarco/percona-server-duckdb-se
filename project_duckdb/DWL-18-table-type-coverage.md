# DWL#18: Table and type coverage

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Load and keep current the tables and column types the plugin refuses
today.

### CURRENT STATE

Refused at SECONDARY_LOAD: tables without a primary key, VECTOR columns,
DECIMAL columns above precision 38. Partial JSON updates in the binary log
make a copy stale.

## Requirements

1. Tables without a primary key: a hidden row identity (for example
   InnoDB's `my_row_id` with `sql_generate_invisible_primary_key`, or a
   generated key in the copy), with changes from the binary log applied
   by full row image.
2. VECTOR columns: loaded as DuckDB arrays; distance functions offloaded
   where exact.
3. DECIMAL columns above 38 digits: stored as text or HUGEINT pairs; which
   operations can be exact.
4. Partial JSON updates (`binlog_row_value_options = PARTIAL_JSON`)
   applied by rebuilding the value, or kept refused with a clearer check.

5. Zero dates (`0000-00-00`), moved forward by Marco on 2027-01-02:
   WooCommerce and other WordPress schemas hold them. Two parts: a zero
   date must not stop the applier, and tables that hold them must load and
   answer as InnoDB does.

## Dependent Tasks

- DWL#3 (load), DWL#4 (applier), DWL#6 (offload).

## High Level Architecture

Requirement 1 is the important one: `sql_generate_invisible_primary_key`
(GIPK, MySQL 8.0.30+) gives such tables a primary key; supporting GIPK
tables first may cover most cases.

## Low Level Design

Requirements 1 to 4: to write when the work starts (design note for
Marco's review first).

### Zero dates (requirement 5)

Design note, agreed by Marco on 2027-01-02 (the three decisions at its
end as proposed).

#### The bug, reproduced

Two loaded tables `z` and `other`; with `sql_mode = ''`, `INSERT INTO z`
of a row whose DATETIME takes its default `0000-00-00`. The applier stops:
`binlog reader stopped: test.z: column d: zero date`. Every copy stops with
it: a FORCED query on `other` is refused (`applier_not_running`), and a
restart reads the same row again. One value in one table stops them all.

#### What InnoDB does with a zero date

`perf/results-2027-01-02-dwl18-zero-dates.txt` (9.7.4, `sql_mode = ''`):

- It is a value, not NULL: lower than every other date, equal to itself,
  counted by COUNT, returned by MIN, one group in GROUP BY. A zero
  TIMESTAMP is the same in every time zone.
- `WHERE c IS NULL` finds it when the column is NOT NULL: MySQL rewrites
  the condition to `c = 0` (`c = 0 OR c IS NULL` in an outer join). In the
  select list `c IS NULL` is 0.
- YEAR, MONTH, DAY, QUARTER, HOUR, EXTRACT, UNIX_TIMESTAMP give 0;
  DAYOFWEEK, DAYOFYEAR, WEEK, TO_DAYS, LAST_DAY, DAYNAME, DATEDIFF,
  TIMESTAMPDIFF and `+ INTERVAL` give NULL; DATE_FORMAT depends on the
  format.

#### How we store it: `-infinity`

The plan of 2026-11 (T4 in the design doc) was NULL plus a hidden flag. We
use DuckDB's own `-infinity` (a DATE and TIMESTAMP value) instead:

| | NULL + flag | `-infinity` |
|---|---|---|
| `<`, `=`, BETWEEN, joins, ORDER BY, GROUP BY, DISTINCT, MIN, COUNT | each one rewritten with the flag | right as they are |
| A place we forget | the row silently counts as NULL | comparisons stay right; a function gives NULL |
| Range filter, 20M rows, 10% zero | 72 ms | 27 ms |
| GROUP BY month, same table | 243 ms | 192 ms |
| Extra column, history copies, files | one more per date column | none |

A real MySQL date never becomes `-infinity`, and year 0 (`0000-01-01`) is
higher, as in MySQL.

What needs work:

- **Results**: `-infinity` goes back to MySQL as the zero date.
- **Comparisons with a zero literal** (`'0000-00-00'`, and the `= 0` of the
  IS NULL rewrite): the literal becomes `-infinity`.
- **Functions**: DuckDB gives NULL for most, which is MySQL's answer for
  one half of the list above and not for the other (0), and `-infinity +
  INTERVAL` stays `-infinity` where MySQL gives NULL. Each function is
  translated with MySQL's answer, or refused (`zero_date_function`) when it
  depends on more (DATE_FORMAT first). The answers are to be measured with
  the default `sql_mode` too: some may depend on it.
- **Export and import**: Parquet keeps `-infinity` (checked with DuckDB);
  other readers may not. `duckdb_export` writes MySQL's text in CSV; for
  Parquet, decision 3.

Only columns that hold a zero date pay for this. The registry keeps, per
date column, whether the copy has ever held one; without it the SQL is the
one we write today. **The race:** a query translated just before the first
zero date arrives, and run just after, would use the old SQL. The applier
sets the mark before it commits the row, and a query checks the marks again
once its DuckDB snapshot is taken: changed, it is refused (LIVE: InnoDB
answers). So no window is left.

#### Dates with a zero part (`2026-05-00`)

Not the same case: they sort between real dates, and DuckDB has no value
for that place. We do not support them, and say so as a consistency rule
(data valid under `NO_ZERO_IN_DATE`):

- Load: refused, naming the column, as today.
- Applier: on a copy without history the table is marked stale and every
  other copy goes on. On a history copy the applier stops, as today: a
  stale copy would miss the archive marks of purges that follow, and rows
  purged meanwhile could be lost. The message names the table, the column
  and the key.

The same rule then covers every row value the copy cannot hold, not only
dates.

#### Steps

| Step | What |
|---|---|
| 18z-1 | The bug: a value the copy cannot hold marks the table stale (no history) instead of stopping every copy; its own commit, MTR |
| 18z-2 | Load, applier, results, comparisons and literals with `-infinity`; the mark and its check; functions on a marked column refused |
| 18z-3 | The functions, one by one against InnoDB, under both kinds of `sql_mode` |
| 18z-4 | Export, import, `duckdb_check_copy`, history requests; manual (rules, types, refusals) |

Tests: every query of the results file above run with OFF and FORCED and
compared; DATE, DATETIME(n) and TIMESTAMP, NULL and NOT NULL columns, a
join, an outer join, a partition of a history copy, a DST time zone, a zero
date arriving while queries run.

#### Decisions (Marco, 2027-01-02)

| # | Question | Decision |
|---|---|---|
| 1 | `-infinity`, or NULL plus a flag | `-infinity` |
| 2 | Dates with a zero part | not supported; the table goes stale, a history copy stops the applier |
| 3 | Parquet export of a zero date | refuse by default with a clear message, an option to write it as NULL |

## Test Plan

- MTR per type: load, applier, offloaded queries compared.
- A table without a primary key with duplicate rows: updates and deletes
  of one duplicate applied exactly.

## Open points

- Whether GIPK is enough for tables without a primary key.
