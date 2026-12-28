# Queries in DuckDB

This page describes how MySQL decides whether a SELECT runs in DuckDB or on
InnoDB, how to steer that decision, and what to expect from a query that
runs in DuckDB: results, errors, warnings, types with special rules, time
zones and reading our own writes. What SQL can be offloaded is listed in
[SQL support](sql-support.md); the reasons a query is refused are in
[Refusal reasons](../reference/refusals.md).

## How MySQL decides

A query runs in DuckDB when all of the following hold. Otherwise it runs on
InnoDB.

- `use_secondary_engine` is `ON` (the default) or `FORCED`.
- With `ON`, the query is worth sending: its optimizer cost is above
  `secondary_engine_cost_threshold` (default 100000; lower it per session to
  offload smaller queries), or MySQL's plan reads a loaded table of at least
  [`duckdb_offload_min_rows`](../reference/variables.md#duckdb_offload_min_rows)
  rows (default 1,000,000) by a full table scan, a full index scan or a
  non-unique index lookup. InnoDB's row estimates for those plans can be far
  too low. Primary key lookups and index ranges stay on InnoDB.
- It is a SELECT and every table it reads has a loaded DuckDB copy. A table
  without a copy anywhere in the query sends it to InnoDB (with `FORCED`,
  the server's error 3889).
- Every construct in it can be translated exactly (see
  [SQL support](sql-support.md)). Anything that cannot be translated with
  InnoDB's exact result is refused, and the query runs on InnoDB.
- It is not inside a multi-statement transaction (`autocommit = 0`, or after
  `BEGIN` / `START TRANSACTION`): MySQL never uses a secondary engine there
  (with `FORCED`, an error with the reason).

The general framework is MySQL's secondary engine mechanism; see
[Secondary engines](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_use_secondary_engine)
in the MySQL manual for `use_secondary_engine` and
`secondary_engine_cost_threshold`. How the plugin translates a query is
described in [Query offload](../architecture/offload.md).

```sql
SET SESSION use_secondary_engine = ON;                  -- default
SET SESSION secondary_engine_cost_threshold = 1000;     -- offload smaller queries
SELECT grp, SUM(amount) FROM g GROUP BY grp;            -- runs in DuckDB
SHOW GLOBAL STATUS LIKE 'duckdb_offload%';              -- queries, refused, last_refusal

SET SESSION use_secondary_engine = FORCED;              -- DuckDB or an error
SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
-- ERROR 3877: the DuckDB secondary engine cannot run this query:
--   unsupported_function:upper
SET SESSION use_secondary_engine = OFF;                 -- always InnoDB
```

### use_secondary_engine

| Value | Behavior |
|---|---|
| `ON` (default) | MySQL plans the query for InnoDB first. If one of the two thresholds below is passed and the plugin can translate the query exactly, it runs in DuckDB; otherwise on InnoDB, silently. |
| `FORCED` | Both thresholds are skipped. The query runs in DuckDB, or fails with an error that gives the reason. |
| `OFF` | Always InnoDB. |

Under [`duckdb_history_scope = FULL`](history.md) a query that reads a
history table never runs on InnoDB, whatever `use_secondary_engine` says
(except `OFF`, which makes it fail): see [History, purge and scope](history.md).

To see whether a query ran in DuckDB, use [EXPLAIN](explain.md) (the plan
says `in secondary engine DUCKDB`), the status variable
[`duckdb_offload_queries`](../reference/status.md#duckdb_offload_queries),
or the session counter `Secondary_engine_execution_count`.

## When MySQL uses DuckDB: changing the thresholds

With `use_secondary_engine = ON` MySQL plans every query for InnoDB first.
It then tries DuckDB when one of these holds:

1. **The estimated cost** of the InnoDB plan is above
   `secondary_engine_cost_threshold` (server variable, default 100000).
2. **The plan reads a loaded table of at least `duckdb_offload_min_rows`
   rows** (plugin variable, default 1,000,000) by a full table scan, a full
   index scan or a non-unique index lookup, whatever the estimated cost.
   InnoDB's estimates for those plans can be far too low.

If one holds and the plugin can translate the query exactly, it runs in
DuckDB. Otherwise it runs on InnoDB.

See the cost MySQL estimated, and why a query stayed on InnoDB:

```sql
SET SESSION use_secondary_engine = OFF;
SELECT grp, COUNT(*) FROM g GROUP BY grp;
SHOW SESSION STATUS LIKE 'Last_query_cost';        -- e.g. 18775.549000

SET SESSION use_secondary_engine = ON, optimizer_trace = 'enabled=on';
SELECT grp, COUNT(*) FROM g GROUP BY grp;
SELECT JSON_EXTRACT(TRACE, '$**.secondary_engine_not_used') FROM information_schema.OPTIMIZER_TRACE;
-- [{"cost": 18775.5, "reason": "The estimated query cost does not exceed
--   secondary_engine_cost_threshold.", "threshold": 100000.0}]
SET SESSION optimizer_trace = 'enabled=off';
```

When rule 2 sends a query to DuckDB, the trace shows a
`duckdb_offload_candidate` object with the reason "scan of a large loaded
table (duckdb_offload_min_rows)", the table and the cost.

Change the thresholds where they should apply:

```sql
-- this session
SET SESSION secondary_engine_cost_threshold = 10000;
SET SESSION duckdb_offload_min_rows = 100000;
-- new sessions from now on / also after a restart
SET GLOBAL secondary_engine_cost_threshold = 10000;
SET PERSIST secondary_engine_cost_threshold = 10000;
SET PERSIST duckdb_offload_min_rows = 100000;
-- one query (optimizer hints)
SELECT /*+ SET_VAR(secondary_engine_cost_threshold = 0) */ grp, COUNT(*) FROM g GROUP BY grp;
SELECT /*+ SET_VAR(duckdb_offload_min_rows = 1000) */ grp, COUNT(*) FROM g GROUP BY grp;
SELECT /*+ SET_VAR(use_secondary_engine = FORCED) */ grp, COUNT(*) FROM g GROUP BY grp;
```

- `secondary_engine_cost_threshold = 0`: every query the plugin can
  translate goes to DuckDB, also small ones (each pays about a millisecond
  of DuckDB setup).
- `duckdb_offload_min_rows = 0` disables rule 2.
- A primary key lookup or a short index range is cheap on InnoDB and
  stays there with the defaults.
- `use_secondary_engine = FORCED` skips both rules: DuckDB, or an error
  with the reason.

The `SET_VAR` hint is described in
[Optimizer hints](https://dev.mysql.com/doc/refman/9.7/en/optimizer-hints.html)
in the MySQL manual.

### SET_VAR on Percona Server and MySQL

Percona Server lets `SET_VAR` set plugin variables, so every session
`duckdb_` variable marked "SET_VAR: Yes" in the
[variable reference](../reference/variables.md) works as a hint there.
MySQL never lets `SET_VAR` set a plugin variable: it would ignore the hint
with warning 3637 and run the statement with the session value, for
example live rows only where the hint asked for
`duckdb_history_scope = FULL`. The plugin does not let that happen: a
`SET_VAR` on a `duckdb_` variable either applies or the statement fails.
On MySQL the guard refuses the statement before it runs (also a `PREPARE`
or a `CREATE PROCEDURE` with such a hint):

```text
ERROR 3877 (HY000): SET_VAR cannot set duckdb_history_scope on this server
(MySQL does not let SET_VAR set plugin variables): the statement would run
with the session value; use SET SESSION duckdb_history_scope = ... before
the statement
```

There, set the variable for the session around the statement:

```sql
SET SESSION duckdb_history_scope = FULL;
SELECT COUNT(*) FROM orders;
SET SESSION duckdb_history_scope = LIVE;
```

The server's own variables (`secondary_engine_cost_threshold`,
`use_secondary_engine`) work as hints on both servers. A misspelled
`duckdb_` name in `SET_VAR` (`duckdb_histroy_scope`) is refused on both
servers, since the server would ignore it as well. On Percona Server so is a
hint the variable refuses when it is applied: a wrong value, or
`duckdb_history_scope = FULL` without the `DUCKDB_HISTORY_READER`
privilege.

!!! note "Below the threshold there is no refusal"
    A query below `secondary_engine_cost_threshold` that does not meet rule
    2 is not even tried in DuckDB. It is not counted in
    [`duckdb_offload_refused`](../reference/status.md#duckdb_offload_refused)
    and leaves no refusal reason.

## Results and errors

The result is the same as on InnoDB: types, NULL order, exact SUM and AVG,
TIMESTAMP in the session time zone, trailing spaces ignored by
`utf8mb4_bin`. One accepted difference: grouping by a `utf8mb4_bin` column
shows one value per group, and when MySQL groups by sorting the value shown
may differ in trailing spaces (`'a'` or `'a '`: MySQL does not define
which).

When DuckDB fails with an error MySQL has too, the client gets MySQL's code
with DuckDB's message:

| Situation | Error |
|---|---|
| A scalar subquery returns more than one row | `ERROR 1242: Subquery returns more than 1 row (DuckDB error: ...)` |
| KILL QUERY | `ERROR 1317: Query execution was interrupted (DuckDB error: ...)` |
| `max_execution_time` reached | `ERROR 3024` |
| Any other DuckDB error during execution | `ERROR 3877: DuckDB error: ...` |

KILL QUERY and `max_execution_time` stop the DuckDB query within about a
second.

A DuckDB error while the query starts (out of memory, a full temporary disk)
is a refusal: with `use_secondary_engine = ON` InnoDB answers the query;
with `FORCED`, and in FULL scope, the statement fails with the reason.
DuckDB runs the heavy parts of a query (joins, aggregates, sorts) before the
first rows, so this covers the usual cases; an error after rows were sent
still reaches the client. See
[out_of_memory](../reference/refusals.md#execution-and-resources) and
[Resources](../config/resources.md).

After `RENAME TABLE` the copy follows once the applier has read the RENAME
(usually within a second; the session that ran it waits for that, see
[DDL](ddl.md)). A query of another session in between runs on InnoDB (with
`FORCED`: "Table has not been loaded").

## Prepared statements, stored procedures, user variables

Queries with prepared statement parameters (`PREPARE ... ?` / `EXECUTE
... USING`, and the server-side prepared statements of connectors: JDBC
`useServerPrepStmts=true`, PDO without emulation), with stored procedure
parameters and variables, and with user variables (`@x`) run in DuckDB:
their current value is used as a constant at every execution. A query that
assigns a user variable (`SELECT @x := col ...`) runs on InnoDB.

## MySQL's warnings from queries run in DuckDB

Where MySQL computes a value with a warning (for example DATE_ADD beyond
year 9999: NULL and warning 1441 "Datetime function: datetime field
overflow"), the query run in DuckDB raises it too:

- the functions the plugin registers in DuckDB record the warning for each
  row, under the DuckDB connection running the statement
  (`mysql_warning()`);
- when the statement ends, the plugin pushes them to the session with
  MySQL's codes and texts: `SHOW WARNINGS` and `@@warning_count` behave as on
  InnoDB (up to `max_error_count` kept, the rest counted);
- the error log gets one Note line per such statement (the event, not each
  warning), shown with `log_error_verbosity = 3`: `connection N: a statement
  run in DuckDB raised K warnings, as MySQL would (first: ...)`.

Differences from InnoDB:

- with several warnings their order can differ from InnoDB's (DuckDB reads
  rows in parallel);
- beyond `max_error_count` the warnings kept can be other rows' (the total
  is the same);
- DuckDB raises a warning once per row, MySQL each time its plan evaluates
  the expression (twice per row for an expression in GROUP BY: measured 600
  warnings on InnoDB and 300 from DuckDB for 300 rows).

Functions that raise MySQL's warnings this way include STR_TO_DATE (1411,
1292), GROUP_CONCAT (1260) and date arithmetic beyond year 9999 (1441); see
[SQL support](sql-support.md).

## DECIMAL results above 38 digits

MySQL declares DECIMAL results up to 65 digits (an aggregate adds about 22
digits, a division more); DuckDB computes up to 38. The plugin computes such
results as `DECIMAL(38, scale)`: exact while the values fit, which is every
realistic case (the integer part can have 38 - scale digits). Statements
where a value could exceed 38 digits (declared above 38, or an exact
division whose scaled dividend could) run in DuckDB first, during
optimization; the result is kept and sent.
[`duckdb_decimal_overflow`](../reference/variables.md#duckdb_decimal_overflow)
decides what an overflow does:

| Value | When a value does not fit |
|---|---|
| `FALLBACK` (default) | The query runs on InnoDB: results are always identical (with `FORCED`: an error with the reason). |
| `ROUND` | The query runs again in DuckDB with fewer decimals, and a warning says how many were kept (`DECIMAL results rounded to 3 decimals ...`). Helps when the overflow comes from the scale (exact division); when DuckDB's own arithmetic overflows (a SUM above 38 digits) it behaves as `FALLBACK`. |
| `ERROR` | No first run: the statement streams as usual and fails with DuckDB's error, also with `ON`. |

```sql
SET SESSION duckdb_decimal_overflow = ROUND;
SELECT /*+ SET_VAR(duckdb_decimal_overflow = FALLBACK) */ SUM(amount) / 3 FROM orders;
```

The status variable
[`duckdb_offload_decimal_reruns`](../reference/status.md#duckdb_offload_decimal_reruns)
counts the runs again with fewer decimals.

## YEAR, BIT, TIME, ENUM and SET in queries

They are offloaded with MySQL's results; what is not translated is refused
(InnoDB with `ON`, an error with `FORCED`):

| Type | Offloaded | Refused |
|---|---|---|
| YEAR | Comparisons (constants as MySQL reads them: `y = 5` is 2005, `y = '0'` 2000, `y = 0` 0000), GROUP BY, ORDER BY, MIN / MAX; arithmetic on a YEAR column and on YEAR() (`y + 1`, `YEAR(d) - YEAR(e)`, `/`, `DIV`, `%`, unary minus; subtraction below 0, see below); CAST to SIGNED, UNSIGNED, DECIMAL, DOUBLE, CHAR and CONCAT; a YEAR column of a set operation. A YEAR column is shown `0000` (also as text: `CAST(y AS CHAR)`, `CONCAT(y, '')`), an expression such as `MAX(y)` or `YEAR(d)` as `0`, as MySQL does. | String contexts (`LIKE`, `IF(..., y, 'x')`), `CAST(... AS YEAR)` |
| BIT | Comparisons with numbers and `b'..'` / `0x..` literals, `b + 0`, MIN / MAX (sent as bytes), GROUP BY, ORDER BY | `b64 + 1` (may pass 2^64-1), `b + 0.5`, `HEX(b)`, `BIN(b)`, string contexts |
| TIME | Comparisons with TIME columns and constants (`'12:30:45'`, `123045`, `'1 02:00:00'`, `12.5` converted to TIME as MySQL does), BETWEEN, IN, GROUP BY, ORDER BY, MIN / MAX, COUNT(DISTINCT); negative values and more than 24 hours | SUM / AVG and `t + 0` (MySQL uses the number HHMMSS), comparison with DATETIME, `HOUR()` and other functions, TIME expressions in the result (`IFNULL(t, ...)`) |
| ENUM, SET | String comparisons with the column collation (`e = 'MEDIUM'` on `_ci`), IN, BETWEEN, LIKE (every collation), MIN / MAX (by string, as MySQL), GROUP BY, COUNT(DISTINCT); `ORDER BY e` sorts by the element position (also for a column of a derived table or CTE); `e = 2`, `e + 0`, `s * 2` use the index / bitmask; simple CASE (`CASE e WHEN 'industry' THEN ...` compares the text under the collation, `CASE e WHEN 3 THEN ...` the index) | SUM, `FIND_IN_SET`, `CONCAT`, ORDER BY an ENUM computed by an expression in a derived table (`MIN(e)`), the existing collation rules (DISTINCT on `_ci` and PAD SPACE), a simple CASE mixing string and number WHEN values, an ENUM / SET as a CASE result |

### Unsigned arithmetic

Unsigned addition and multiplication (`+`, `*`) are offloaded only when they
cannot leave 0..2^64-1 (unsigned columns and non-negative constants whose
largest values keep the result within 64 bits); otherwise MySQL may raise
error 1690 on rows DuckDB evaluates differently, so the query is refused
(`arithmetic_on_unsigned`).

Unsigned subtraction (an operand unsigned: an unsigned column, YEAR,
YEAR()) runs in DuckDB with a range check. MySQL raises error 1690 when the
result is below 0, on the rows it evaluates; DuckDB may evaluate other rows
(filters in another order). On a row out of range DuckDB stops:

- with `use_secondary_engine = ON` the statement runs on InnoDB, which
  answers as MySQL does (the error, or the rows if MySQL never reaches that
  row);
- with `FORCED` it is a refusal (`unsigned_out_of_range`);
- a statement that can only run in DuckDB (FULL scope on a history table)
  fails with error 1690 and MySQL's text of the expression.

The checked statement runs to the end before its first row is sent, as for
the grouped spelling check (see
[SQL support](sql-support.md#grouped-strings-and-duckdb_grouped_spelling)).

## TIMESTAMP columns and time zones

A TIMESTAMP is stored in UTC, in InnoDB and in the copy. Date functions
(`DATE(ts)`, `HOUR(ts)`, `DATE_FORMAT(ts, ...)`, `TIMESTAMPDIFF`,
`DATE_ADD`, `CAST(ts AS DATE)`, `GROUP BY DATE(ts)`) read it in the session
time zone, as MySQL does:

- **UTC and fixed offsets** (`'+05:30'`, `SYSTEM` on a UTC system zone): the
  offset is added in DuckDB.
- **Named zones and a SYSTEM zone with daylight saving** (`'Europe/Rome'`,
  `CET`): MySQL's own conversion runs in DuckDB (`mysql_local_time()`, the
  zone's `gmt_sec_to_TIME()`), so the result follows the zone tables loaded
  into MySQL (`mysql_tzinfo_to_sql`), transitions and leap seconds included,
  not DuckDB's own time zone data. This is about 10 to 15% slower than a
  fixed offset (1.4 million rows, `GROUP BY DATE(ts), HOUR(ts)`: 0.09 s
  against 0.08 s; InnoDB 1.37 s, release build).

`TIMESTAMPDIFF` across a change of the clocks counts wall-clock time, as
MySQL does. A TIMESTAMP constant that falls in the gap of a clock change in
the session time zone is refused (`timestamp_literal_in_dst_gap`).

See [Time zone support](https://dev.mysql.com/doc/refman/9.7/en/time-zone-support.html)
in the MySQL manual for loading the zone tables.

## Read your own writes

With [`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied)
`= ON` (the default), a query waits until the binlog applier has applied
this connection's last commit, at most
[`duckdb_offload_wait_timeout_ms`](../reference/variables.md#duckdb_offload_wait_timeout_ms)
(5000 by default); after that it runs on InnoDB (refusal `applier_behind`;
with `FORCED`, an error). The status variables
[`duckdb_offload_waits`](../reference/status.md#duckdb_offload_waits) and
[`duckdb_offload_wait_timeouts`](../reference/status.md#duckdb_offload_wait_timeouts)
count the waits and the timeouts.

- A connection's first query in DuckDB waits for the end of the binary log
  at that moment, so it also sees what the connection wrote before the
  plugin first saw it.
- A statement that can only run in DuckDB (a history table under FULL
  scope) waits without a limit; KILL QUERY and `max_execution_time` stop
  it.
- While it waits, the session shows the stage
  `stage/duckdb/waiting for applier` (see
  [Performance Schema stages](../reference/stages.md)).
- With `OFF` a query may not see a commit made less than about a second
  earlier.

```sql
INSERT INTO orders (id, amount) VALUES (1001, 25.00);
SELECT SUM(amount) FROM orders;      -- waits for the INSERT, then runs in DuckDB
SELECT /*+ SET_VAR(duckdb_offload_wait_applied = OFF) */ SUM(amount) FROM orders;
```

Each offloaded statement reads the last applied state, which includes every
commit of the session. Queries inside a multi-statement transaction never
run in DuckDB, so a session never reads its own uncommitted rows there.

## Live data or full history

On history tables, what a query in DuckDB sees depends on
[`duckdb_history_scope`](../reference/variables.md#duckdb_history_scope):
`LIVE` (the default, the rows InnoDB has) or `FULL` (also the archived
rows, which needs the
[`DUCKDB_HISTORY_READER`](../reference/privileges.md#duckdb_history_reader)
privilege). The rules are in [History, purge and scope](history.md).
