# MySQL behaviors the DuckDB engine reproduces

Copyright (c) 2026-present, Marco Tusa.

The rule of the project: a query offloaded to DuckDB returns exactly what
InnoDB returns. DuckDB is correct SQL, but MySQL has its own answers in
many places, so the plugin translates each query to reproduce MySQL's.
This file collects those places, for talks and slides: what MySQL does,
what DuckDB does natively, and what the plugin does.

Each entry says where it was checked. "Verified 2026-12-05" means run on
Percona Server 9.7 (release build) and on DuckDB v2.0.0 side by side;
"MTR" names the test that compares it with InnoDB on every run; "Function
review" is the review of 2026-11-17 (DWL-06, section "Function review
against DuckDB": every function compared on edge values, tests
`offload_queries/duckdb_offload_fn_*.sql` and MTR `offload_functions`);
"Type mapping" is the design document's section "Data type mapping"
(MTR `offload_enum`, `offload_time`, `json_geometry` and others).

The full tables stay in those documents; this file keeps the cases worth
showing.

Work by Marco Tusa and Clio Annali, an Anthropic Claude model.

## Dates and times

### Months between two dates: a calendar rule, and not DATE_ADD's

| Query | MySQL | DuckDB natively |
|---|---|---|
| `TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-02-01')` | 0 | `date_diff`: 1 (a boundary was crossed) |
| `TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-02-29')` | 0 | `date_sub`: 1 (end-of-month rule) |
| `TIMESTAMPDIFF(MONTH, '2024-03-31', '2025-02-28')` | 10 | `date_sub`: 11 |
| `DATE_ADD('2024-01-31', INTERVAL 1 MONTH)` | 2024-02-29 | 2024-02-29 |

A month is 28 to 31 days, so no duration gives "months": both engines
count on the calendar, with different corrections. MySQL: the month is
incomplete when the later day of month is smaller (29 < 31), even when
it is the last day of the month. So MySQL's TIMESTAMPDIFF disagrees with
MySQL's own DATE_ADD: one month after Jan 31 is Feb 29, yet Jan 31 to
Feb 29 is "0 months". DuckDB's rule agrees with DATE_ADD.
What we do: MySQL's algorithm written out in SQL (DWL-09 step 3a).
Verified 2026-12-05; MTR `offload_date_fn`.

### Hours between two TIMESTAMPs: wall clock, not elapsed time

MySQL converts TIMESTAMP values to the session's time zone before taking
the difference (`Item_func_timestamp_diff` reads them as DATETIME). In a
zone with daylight saving, 01:00 to 04:00 on the night the clocks go
forward is 2 real hours, and `TIMESTAMPDIFF(HOUR, ...)` says 3. What we
do: TIMESTAMP converted to the session zone first, with MySQL's own zone
code for zones with daylight saving (DWL-09 item 4). Measured 2026-12-10
under Europe/Rome: 01:00 to 04:00 on 31 March 2024 (2 real hours) and on
27 October 2024 (4 real hours) both give 3; DuckDB the same. MTR
`offload_time_zone`.

### Fractional seconds as text

| Query | MySQL | DuckDB natively |
|---|---|---|
| `CAST(CAST('2024-01-31 10:00:00.5' AS DATETIME(3)) AS CHAR)` | `2024-01-31 10:00:00.500` | `2024-01-31 10:00:00.5` |

MySQL prints the column's declared digits; DuckDB trims them. What we
do: where a result becomes the text of fractional seconds (a LEAD / LAG
default of another type), the query stays on InnoDB. Verified 2026-12-05.

### Date arithmetic beyond the calendar

MySQL computes dates down to year 0 (0000-01-01) and gives NULL before
it or from year 10000, with warning 1441 "Datetime function: datetime
field overflow" for each such row; DuckDB's year 0 is 1 BC and it goes
further. What we do: the result checked against MySQL's range, NULL
outside, and MySQL's warning raised for each such row from inside DuckDB
(DWL-09 step 3a). Verified 2026-12-05; MTR `offload_date_fn`.

### Warnings: same rows is not enough

MySQL attaches warnings to values it computes with a loss (a date out of
range, a string that does not parse). DuckDB has no warnings. What we do:
the functions the plugin registers in DuckDB record MySQL's warning for
each row; when the statement ends the plugin hands them to the session
with MySQL's codes and texts (`SHOW WARNINGS`, `@@warning_count`) and
writes one Note line to the error log. Only their order can differ
(DuckDB reads in parallel). MTR `offload_date_fn`.

### Intervals are parsed, and rounded

| Query | MySQL |
|---|---|
| `d + INTERVAL 1.5 DAY` | 2 days later (rounded) |
| `d + INTERVAL 1.5 SECOND` | 1.5 seconds later (not rounded) |
| `d + INTERVAL '1:30' HOUR_MINUTE` | 1 hour 30 minutes |
| `d + INTERVAL 'x1' DAY` | `d` (the value reads as 0), warning 1292 for each row |

DuckDB has its own interval syntax and no such rounding. What we do: a
constant interval read by MySQL's own `get_interval_value()` and added as
MySQL adds it; a value MySQL reads with a warning stays on InnoDB (DWL-09
step 3b). Verified 2026-12-06 (on 2024-01-01 00:00:00: 2024-01-03,
00:00:01.5, 01:30:00, 00:00:00 with warning 1292); MTR `offload_date_fn`,
`offload_window`.

### STR_TO_DATE is lenient

| Query | MySQL |
|---|---|
| `STR_TO_DATE('2024-1-5 garbage', '%Y-%m-%d')` | `2024-01-05`, warning 1292 "Truncated incorrect date value" |

Single-digit months and days are accepted and trailing text is ignored
(with a warning). DuckDB's `strptime` is strict and uses other codes.
What we do: MySQL's own parser ported and run inside DuckDB, with
MySQL's warnings (DWL-09 step 3c). Verified 2026-12-05; MTR
`offload_date_fn` (18 strings, the same rows, warning texts and counts).

### Warnings depend on MySQL's plan

The same 300 unparsable rows give 300 warnings with `COUNT(STR_TO_DATE(...))`
and 600 with `GROUP BY` on the same expression: MySQL's plan evaluates
the grouped expression twice per row. DuckDB evaluates it once, so it
raises 300 in both. Measured 2026-12-07 (TUTORIAL 4.10).

### NULL sorts first

| Query | MySQL | DuckDB natively |
|---|---|---|
| `... ORDER BY x` with 1, NULL, 2 | NULL, 1, 2 | 1, 2, NULL |

MySQL: NULLs first ascending, last descending. What we do: `NULLS FIRST`
/ `NULLS LAST` written in every ORDER BY, window ORDER BYs included.
Verified 2026-12-05; MTR in every offload test.

### ROLLUP sorts, GROUP BY does not

Since MySQL 8.0 a plain GROUP BY returns its groups in no promised order,
but WITH ROLLUP returns them sorted by the keys (under the collation,
real NULLs first), each subtotal right after its group, the grand total
last; a NULL key of a real group and the NULL of a subtotal look the same
except for GROUPING(). What we do: that order written out as ORDER BY
`grouping(k), k ...`, also as the tie-break of a user ORDER BY (DWL-09
item 5). Verified 2026-12-07; MTR `offload_rollup`.

### ROLLUP's order of an ENUM depends on the plan

MySQL sorts the rows it rolls up. On a single table it sorts the table's
rows: an ENUM by its index. Over a join it may first copy the joined rows
into a temporary table (STREAM under the sort): then the same query sorts
the ENUM by its index when the table is the probe side of a hash join, by
its string when it is the build side or the inner table of a nested loop.
The plan, not the query, decides the order of the rows. And ORDER BY a
rolled-up ENUM sorts its string (the rollup's output holds it as a
string), even on a single table. What we do: an ENUM / SET key of a ROLLUP
over copied rows is refused unless ORDER BY names it; ORDER BY a grouped
ENUM / SET sorts the string. Found by windmills_htap 2026-12-08; MTR
`offload_rollup`.

### CUBE and GROUPING SETS exist only for secondary engines

(Run in DuckDB since DWL-09 step 5b, 2026-12-11: MySQL gives no order of
its own; we use ROLLUP's order extended, documented in the manual, [SQL support](https://tusamarco.github.io/percona-server-duckdb-se/using/sql-support/).)


MySQL 9.7 parses `GROUP BY CUBE(...)` and `GROUPING SETS (...)` but
InnoDB cannot run them: error 6033, `ER_CANNOT_EXECUTE_IN_PRIMARY`
("'CUBE' is not supported"). A secondary engine may. What we do: refused
for now; DuckDB has both (proposed, DWL-09 step 5b). Verified 2026-12-08.

## Text and collations

### `'a' = 'a '` depends on the collation

| Query | MySQL |
|---|---|
| `'a' = 'a ' COLLATE utf8mb4_bin` | 1 (PAD SPACE: trailing spaces ignored) |
| `'a' = 'a '` (default `utf8mb4_0900_ai_ci`) | 0 (NO PAD) |

DuckDB compares bytes: false in both cases. What we do: PAD SPACE
collations compared on a key without trailing spaces, NO PAD ones on
MySQL's weights. Verified 2026-12-05; MTR `offload_weights`,
`offload_window` (PAD SPACE partitions).

### Equal, but not LIKE

| Query (`utf8mb4_0900_ai_ci`) | MySQL |
|---|---|
| `'ß' = 'ss'` | 1 |
| `'ß' LIKE 'ss'` | 0 |
| `'a' LIKE 'á'` | 1 |
| `'ı' = 'i'` (Turkish dotless i) | 0 |

`=` compares whole strings by the collation's weights (ß expands to ss);
LIKE compares character by character (ß is one character, not two).
Accents are ignored by `_ai`, but the dotless ı is another letter. What
we do: comparisons on MySQL's weights (hidden `__w_<col>` columns,
`mysql_weight()`), LIKE through MySQL's own LIKE code run inside DuckDB
(`mysql_like()`). Verified 2026-12-05; MTR `offload_like_ci`,
`offload_weights`.

### Which spelling a group shows

`SELECT city, COUNT(*) ... GROUP BY city` under `_ci` with `'Paris'`,
`'paris'` and `'PARIS'`: one group, shown as the first spelling MySQL
meets, which depends on its plan. DuckDB meets rows in another order.
What we do: `duckdb_grouped_spelling` = ANY (default: one of the
spellings, same meaning) or STRICT (offloaded only when every group has a
single spelling, otherwise InnoDB). MTR `offload_distinct_ci`,
`offload_string_expr_ci`.

### ENUM sorts by its index, not its text

`ENUM('z', 'a', 'm')` sorts z, a, m. What we do: a hidden index column
next to the text, used in ORDER BY and window ORDER BY. MTR
`offload_enum`, `offload_window`.

## Numbers

### AVG and division of decimals: exact, with MySQL's digits

| Query | MySQL |
|---|---|
| `AVG(v)` over 1.00, 2.00, 2.00 | 1.666667 |
| `7 / 3` | 2.3333 |

MySQL divides exactly and keeps `div_precision_increment` (default 4)
more digits than the dividend; AVG keeps the truncated digits. DuckDB's
AVG and `/` give a DOUBLE. What we do: exact division with MySQL's
scale (sum / count for AVG). Verified 2026-12-05; MTR `offload_6b`,
`offload_window` (AVG over a window).

### SUM of integers is a DECIMAL; DECIMAL goes to 65 digits

MySQL widens SUM and arithmetic up to 65 digits; DuckDB stops at 38 and
raises an error on overflow. What we do: computed as DECIMAL(38, s); a
statement that could overflow runs first and, if it does, InnoDB answers
or the result is rounded with a warning (`duckdb_decimal_overflow`). MTR
`decimal_overflow`.

### BIT_AND of nothing is all ones

| Query | MySQL | DuckDB natively |
|---|---|---|
| `BIT_AND(x)` over no row, or only NULLs | 18446744073709551615 | NULL |
| `BIT_OR(x)`, `BIT_XOR(x)` over no row | 0 | NULL |
| `BIT_AND(-1)` | 18446744073709551615 (unsigned) | -1 |

MySQL's BIT functions are BIGINT UNSIGNED: a negative value counts as its
two's complement, a DECIMAL is rounded first, and an empty group gives
the identity of the operation. What we do: the same, through casts and
`coalesce` (DWL-09 step 6a). MTR `offload_aggregates`.

### GROUP_CONCAT stops at 1024 bytes

`group_concat_max_len` is 1024 bytes by default: a longer GROUP_CONCAT is
cut, on a character boundary, with warning 1260 "Row N was cut by
GROUP_CONCAT()", where N counts the rows of the whole statement in
MySQL's reading order. DuckDB's `string_agg` has no limit. What we do: the
same cut and warning (DWL-09 step 6b); our N counts the values of the cut
group. MTR `offload_aggregates` (12 bytes: `Köln,Málag`).

### STDDEV: approximate in both engines

The same data in four regions: MySQL's STDDEV_POP gives 28.8672825184501,
28.86728251845002, 28.867282518449844, 28.867282518449823; DuckDB's
28.867282518449798 or ...795. Both accumulate floating point error with
their own running algorithm. What we do: accepted by default, like SUM of
DOUBLE (`duckdb_offload_float_aggregates`). Measured 2026-12-07.

### A DOUBLE as text

| Query | MySQL | DuckDB natively |
|---|---|---|
| `CAST(1e20 AS CHAR)` | `1e20` | `1e+20` |

What we do: where a result becomes the text of a DOUBLE, the query stays
on InnoDB. Verified 2026-12-05.

### Unsigned arithmetic raises an error

`unsigned_col - 1` on 0 is error 1690 (out of range) in MySQL; DuckDB
would compute a value. What we do: unsigned arithmetic that could leave
0 .. 2^64-1 stays on InnoDB. MTR `offload_refusals`.

## Queries

### Columns neither grouped nor aggregated

Without `ONLY_FULL_GROUP_BY` MySQL shows some row's value for an
ungrouped column; with it (the default) such a column must depend on the
GROUP BY columns. DuckDB refuses both. What we do: with the mode,
`any_value(col)` (the value is the same in the whole group); without it,
InnoDB by default. With `duckdb_offload_ungrouped_columns = ANY_VALUE`
(2026-12-26, on request) DuckDB answers with the value of the group's row
with the smallest primary key (a derived table: the first row DuckDB
meets, NULL included), which may not be the row MySQL's plan picks. A
query with aggregates and no GROUP BY is one group: the same rules. Found by the sysbench-tpcc check (TPC-C checks 8 and 9). MTR
`offload_group_dependent`, `offload_ungrouped`.

### A scalar subquery with several rows

MySQL raises an error when a correlated scalar subquery finds several
rows; the server rewrites some of them with `any_value`, which would hide
the error in DuckDB. What we do: refused, so the error stays MySQL's.
MTR `offload_refusals`.

### LEAD / LAG with a default: typed like IFNULL

| Query | MySQL result type |
|---|---|
| `LAG(int_col, 1, 2.5)` | DECIMAL |
| `LAG(int_col, 1, 'x')` | text: `'5'` or `'x'` |
| `LAG(date_col, 1, 'none')` | text |

MySQL types LEAD / LAG as IFNULL(expression, default); DuckDB casts the
default to the expression's type (`LAG(int_col, 1, 2.5)` would give 3).
What we do: both converted to MySQL's result type as MySQL converts them.
MTR `offload_window`.

### Window functions over a GROUP BY see temporary tables

Not a quirk of SQL, but of MySQL's plan: a window function after GROUP BY
receives the aggregates and the derived tables' columns as columns of
the server's temporary tables. What we do: the plugin finds the original
aggregate or column again (by its result column name, its origin, or the
alias the query used) and translates the statement, not the plan. MTR
`offload_window`.

## Data types: how MySQL's types are kept

### TIME is not a time of day

MySQL's TIME runs from -838:59:59 to 838:59:59 (it is a duration as much
as a time of day); DuckDB's TIME covers one day. What we do: TIME stored
as signed microseconds (BIGINT), compared, grouped and ordered as MySQL.
Type mapping.

### ENUM and SET: a string and a number at once

`ORDER BY e`, `e = 2` and `e + 0` use the element's position; comparisons
with strings and MIN / MAX use the text. What we do: the text plus a
hidden position (ENUM) or bitmask (SET) column, each used where MySQL
uses it. Type mapping; MTR `offload_enum`.

### YEAR shows `0000` or `0`

A YEAR column is sent zero-filled (`0000`), a YEAR expression (`MAX(y)`,
`YEAR(d)`) as a plain number (`0`). What we do: the year number stored,
and the read-back picks the column or the expression form. Type mapping.

### BIT is sent as bytes

MySQL sends a BIT(n) value as its big-endian bytes, ceil(n/8) of them.
What we do: stored as an unsigned number, sent back as MySQL's bytes.
Type mapping.

### TIMESTAMP: UTC inside, the session's zone outside

Both engines store UTC, but MySQL converts constants and function
arguments in the session time zone. What we do: constants converted as
MySQL does; functions on TIMESTAMP columns translated in the session zone
(fixed offsets today). Type mapping.

### Zero dates

MySQL can store `0000-00-00` (and dates with month or day 0) under some
`sql_mode` settings; DuckDB has no such dates. What we do: a table with
them cannot be loaded (the load says which column). Type mapping.

### JSON: the text MySQL prints

MySQL stores JSON in its own binary form and prints it with its own
spacing and key order. What we do: the text MySQL prints, from the load
and from the binary log (the applier converts MySQL's binary JSON with
the server's own code); only selecting, `IS NULL` and `COUNT` run in
DuckDB today. Type mapping; MTR `json_geometry`.

## Functions: same name, other answer

From the function review; the DuckDB column checked again on DuckDB
v2.0.0 on 2026-12-05 (`CAST(-1 AS UBIGINT)` and `lpad('abc', 5, '')`
raise errors, `upper('ß')` is `ẞ`, `ascii('é')` 233, `substring('abcdef',
0, 3)` `ab`, `greatest(1, NULL, 3)` 3, `trim('xyaxyx', 'xy')` `a`,
`sqrt(-1)` NaN, `ln(0)` -inf, `exp(1000)` inf, EXTRACT(MICROSECOND) of
10:00:05.25 is 5,250,000). Each case is translated with the guard shown,
or refused.

| Function and case | MySQL | DuckDB natively | What we do |
|---|---|---|---|
| `UPPER('ß')` | `ß` | `ẞ` | refused (case mappings differ) |
| `ASCII('é')` | first byte | code point | refused |
| `SUBSTRING(s, 0, 3)` | `''` | characters | `''` as MySQL for position 0, length below 1 |
| `GREATEST(1, NULL, 3)` | NULL | 3 (skips NULLs) | NULL if any argument is NULL |
| `LPAD(s, 5, '')` | the value, truncated | error | the value, as MySQL |
| `TRIM('xy' FROM s)` | removes the string `xy` | removes any of `x`, `y` | refused |
| `REVERSE(s)` with combining marks | reverses code points | keeps grapheme clusters together | code points, as MySQL |
| `EXP(1000)`, `POW(10, 400)` | error 1690 | `inf` | refused |
| `SQRT(-1)`, `LN(0)` | NULL | NaN, `-inf` | NULL outside the domain |
| `EXTRACT(MICROSECOND ...)` | microseconds only | includes the seconds | microseconds % 1,000,000 |
| `EXTRACT(WEEK ...)`, week codes of DATE_FORMAT | `default_week_format` rules | ISO weeks | refused |
| `DATE_FORMAT(d, '%D')` | `1st`, `2nd`, `11th` | no such code | built as MySQL prints it |
| `DAYNAME`, `MONTHNAME`, `%M %W` | `lc_time_names` language | English | English only, with `lc_time_names = en_US` |
| `LENGTH(s)` | bytes in the column's character set | bytes in UTF-8 | utf8mb4 / utf8mb3 / ascii only; latin1 refused |
| `CONCAT(s, 1e20)`, `CONCAT(s, dt3)` | MySQL's number and date text | DuckDB's text | DOUBLE and fractional seconds refused |
| `CAST(-1 AS UNSIGNED)` | 18446744073709551615 (wraps) | error | 2^64 + x, as MySQL |
| `CAST(dec AS DOUBLE)` | through the decimal's text | binary conversion | refused |
| a DECIMAL literal of 40 digits | DECIMAL(65) | DOUBLE or HUGEINT | refused |
| `NOW()` in a long statement | fixed at the statement's start | per call | MySQL's value sent as a constant |
| `SYSDATE()` | changes during the statement | - | refused |
