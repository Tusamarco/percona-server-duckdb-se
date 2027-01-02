# SQL support

This page lists what an offloaded query can contain and what is refused. It
starts with summary tables, construct by construct, then describes the
constructs with rules of their own: collations, grouped strings, LIKE,
string expressions, DISTINCT and set operations, INSTR / LOCATE, window
functions, date functions, aggregates, ROLLUP and GROUP_CONCAT.

Only reads are offloaded: writes, DDL and transactions stay on InnoDB by
design. Anything not covered is not an error: with `use_secondary_engine =
ON` the query runs on InnoDB, and with `FORCED` it fails with the reason
(the reason codes are listed in [Refusal reasons](../reference/refusals.md)).
The rule for every item is the same: **a query is offloaded only when the
result is exactly InnoDB's.** How a query is chosen for DuckDB is described
in [Queries in DuckDB](queries.md).

The TPC-H benchmark runs all of its 22 queries in DuckDB.

## Summary

Status values: **Supported**; **Partial** (what is missing is in the
notes); **Not supported** (the query runs on InnoDB); **Not applicable**
(not part of MySQL, or not a read).

### Query structure

| Construct | Status | Notes |
|---|---|---|
| SELECT, FROM, WHERE, GROUP BY, HAVING, ORDER BY, LIMIT / OFFSET | Supported | LIMIT and OFFSET must be constants or parameters. |
| DISTINCT, COUNT(DISTINCT) | Supported | On `_ci` and PAD SPACE strings, compared on the collation keys (see [DISTINCT and set operations](#distinct-and-set-operations-on-any-collation)). |
| Inner, CROSS, LEFT, RIGHT joins | Supported | |
| NATURAL and USING joins | Supported | MySQL resolves them into equalities. |
| FULL OUTER JOIN | Not applicable | Not in MySQL. |
| Derived tables, views, non-recursive CTEs (`WITH`) | Supported | |
| LATERAL derived tables | Not supported | |
| Recursive CTEs | Not supported | |
| UNION, INTERSECT, EXCEPT (DISTINCT and ALL, nested, with ORDER BY / LIMIT) | Supported | The columns of a set operation must not mix kinds (a number with a string, TIMESTAMP with DATETIME). On `_ci` and PAD SPACE strings the rows compare on the collation keys. |
| Subqueries: scalar, IN, NOT IN, EXISTS, NOT EXISTS, ANY / ALL, correlated or not | Partial | IN, NOT IN (with NULLs), EXISTS, NOT EXISTS, scalar subqueries in any clause, ANY / ALL. Refused: an IN subquery whose two sides have different collations (the same collation, `_bin` or `_ci`, is offloaded); a correlated scalar subquery without an aggregate. |
| EXISTS / IN / NOT EXISTS inside OR | Supported | |
| Row value constructors: `(a, b) IN (...)`, `(a, b) = (...)` | Not supported | |
| Prepared statement parameters, stored program variables and parameters, user variables (`@x`) | Supported | Their value is used as a constant at every execution. A statement that assigns a user variable (`@x := ...`) is refused. |
| GROUP BY ... WITH ROLLUP, ROLLUP(), CUBE(), GROUPING SETS, GROUPING() | Supported | See [WITH ROLLUP, CUBE, GROUPING SETS](#with-rollup-cube-grouping-sets-and-grouping). |
| Window functions | Supported | ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE, LEAD, LAG, FIRST_VALUE, LAST_VALUE, NTH_VALUE, aggregates over a window, ROWS and RANGE frames. See [Window functions](#window-functions). |
| A column that depends on the GROUP BY columns, shown without an aggregate (`GROUP BY w_id` showing `w_ytd`) | Supported | Under `ONLY_FULL_GROUP_BY` (the default). Without that mode MySQL also accepts columns that do not depend on the GROUP BY columns, and shows the value of a row its plan chooses: refused (`ungrouped_column`), or with [`duckdb_offload_ungrouped_columns`](../reference/variables.md#duckdb_offload_ungrouped_columns) `= ANY_VALUE` offloaded with the value of the row with the smallest primary key (a column of a derived table: the first row DuckDB meets, NULL included; maybe not InnoDB's; with ORDER BY on it and LIMIT, the rows returned can differ). The same for a column beside aggregates in a query without GROUP BY (one group). |
| A grouped string shown in a join; GROUP BY a string expression | Supported | Follows [`duckdb_grouped_spelling`](#grouped-strings-and-duckdb_grouped_spelling). |
| SQL_CALC_FOUND_ROWS | Not supported | |
| TABLESAMPLE | Not supported | |
| VALUES and TABLE statements, JSON_TABLE | Not supported | Table functions are refused. |
| Statements other than SELECT | Not applicable | INSERT ... SELECT, CREATE ... SELECT, UPDATE and DELETE run on InnoDB. |

### Predicates

| Construct | Status | Notes |
|---|---|---|
| `=`, `<>`, `<`, `<=`, `>`, `>=`; BETWEEN; IN (list); IS [NOT] NULL; AND, OR, NOT | Supported | Every collation. The values of an IN list must be constants. |
| IS [NOT] TRUE / FALSE / UNKNOWN | Supported | |
| NULL-safe equality `<=>` | Not supported | |
| LIKE, NOT LIKE, ESCAPE | Supported | Every collation; see [LIKE](#like-on-any-collation). Patterns with more than 256 `%` are refused. |
| REGEXP, RLIKE | Not supported | SIMILAR TO is not in MySQL. |
| A string compared with a number | Not supported | MySQL converts both to DOUBLE. |

### Expressions and functions

| Construct | Status | Notes |
|---|---|---|
| `+`, `-`, `*` on signed numbers, `/` on DOUBLE, exact division of integers and DECIMAL, DIV, MOD, unary minus | Supported | Exact division as MySQL, with `div_precision_increment`. |
| Unsigned arithmetic | Supported | `+` and `*` only when they cannot overflow; subtraction checked in DuckDB. See [Queries in DuckDB](queries.md#unsigned-arithmetic). |
| DECIMAL results declared above 38 digits | Supported | Computed as DECIMAL(38, scale); see [`duckdb_decimal_overflow`](queries.md#decimal-results-above-38-digits). |
| CASE, IF, IFNULL, COALESCE, NULLIF | Supported | Simple CASE on an ENUM / SET column compares the text under the collation, or the index with integer WHEN values. Refused: mixed WHEN types, an ENUM / SET as a CASE result. |
| CAST, CONVERT | Partial | See [CAST and CONVERT](#cast-and-convert). |
| Numeric functions | Partial | ABS, ROUND (a DOUBLE with MySQL's half-to-even rounding), FLOOR, CEILING, SIGN, TRUNCATE (exact numbers), SQRT, LN, LOG, LOG2, LOG10, GREATEST / LEAST of numbers. Refused: EXP, POW (overflow errors differ), RAND. |
| String functions | Partial | CHAR_LENGTH, LENGTH (UTF-8 character sets and ascii), SUBSTRING, LEFT, RIGHT, CONCAT, CONCAT_WS, TRIM (spaces or one character), REPLACE, REVERSE, LPAD, RPAD, INSTR, LOCATE, POSITION, `x COLLATE c`. Refused: UPPER, LOWER (case mapping differs), ASCII. Not reviewed (refused): REGEXP functions, SOUNDEX, FORMAT and the other string functions. |
| Date parts: YEAR, MONTH, DAYOFMONTH, DAYOFYEAR, QUARTER, DAYOFWEEK, WEEKDAY, HOUR, MINUTE, SECOND, DATE | Supported | Of DATE, DATETIME and TIMESTAMP values. |
| EXTRACT(unit FROM ...) | Supported | Every unit except WEEK (it depends on `default_week_format`). |
| Date arithmetic | Supported | `d +/- INTERVAL`, DATE_ADD, DATE_SUB, ADDDATE, SUBDATE, TIMESTAMPADD, DATEDIFF, TO_DAYS, LAST_DAY, DAYNAME, MONTHNAME (English names), TIMESTAMPDIFF. See [TIMESTAMPDIFF](#timestampdiff) and [Intervals](#intervals-of-any-unit). |
| NOW() / CURRENT_TIMESTAMP, CURDATE() / CURRENT_DATE, CURTIME(), UTC_TIMESTAMP, UTC_DATE, UTC_TIME, UNIX_TIMESTAMP() | Supported | The value MySQL fixed at the start of the statement, so `SET TIMESTAMP` and the session time zone apply. A DATE column compared with NOW() compares as DATETIME, as in MySQL. SYSDATE() is refused (it changes during the statement). |
| DATE_FORMAT | Partial | English names (`lc_time_names = en_US`). Refused: the week codes `%U %u %V %v %X %x`, comparisons of the result with constants. GROUP BY and DISTINCT on any translated format; ORDER BY on fixed-width numeric formats (`'%Y-%m-%d'`, `'%Y-%m'`). |
| STR_TO_DATE | Supported | MySQL's own parser, every format code, MySQL's warnings. See [STR_TO_DATE](#str_to_date). |
| Date functions on TIMESTAMP columns | Supported | In the session time zone, any zone. See [TIMESTAMP columns and time zones](queries.md#timestamp-columns-and-time-zones). |
| Bit operators (`&`, `|`, `^`, `~`, `<<`, `>>`) | Not supported | |
| JSON functions | Not supported | |

### Aggregates

| Construct | Status | Notes |
|---|---|---|
| COUNT, SUM, AVG, MIN, MAX, also with DISTINCT | Supported | Exact SUM and AVG of integers and DECIMAL. SUM and AVG of FLOAT and DOUBLE follow [`duckdb_offload_float_aggregates`](../reference/variables.md#duckdb_offload_float_aggregates): the last digits can differ (DuckDB adds in parallel, in no fixed order). |
| STD, STDDEV, STDDEV_POP, STDDEV_SAMP, VARIANCE, VAR_POP, VAR_SAMP | Supported | See [BIT_AND, BIT_OR, BIT_XOR, STD and VARIANCE](#bit_and-bit_or-bit_xor-std-and-variance). |
| BIT_AND, BIT_OR, BIT_XOR | Supported | 64 bits as MySQL. DOUBLE and string arguments are refused. |
| GROUP_CONCAT | Supported | See [GROUP_CONCAT](#group_concat). |
| JSON_ARRAYAGG, JSON_OBJECTAGG | Not supported | |
| FILTER (WHERE ...), ordered-set aggregates | Not applicable | Not in MySQL. |

### Data types

| Type | Status | Notes |
|---|---|---|
| Integers (signed and unsigned), DECIMAL up to 38 digits, FLOAT, DOUBLE | Supported | |
| CHAR, VARCHAR, TEXT, BINARY, VARBINARY, BLOB, every character set and collation | Supported | Non-binary collations compare through hidden weight columns. |
| DATE, DATETIME, TIMESTAMP, YEAR, TIME | Supported | YEAR and TIME have rules of their own: see [Queries in DuckDB](queries.md#year-bit-time-enum-and-set-in-queries). |
| BIT, ENUM, SET | Supported | Rules in [Queries in DuckDB](queries.md#year-bit-time-enum-and-set-in-queries). |
| DECIMAL above 38 digits | Not supported | A table with such a column cannot be loaded. |
| JSON, spatial types | Partial | Loadable: the column can be selected, tested with IS NULL and counted. JSON and spatial functions, comparisons, GROUP BY, ORDER BY, DISTINCT and windows on them are refused. |
| VECTOR | Not supported | A table with such a column cannot be loaded. |

### Tables and consistency

| Item | Status | Notes |
|---|---|---|
| Tables with a primary key | Supported | |
| Tables without a primary key | Not supported | They cannot be loaded. |
| Tables with foreign keys | Supported | Also with cascading keys while `innodb_native_foreign_keys = OFF` (the default); with ON a cascading child is refused at load. |
| Partitioned tables | Supported | `DROP` / `TRUNCATE PARTITION` in a transaction tagged `duckdb_avoid_purge` archive the rows on history tables ([Archiving partitions](history.md#archiving-partitions)); `EXCHANGE PARTITION` is refused by the server. |
| Read your own writes | Supported | [`duckdb_offload_wait_applied`](queries.md#read-your-own-writes). |
| Queries in multi-statement transactions | Not applicable | MySQL never uses a secondary engine there; InnoDB answers. |
| Isolation | Supported | Each offloaded statement reads the last applied state, which includes every commit of the session. |

## Strings and collations

String comparisons, joins, GROUP BY, ORDER BY, COUNT(DISTINCT) and MIN /
MAX follow the column's collation for every collation: binary collations
(`_bin`) directly, the others (`_ci`, `_as_cs`, `general_ci`, latin1 ...)
through the hidden weight columns of the copy, which hold MySQL's sort key.
Trailing spaces are ignored under PAD SPACE collations, as in MySQL. The
mechanism is described in
[Collations and MySQL functions](../architecture/collations.md).

Not offloaded on non-`_bin` strings: IN subqueries mixing two collations,
and UPPER / LOWER (not translated). A copy loaded before weight columns
existed refuses such comparisons (`collation:<column> (... copy without
weights: reload it)`): reload it.

### Grouped strings and duckdb_grouped_spelling

Under a `_ci` or PAD SPACE collation a group can hold values that are equal
under the collation but spelled differently (`'Done'`, `'done'`, `'done '`).
MySQL shows the first one it meets, which depends on its join order. This
matters for a grouped string column shown in a join, a grouped string
expression, a column that depends on the GROUP BY columns, and MIN / MAX of
such strings in a join or over a window.
[`duckdb_grouped_spelling`](../reference/variables.md#duckdb_grouped_spelling)
decides:

| Value | Behavior |
|---|---|
| `ANY` (default) | Offloaded; one of the spellings is shown (the same value for the collation, maybe not byte for byte InnoDB's). |
| `STRICT` | Offloaded only when each group of the result holds a single stored value, checked in the query (the statement runs first, before its first row is sent); otherwise InnoDB answers (`grouped_string_value_in_join`). Under FULL scope the query fails instead. |

Always exact, in both modes: the table's primary key in GROUP BY (`GROUP BY
s.id, s.name`), a CHAR column under a binary collation (its equal values are
identical), MIN / MAX on one table (the tie is broken on the primary key, as
InnoDB's scan meets the rows). SELECT DISTINCT of `utf8mb4_bin` /
`utf8mb3_bin` (PAD SPACE) columns runs on the padded key.

## LIKE on any collation

LIKE and NOT LIKE run in DuckDB under every collation with exactly MySQL's
result (the [tutorial](../tutorial.md) walks through an example):

- **Binary collations** (`utf8mb4_bin`, `utf8mb4_0900_bin`, `latin1_bin`,
  `ascii_bin` ...): DuckDB's own LIKE, which matches character for character
  there as MySQL does.
- **Every other collation** (`utf8mb4_0900_ai_ci`, `_as_cs`,
  `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci`,
  `cp1251_general_ci` ...): the plugin registers a function in DuckDB,
  `mysql_like()`, that calls the collation's own LIKE code (the `wildcmp` of
  MySQL's character set library) on each value. The rules are therefore
  MySQL's, including the ones that surprise:
    - LIKE compares **character by character**: under `utf8mb4_0900_ai_ci`
      `'a' LIKE 'á'` and `'A' LIKE 'a'` are true, but `'ß' LIKE 'ss'` is
      false although `'ß' = 'ss'` is true (`ß` is one character, `ss` two;
      `'ß' LIKE '_'` is true);
    - trailing spaces count: `'a ' LIKE 'a'` is false, also under PAD SPACE
      collations where `'a ' = 'a'`;
    - the escape is `\` (none under `NO_BACKSLASH_ESCAPES`), or the ESCAPE
      character, which may be any character (`ESCAPE 'é'`);
    - the LIKE's collation decides, not the column's: `name LIKE 'José%'
      COLLATE utf8mb4_0900_as_cs` is accent- and case-sensitive on a `_ci`
      column, and `bin_col LIKE 'jose%' COLLATE utf8mb4_0900_ai_ci` is
      case-insensitive on a binary column.

To check what DuckDB runs, use `EXPLAIN FORMAT=TREE` (with `FORCED`, or a
query that goes to DuckDB), then `SHOW WARNINGS` (see [EXPLAIN](explain.md)).
The note `DuckDB SQL` shows `mysql_like(<column>, '<pattern bytes>'::BLOB,
<escape>, <collation>)`: the pattern in the collation's character set, the
escape as a number (92 is `\`), and the collation number (`SELECT
COLLATION_NAME FROM information_schema.COLLATIONS WHERE ID = 255` gives
`utf8mb4_0900_ai_ci`).

Stays on InnoDB (with `FORCED`, an error with the reason):

| Reason | When |
|---|---|
| `like_pattern_not_constant` | The pattern is a column or an expression of the row (`name LIKE city`). |
| `like_pattern_wildcards` | The pattern has more than 256 `%`: MySQL's LIKE recurses once per `%`, and its stack check does not run in DuckDB's threads, so the depth is bounded. |
| `like_on_binary_string` | The value is a binary string (`VARBINARY`, `BLOB`). |
| `like_padded_char` | A CHAR column while `sql_mode` has `PAD_CHAR_TO_FULL_LENGTH` (deprecated). |
| `like_pattern_charset` | The pattern has characters the collation's character set cannot hold. |
| `like_argument` | LIKE on a constant or on a value that is not a string. |

Cost: the function is called once per row and DuckDB cannot use it to skip
data, but it runs on DuckDB's threads over columnar data. Measured on 10
million rows under `utf8mb4_0900_ai_ci` (release build): 0.18 to 0.58 s in
DuckDB against 2.0 to 3.9 s on InnoDB, results identical. Other conditions
of the same WHERE still prune data as usual.

## String expressions on any collation

A column under a non-binary collation compares, groups and sorts in DuckDB
through its hidden weight column. A string **expression** has no stored
weight; the plugin registers a second function in DuckDB, `mysql_weight()`,
which computes MySQL's weight of each value with the collation's own code
(`strnxfrm`, the same bytes a weight column holds). So these run in DuckDB
with InnoDB's result:

- comparisons with constants or columns, IN (list), BETWEEN:
  `SUBSTRING(name, 1, 3) = 'abc'`, `LEFT(a.name, 2) = b.code`;
- ORDER BY an expression, MIN / MAX of an expression (one table: ties
  between equal values are broken by the primary key, as InnoDB's scan meets
  them);
- GROUP BY an expression; the grouped value shown follows
  [`duckdb_grouped_spelling`](#grouped-strings-and-duckdb_grouped_spelling);
- simple CASE (`CASE city WHEN 'malaga' THEN ...`), compared as `=`;
- `x IN (SELECT y ...)` and NOT IN, with x and y under the same collation
  (NULLs as MySQL).

The expression itself must be one the plugin translates (SUBSTRING, LEFT,
RIGHT, CONCAT, CONCAT_WS, TRIM, REPLACE, REVERSE, LPAD, RPAD ...; not UPPER
/ LOWER). In the DuckDB SQL (`EXPLAIN`, then `SHOW WARNINGS`) it appears as
`mysql_weight(<expression>, <collation number>)`, compared with the
constant's weight, which MySQL computes when the query is planned.

Stays on InnoDB (with `FORCED`, an error with the reason):

| Reason | When |
|---|---|
| `grouped_string_value_in_join` | With `duckdb_grouped_spelling = STRICT`: a grouped value shown (a column in a join, or an expression) whose group holds several spellings equal under the collation (`'Mál'`, `'Mal'`, `'MÁL'`). |
| `in_subquery_collation` | `x IN (SELECT y ...)` with x and y under different collations. |
| `weight_expression_charset` | An expression compared under a collation of another character set that cannot hold every character (not utf8mb4). |
| `padded_min_max_in_join` | With `duckdb_grouped_spelling = STRICT`: MIN / MAX of a `_ci` or PAD SPACE string in a join (which equal value comes first depends on the join order). |

Cost: computing the weight row by row costs more than reading a stored
weight column, but stays well ahead of InnoDB. Measured on 10 million rows
under `utf8mb4_0900_ai_ci` (release build): 0.43 to 0.68 s in DuckDB against
2.3 to 5.5 s on InnoDB for comparisons, IN, GROUP BY, ORDER BY and MIN / MAX
of expressions, against 0.085 s for a plain column compared through its
stored weight. Results identical.

## DISTINCT and set operations on any collation

`SELECT DISTINCT` and UNION, INTERSECT, EXCEPT compare rows; a `_ci` or PAD
SPACE string compares by its collation (`'Rome' = 'ROME'`, `'a' = 'a '`
under PAD SPACE). They run in DuckDB on the collation keys of the columns
(the weight columns, `mysql_weight()`, the PAD SPACE key), with MySQL's
results:

- `SELECT DISTINCT`, also after GROUP BY, HAVING and aggregates, with ORDER
  BY and LIMIT: DuckDB's `DISTINCT ON` the keys of the select list;
- UNION DISTINCT and UNION ALL in any mix: the rows chained, then one row
  per key up to the last DISTINCT, as MySQL evaluates them;
- INTERSECT and EXCEPT, DISTINCT and ALL, chains of several: the left rows
  with (without) a right row of the same keys, NULLs matching NULLs; the ALL
  forms keep the multiplicities (the smaller of the two counts, the
  difference); the values come from the left query, as in MySQL;
- the spelling a group shows follows `duckdb_grouped_spelling`: `ANY` (the
  default) one of the group's; with `STRICT` the query runs on InnoDB when a
  group holds several spellings (`grouped_string_value_in_join`).

In the DuckDB SQL (`EXPLAIN`, then `SHOW WARNINGS`) a DISTINCT appears as
`SELECT DISTINCT ON (t0."__w_name") ...`, an INTERSECT ALL as a
`row_number() OVER (PARTITION BY ...)` filtered against a count of the right
rows with `IS NOT DISTINCT FROM`.

The columns of a set operation must not mix kinds: a number with a string,
or TIMESTAMP with DATETIME, is refused (`set_operation_mixed_types`), because
MySQL's conversions differ.

## INSTR, LOCATE, POSITION on any collation

INSTR, LOCATE (also with its start position) and POSITION run in DuckDB
under every collation with MySQL's result: on a binary collation DuckDB's
`instr`, otherwise a third function the plugin registers, `mysql_locate()`,
which runs MySQL's own search (the collation's `strstr`, as MySQL's LOCATE
does). The position counts characters (`INSTR('Straße 5, Köln', 'koln')` is
11: `ß` is one character, `ö` matches `o` under `_ai_ci`); a start position
of 0, a negative one or one beyond the end gives 0, an empty needle gives the
start position, NULL gives NULL.

Stays on InnoDB:

| Reason | When |
|---|---|
| `integer_argument:locate` | A start position that is not an integer: MySQL rounds it, and DuckDB might not round the same way. |
| `locate_charset` | A column or expression whose character set the collation's cannot hold. |

### COLLATE

`x COLLATE c` is translated: the text of `x`, with `c` for what compares it
(`name COLLATE utf8mb4_0900_as_cs = 'José'` is compared on MySQL's weights
under `utf8mb4_0900_as_cs`).

## Window functions

Window functions run in DuckDB, each printed with its window inline from
the window MySQL resolved, so named windows (`OVER w`) and inheritance
(`OVER (w ORDER BY ...)`) need nothing more. They work over a GROUP BY
result (`RANK() OVER (ORDER BY SUM(amount) DESC)`), in ORDER BY, and in a
derived table filtered outside (`WHERE rn = 1`). Window functions over a
derived table's or CTE's columns, computed ones included (`LAG(tot) OVER
(...) FROM (SELECT ..., SUM(x) AS tot ...) t`), work too.

The window's keys:

- **PARTITION BY**: the collation key of each item (the weight column,
  MySQL's weight computed in DuckDB, the PAD SPACE key), so `'Paris'`,
  `'paris'` and `'Paris  '` are one partition under a `_ci` PAD SPACE
  collation;
- **ORDER BY**: the sort key (weights for `_ci`, ENUM / SET by index), with
  MySQL's NULL placement written out (`NULLS FIRST` ascending, `NULLS LAST`
  descending). Peers (the rows RANK, DENSE_RANK, PERCENT_RANK and CUME_DIST
  count as equal) are the rows equal under the collation.

A JSON or spatial column in a window's PARTITION BY or ORDER BY is refused
(`json_or_geometry_in_window`). JSON_ARRAYAGG and JSON_OBJECTAGG over a
window are not supported.

### Ranking functions

ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST and NTILE(n). A frame
clause on a ranking function is ignored, by MySQL and DuckDB alike. NTILE
takes a positive integer constant or parameter, as MySQL requires
(otherwise `ntile_argument`).

!!! note "Ties"
    ROW_NUMBER and NTILE number the rows that tie in the window's ORDER BY
    in an order SQL leaves undefined; MySQL and DuckDB may differ there, as
    two runs of either may. End the window's ORDER BY with a unique column
    when the numbers must be repeatable.

### Aggregates over a window

COUNT, SUM, AVG, MIN and MAX over a window are translated as without one,
each aggregate call followed by the window: SUM of integers and DECIMAL is
exact, AVG of integers and DECIMAL uses MySQL's exact division (`sum(x) OVER
w` divided by `count(x) OVER w`), FLOAT / DOUBLE follow
`duckdb_offload_float_aggregates` as for GROUP BY. BIT_AND / BIT_OR /
BIT_XOR and STD / VARIANCE work over a window too.

- The frame is printed as MySQL resolved it: ROWS or RANGE, UNBOUNDED
  PRECEDING / FOLLOWING, CURRENT ROW, `n PRECEDING / FOLLOWING` with a
  constant or a parameter (`ROWS BETWEEN ? PRECEDING AND CURRENT ROW`).
  RANGE with an offset needs one numeric ORDER BY item, as in MySQL (a
  DECIMAL offset too). With no frame written, the standard's default
  applies, the same in DuckDB (with ORDER BY from the start of the partition
  to the current row and its peers, without it the whole partition). An
  empty frame gives NULL (COUNT gives 0).
- After GROUP BY, an aggregate of the groups goes inside the window
  (`SUM(SUM(amount)) OVER (ORDER BY day)`, `AVG(SUM(x)) OVER ()`,
  `MAX(COUNT(*)) OVER (...)`), also with joins.
- MIN / MAX of a `_ci` or PAD SPACE string over a window: equal values
  spelled differently tie; `duckdb_grouped_spelling = ANY` shows one of
  them, `STRICT` refuses (`padded_min_max_in_window`).

### LEAD, LAG, FIRST_VALUE, LAST_VALUE, NTH_VALUE

- **LEAD / LAG(expr [, offset [, default]])**: the offset is a non-negative
  integer constant or parameter (otherwise `lead_lag_offset`); the default
  applies only to rows beyond the partition (a NULL value stays NULL), as in
  DuckDB's lead / lag; the frame does not apply.
- The result type is MySQL's (the type of `IFNULL(expr, default)`), and the
  expression and the default are converted to it as MySQL converts them:
  numbers to the result's number type (`LAG(int_col, 1, 2.5)` is a
  DECIMAL), DATE to DATETIME at midnight, TIMESTAMP to the session time
  zone, and in a text result numbers and dates as MySQL prints them
  (integers, DECIMAL with its scale, DATE, DATETIME / TIMESTAMP without
  fractional seconds), ENUM / SET values as their text. Refused
  (`window_default_type`): a text result that would hold the text of a
  DOUBLE or of fractional seconds (MySQL prints them its own way); TIME,
  YEAR, BIT mixed with another type.
- **FIRST_VALUE / LAST_VALUE / NTH_VALUE(expr, n)** over the frame, as in
  MySQL: with ORDER BY and no frame written, up to the current row's last
  peer (LAST_VALUE then gives the last peer, not the partition's last row);
  n is a positive integer constant or parameter (otherwise
  `nth_value_argument`). RESPECT NULLS and FROM FIRST only, as MySQL itself.

### RANGE frames with an INTERVAL

`RANGE ... INTERVAL n unit PRECEDING / FOLLOWING` on a DATE, DATETIME or
TIMESTAMP ORDER BY: units YEAR, QUARTER, MONTH, WEEK, DAY, HOUR, MINUTE,
SECOND, MICROSECOND; months clamp to the month's end, as MySQL's date
arithmetic; a DATE key is compared as a timestamp (an INTERVAL of hours on a
DATE works as in MySQL); a TIMESTAMP is read in the session time zone (any
zone). Two-unit intervals (`'1:30' HOUR_MINUTE`) and non-integer values
(`1.5 DAY`) are accepted too, as described in
[Intervals of any unit](#intervals-of-any-unit). GROUPS frames and EXCLUDE
are refused (`window_frame`), as MySQL refuses them itself.

## Date and time functions

### TIMESTAMPDIFF

TIMESTAMPDIFF(unit, a, b) is computed as MySQL computes it: both values as
DATETIME (a DATE at midnight, a TIMESTAMP in the session time zone, a string
constant as MySQL reads it).

- MICROSECOND to WEEK: the difference in microseconds, truncated toward
  zero.
- MONTH, QUARTER, YEAR: complete calendar months from the earlier value to
  the later one, minus one when the later day of month is smaller, or the
  same day at an earlier time; QUARTER and YEAR divide the months; the sign
  comes at the end. `TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-02-29')` is 0,
  `'2024-03-31'` to `'2025-02-28'` is 10 (DuckDB's own `date_diff` /
  `date_sub` would give 1 and 11, so they are not used).
- Refused (`timestampdiff_argument`): TIME arguments (MySQL puts them on the
  current date), strings that are not constants.

Across a change of the clocks, TIMESTAMPDIFF counts wall-clock time, as
MySQL does.

### Intervals of any unit

DATE_ADD, DATE_SUB, ADDDATE, SUBDATE, TIMESTAMPADD, `d + INTERVAL ...` and
RANGE window frames accept a constant interval of any unit, read by MySQL's
own code (`get_interval_value()`) and added as MySQL adds it:

- two-unit intervals: `'1:30' HOUR_MINUTE`, `'1 2:3:4' DAY_SECOND`, `'1-6'
  YEAR_MONTH`, `'1:02:03.000004' HOUR_MICROSECOND`, negative ones
  (`'-1:30'`);
- non-integer and string values with MySQL's rounding: `1.5 DAY` is 2 days,
  `1.5 SECOND` is 1.5 seconds, `'2' DAY` is 2 days;
- YEAR / QUARTER / MONTH / YEAR_MONTH as months (clamped to the month's
  end), DAY / WEEK as days, every other unit as an exact number of
  microseconds; a DATE with a time unit gives a DATETIME, as in MySQL;
- the interval may be a literal, a parameter or a user variable; a NULL
  interval gives NULL;
- beyond year 9999 the result is NULL with warning 1441, as in MySQL.

Refused: an interval MySQL reads with a warning (`INTERVAL 'x1' DAY`: MySQL
raises it for each row; `interval_value_with_warning`), parts beyond MySQL's
limits (`interval_out_of_range`). A column as the interval keeps the rule
of one unit with an integer count (`date_add_unit` otherwise).

### STR_TO_DATE

STR_TO_DATE(str, format) runs MySQL's own parser inside DuckDB
(`mysql_str_to_date()` / `mysql_str_to_time()`, a port of MySQL's
`extract_date_time()` calling MySQL's helpers):

- any format, a constant or a column; the result type is the one MySQL
  chooses from a constant format: DATE with date codes only, TIME with time
  codes only, DATETIME with both, with microseconds when `%f` is used;
  DATETIME(6) for a format that is not a constant;
- MySQL's leniency: one-digit months and days, English month and day names
  (`%M %b %W %a`), `%D` (`5th`), `%r %T %p`, `%j`, the week codes `%U %u %V
  %v` with `%X %x`, `%. %@ %#`; trailing text ignored with warning 1292;
- NULL with warning 1411 for a value that does not parse or an impossible
  date, under the session's `sql_mode` (NO_ZERO_IN_DATE, NO_ZERO_DATE,
  ALLOW_INVALID_DATES) as in MySQL;
- an integer argument is read as its digits (`STR_TO_DATE(20240105,
  '%Y%m%d')`).

Refused:

| Reason | When |
|---|---|
| `str_to_date_zero_dates` | A `sql_mode` without NO_ZERO_DATE or NO_ZERO_IN_DATE for a DATE / DATETIME result: MySQL would return zero dates, which DuckDB cannot hold. The default mode has both. |
| `str_to_date_charset` | Strings of character sets other than utf8mb4, utf8mb3, ascii or binary: the parser reads bytes. |

### DATE_FORMAT, DAYNAME, MONTHNAME

DATE_FORMAT is built code by code from DuckDB date parts, with English names:
`lc_time_names` must be `en_US` (otherwise `lc_time_names`). The week codes
`%U %u %V %v %X %x` are refused (`date_format_code`). GROUP BY and DISTINCT
work on any translated format; ORDER BY on fixed-width numeric formats such
as `'%Y-%m-%d'` or `'%Y-%m'`. Comparing the result with a constant is
refused. DAYNAME and MONTHNAME follow the same `lc_time_names` rule.

## CAST and CONVERT

`CAST` / `CONVERT` of numbers and dates:

- **Sources**: integers, DECIMAL, DATE, DATETIME, TIMESTAMP columns (read in
  the session time zone), YEAR (a column or YEAR(): a number, and as text a
  column zero-filled).
- **Targets**: SIGNED, UNSIGNED, DECIMAL(M,D), DOUBLE / FLOAT, CHAR[(N)],
  DATETIME(n), DATE. Rounding is half away from zero, as in MySQL.
- **Refused** (`cast_source:<cast>`, `cast_as_binary`,
  `cast_decimal_over_38_digits`): string, DOUBLE, TIME and TIMESTAMP
  constant sources; casts MySQL clips with a warning (an integer part that
  may not fit); BIGINT UNSIGNED to SIGNED; fewer fractional digits;
  DATETIME(n > 0) to CHAR; BINARY, TIME, YEAR and JSON targets; `CONVERT ...
  USING`.

## Aggregates

### BIT_AND, BIT_OR, BIT_XOR, STD and VARIANCE

- **BIT_AND, BIT_OR, BIT_XOR**: BIGINT UNSIGNED over the 64 bits of each
  value, as MySQL: a negative integer as its two's complement, a DECIMAL
  rounded half away from zero first, BIT columns as their value; NULLs
  skipped; a group with no value gives 18446744073709551615 for BIT_AND and
  0 for BIT_OR / BIT_XOR (DuckDB alone would give NULL). Refused: DOUBLE
  arguments, strings (MySQL combines binary strings byte by byte)
  (`bit_aggregate_argument`), DECIMAL beyond 18 integer digits
  (`bit_aggregate_decimal_range`).
- **STD, STDDEV, STDDEV_POP, STDDEV_SAMP, VARIANCE, VAR_POP, VAR_SAMP**:
  DOUBLE in both engines, each with its own running algorithm. Like SUM /
  AVG of FLOAT / DOUBLE they follow
  [`duckdb_offload_float_aggregates`](../reference/variables.md#duckdb_offload_float_aggregates):
  `APPROXIMATE` (the default) runs them in DuckDB, where the last digits may
  differ; `REFUSE` keeps them on InnoDB. They return NULL for no row, and
  the sample forms return NULL for one row, as in MySQL.
- Both work grouped and over a window, with frames.

### WITH ROLLUP, CUBE, GROUPING SETS and GROUPING()

`GROUP BY ... WITH ROLLUP` and `GROUP BY ROLLUP(...)` become DuckDB's `GROUP
BY ROLLUP(<keys>)`, the keys being those of GROUP BY (weights / PAD SPACE
keys for text, so `'b'` and `'B'`, `'x'` and `'x '` roll up together).
`GROUPING(col, ...)` becomes `grouping()` of the same keys (a bitmask, the
first argument the high bit, as in MySQL), in the select list, HAVING and
ORDER BY.

- Without ORDER BY, the rows come in MySQL's order: keys sorted under the
  collation (ENUM by index), real NULL keys first, each subtotal right after
  its group, the grand total last. With ORDER BY, that order breaks the ties
  (a real NULL group comes before the grand total).
- ORDER BY a grouped ENUM / SET sorts its string, NULL first in the rollup
  rows (MySQL sorts the rollup's output, where the column is a string);
  ORDER BY another ENUM / SET column is refused (`enum_order_in_rollup`).
- Over a join MySQL may copy the joined rows into a temporary table before
  rolling them up (STREAM / MATERIALIZE in `EXPLAIN FORMAT=TREE`); an ENUM /
  SET key then sorts by its index or by its string depending on the plan.
  Such a key is refused (`enum_key_in_rollup_over_join`) unless the query's
  ORDER BY names it.
- A rolled-up column is NULL in its subtotal rows; a grouped `_ci` / PAD
  SPACE column shows one spelling (`duckdb_grouped_spelling = ANY`); under
  `STRICT` a ROLLUP over such a column is refused
  (`grouped_string_value_in_rollup`: the per-group spelling check does not
  reach the subtotal rows).
- Aggregates of every kind, DISTINCT ones included, joins and LIMIT are
  supported.

`CUBE(...)` and `GROUPING SETS (...)`: MySQL 9.7 runs them only in a
secondary engine (error 6033, `ER_CANNOT_EXECUTE_IN_PRIMARY`, on InnoDB),
so DuckDB is where they run; there is no InnoDB fallback (a refusal is an
error). The grouping sets are MySQL's own (the GROUP BY elements' set bits),
`()` included; GROUPING() and the NULLs of rolled-up rows behave as for
ROLLUP. Without ORDER BY the rows come in ROLLUP's order extended: for each
key in turn, `grouping(key)` then the key (collation order, ENUM by index
whatever the plan, NULLs first). MySQL defines no order of its own here.

### GROUP_CONCAT

GROUP_CONCAT([DISTINCT] expr, ... [ORDER BY ...] [SEPARATOR s]) is computed
as MySQL computes it:

- each row's fields are joined as CONCAT's text (integers, DECIMAL with its
  scale, DATE, DATETIME(0), strings); a row with a NULL field is skipped;
  the result is NULL when no row is left;
- ORDER BY uses MySQL's keys (collation weights, ENUM by index, NULLs first
  ascending); ties, and no ORDER BY, follow the primary key's order when the
  query has one table (InnoDB's reading order in a plain scan); with several
  tables and no ORDER BY, DuckDB's order under `duckdb_grouped_spelling =
  ANY`, refused under `STRICT` (`group_concat_order`);
- DISTINCT compares each field by its collation (`Paris` and `paris` are one
  value under `_ci`) and lists the values in the order of those keys, as
  MySQL's unique tree does; where equal values have several spellings, one
  is shown (`ANY`; `STRICT` refuses); with ORDER BY on the same fields in
  one direction too. DISTINCT with ORDER BY on other expressions is refused
  (`group_concat_distinct_order`: which row MySQL keeps depends on its
  reading order);
- the result is cut at `group_concat_max_len` bytes on a character
  boundary, with warning 1260 for each cut group
  (`mysql_group_concat_cut()`); its "Row N" counts the values of that group,
  where MySQL counts the rows of the whole statement in its reading order (a
  documented difference).

Refused: result character sets other than utf8mb4 / utf8mb3 / ascii (MySQL
cuts in bytes of that character set; `group_concat_charset`), values printed
as a DOUBLE or with fractional seconds (as for CONCAT; `concat_argument`).
A self-join where the aggregate reads a column of both copies of the table
is supported. GROUP_CONCAT is not a window function in MySQL.

## Not translated

These are answered by InnoDB (with `FORCED`, an error with the reason):

- unsigned `+` / `*` that could leave 0..2^64-1 (unsigned subtraction is
  checked in DuckDB, see
  [Unsigned arithmetic](queries.md#unsigned-arithmetic));
- functions outside the lists above (UPPER / LOWER, CAST of a string,
  REGEXP, JSON functions, bit operators ...; `unsupported_function:<name>`);
- comparing a string column with a number (`string_number_comparison`);
- the constructs marked **Not supported** in the summary tables.

Each refusal has a reason code; the full list, grouped, with what to do
about each, is in [Refusal reasons](../reference/refusals.md).
