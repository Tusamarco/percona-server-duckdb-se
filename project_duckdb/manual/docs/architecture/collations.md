# Collations and MySQL functions

This page describes how a query that runs in DuckDB keeps MySQL's semantics
for strings, types and time zones: how each MySQL column is stored in the
DuckDB copy, how string comparisons follow the MySQL collation (binary
collations directly, every other collation through hidden weight columns),
and the MySQL functions the plugin registers inside DuckDB where DuckDB's own
behavior differs from MySQL's. How a query reaches DuckDB is described in
[Query offload](offload.md).

Collations are the largest source of silent wrong results in any attempt to
run MySQL queries on another engine. Under `utf8mb4_0900_ai_ci`, `'José'`
and `'jose'` are equal; under DuckDB's default comparison they are not. A
query that groups, sorts, joins or filters on such strings with DuckDB's own
rules would return a different answer from InnoDB, with no error. The plugin
therefore never uses DuckDB's string comparison where it differs from the
collation: it compares MySQL's own sort weights, or calls MySQL's own
collation code inside DuckDB.

## Data type mapping

How each MySQL column is stored in the DuckDB copy (the lake), and what that
means for queries. What cannot be translated exactly is refused: the query
runs on InnoDB, or with `use_secondary_engine = FORCED` fails with the
reason.

| MySQL type | DuckDB type in the lake | Notes |
|---|---|---|
| `TINYINT`, `SMALLINT`, `MEDIUMINT`, `INT`, `BIGINT` | `TINYINT`, `SMALLINT`, `INTEGER`, `INTEGER`, `BIGINT`; `UTINYINT` ... `UBIGINT` when `UNSIGNED` | Unsigned `+` and `*` run in DuckDB only when they cannot leave 0..2^64-1. Unsigned `-` is checked in DuckDB: a row out of range sends the statement to InnoDB (under `FULL` scope: error 1690). |
| `DECIMAL(p,s)`, p ≤ 38 | `DECIMAL(p,s)` | Exact. Results MySQL declares above 38 digits: [`duckdb_decimal_overflow`](../reference/variables.md#duckdb_decimal_overflow). |
| `DECIMAL(p,s)`, p > 38 | not supported | The table cannot be loaded. |
| `FLOAT`, `DOUBLE` | `FLOAT`, `DOUBLE` | FLOAT values are sent as FLOAT. SUM and AVG: the last digits can differ ([`duckdb_offload_float_aggregates`](../reference/variables.md#duckdb_offload_float_aggregates)). |
| `DATE` | `DATE` | Zero dates (`0000-00-00`, month or day 0) cannot be loaded. |
| `DATETIME(n)` | `TIMESTAMP` (microseconds) | Zero dates cannot be loaded. |
| `TIMESTAMP(n)` | `TIMESTAMP`, in UTC | MySQL stores UTC too. Constants and functions use the session time zone, as MySQL does (see [TIMESTAMP and time zones](#timestamp-and-time-zones)). Zero timestamps cannot be loaded. |
| `TIME(n)` | `BIGINT`, signed microseconds | Keeps MySQL's full range, -838:59:59 to 838:59:59 (DuckDB's `TIME` covers one day). Compared, grouped and ordered as MySQL; most functions are refused. |
| `YEAR` | `USMALLINT` (the year number) | A YEAR column is shown `0000` as MySQL does. |
| `BIT(n)` | `UBIGINT` (the value) | Sent to the client as bytes, as MySQL. |
| `ENUM` | `VARCHAR` (the value) + hidden `__n_<col>` `USMALLINT` (the element position) | `ORDER BY e`, `e = 2` and `e + 0` use the position; string comparisons and MIN / MAX use the string, as MySQL. |
| `SET` | `VARCHAR` (the value) + hidden `__n_<col>` `UBIGINT` (the bitmask) | As ENUM, with the bitmask. |
| `CHAR`, `VARCHAR`, `TINYTEXT` ... `LONGTEXT` | `VARCHAR` (UTF-8) + hidden `__w_<col>` `BLOB` for most collations (below) | Any character set is converted to UTF-8 at load. CHAR values are stored without trailing spaces. |
| `BINARY`, `VARBINARY`, `TINYBLOB` ... `LONGBLOB` | `BLOB` | The bytes as they are. |
| `JSON` | `JSON` (text, validated) | The text MySQL prints for the value, from the load and from the binary log. Selecting the column, `IS [NOT] NULL` and `COUNT(j)` run in DuckDB; comparisons, `->` / `->>`, JSON functions, grouping, ordering and DISTINCT are refused. Partial JSON updates (`binlog_row_value_options = PARTIAL_JSON`) make the copy stale. |
| Spatial types | `BLOB` (SRID + WKB, MySQL's bytes) | Selecting the column, `IS [NOT] NULL` and `COUNT(g)` run in DuckDB; spatial functions and comparisons are refused. |
| Generated columns (VIRTUAL, STORED) | the column's own type | The values InnoDB computed; the load and the binary log row images carry them. |
| `VECTOR` | not supported | The table cannot be loaded. |

The hidden columns (`__w_`, `__n_`, and `__archived_at` in history copies)
exist in the lake only. MySQL users see the table's own columns.

## How strings compare

`duckdb_offload_strings.cc` gives every string value one of three
comparison modes, from its collation (`str_mode_cs()`):

| Mode | Collations | How DuckDB compares |
|---|---|---|
| RAW | binary strings (`BINARY`, `VARBINARY`, `BLOB`) and NO PAD binary collations of utf8mb3 / utf8mb4 (`utf8mb4_0900_bin`) | The UTF-8 bytes or binary bytes, as they are: byte order is the collation order. |
| PAD | PAD SPACE binary collations of utf8mb3 / utf8mb4 (`utf8mb4_bin`, `utf8mb3_bin`) | Code point order with trailing spaces ignored, so `'a' = 'a '` as in MySQL. |
| WEIGHT | every other collation: `_ci`, `_ai_ci`, `_as_cs`, `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci`, `latin1_bin`, `ascii_bin` and the other non-UTF-8 collations | MySQL's own sort weight of each value. |

### PAD SPACE binary collations

For equality the key is the value without trailing spaces
(`rtrim(x, ' ')`). A CHAR column of a base table is its own key: the copy
stores CHAR values without trailing spaces (the binary log strips them and
so does the load), and using the column directly keeps DuckDB's filter
pushdown and statistics. For ordering, MIN and MAX the key is the value
right-trimmed and padded with more spaces than the longest operand can
hold, which orders exactly like the PAD SPACE collation, including strings
that continue with characters below a space (`'a' > 'a\t'`).

### Weight columns

For each string column under a WEIGHT collation, the copy has a hidden
column `__w_<column>` holding MySQL's sort weight of the value: the bytes
the collation's `strnxfrm` produces, the same bytes MySQL's filesort
compares (`collation_weight()` in `duckdb_collation.cc`). For a PAD SPACE
collation the trailing spaces are left out before weighing, so equal values
have equal weights; a NO PAD collation weighs the whole value. Weights
compare as bytes.

The weights are computed with the server's own collation code at every
point where a value enters the copy:

- at [`SECONDARY_LOAD`](../using/load-unload.md), for every row read from
  InnoDB;
- by the [binlog applier](applier.md), for every row image it decodes;
- by [history requests](history-requests.md), for archived rows read back
  from DuckDB (from their UTF-8 text, converted to the column's character
  set first).

Comparisons, joins, GROUP BY, ORDER BY, MIN / MAX and COUNT(DISTINCT) on such
a column use the weight column, which gives exactly MySQL's semantics,
accents and non-ASCII text included. A constant compared with a column is
weighed when the SQL is generated, with the same collation code. The value
shown to the client is the column itself, never the weight.

### Grouped values

A value shown from a group under a `_ci` or PAD SPACE collation can be any
of the values the collation calls equal. MySQL shows the first row it
meets, which depends on its plan. The plugin is exact in these cases:

- the table's primary key is in GROUP BY;
- a CHAR column under a binary collation (its equal values are identical);
- MIN / MAX on one table: ties are broken on the primary key, the order in
  which InnoDB's scan meets them.

In the other cases (a grouped column shown in a join, a grouped string
expression, MIN / MAX of such strings in a join),
[`duckdb_grouped_spelling`](../reference/variables.md#duckdb_grouped_spelling)
decides: `ANY` (default) shows one of the group's spellings
(`any_value()`), equal under the collation but maybe not byte for byte
InnoDB's; `STRICT` adds a check to the query
(`count(DISTINCT ...) > 1` raises an error inside DuckDB), the statement runs
first during optimization, and a group with more than one stored spelling
sends it to InnoDB (`grouped_string_value_in_join`).

## MySQL functions inside DuckDB

A weight column covers a stored column. It does not cover a string
expression, LIKE (which compares character by character, not by weights),
or substring search. For these the plugin registers MySQL's own code in
DuckDB as scalar functions (`duckdb_mysql_functions.cc`), so the result is
MySQL's by construction. They are registered once when the lake opens;
DuckDB keeps them in its system catalog, visible to every connection and not
stored in the file. They run on DuckDB's worker threads, one chunk at a
time.

| Function | MySQL code it calls | Used for |
|---|---|---|
| `mysql_like(s, pattern, escape, collation)` | the collation's `wildcmp` | LIKE and NOT LIKE under every non-binary collation |
| `mysql_weight(s, collation)` | the collation's `strnxfrm` (the same bytes as a weight column) | comparing, grouping and sorting string expressions; SELECT DISTINCT and set operations |
| `mysql_locate(haystack, needle, start, collation)` | the collation's `strstr`, as `Item_func_locate` | INSTR, LOCATE (also with a start position), POSITION under non-binary collations |
| `mysql_str_to_date()`, `mysql_str_to_time()` | a port of MySQL's `extract_date_time()` with MySQL's helpers | STR_TO_DATE, with MySQL's leniency, warnings and `sql_mode` rules |
| `mysql_local_time(ts, zone)` | the zone's `Time_zone::gmt_sec_to_TIME()` | TIMESTAMP values in a named time zone or a SYSTEM zone with daylight saving |
| `mysql_group_concat_cut()` | | the `group_concat_max_len` cut of GROUP_CONCAT, on a character boundary, with warning 1260 |
| `mysql_warning(code, message)` | | records a warning MySQL would raise for this row (see [MySQL warnings](offload.md#mysql-warnings)) |

The collation is passed as its number (the `ID` of
`INFORMATION_SCHEMA.COLLATIONS`), and a LIKE pattern is passed already
converted to the collation's character set. `EXPLAIN` followed by
`SHOW WARNINGS` shows these calls in the `DuckDB SQL` note.

### LIKE

Under binary collations DuckDB's own LIKE is used: it matches character for
character there, as MySQL does. Under every other collation the SQL calls
`mysql_like()`, so the rules are MySQL's, including the ones that surprise:

- LIKE compares character by character: under `utf8mb4_0900_ai_ci`
  `'a' LIKE 'á'` is true, but `'ß' LIKE 'ss'` is false although
  `'ß' = 'ss'` is true.
- Trailing spaces count: `'a ' LIKE 'a'` is false, also under PAD SPACE
  collations.
- The escape character is `\` (none under `NO_BACKSLASH_ESCAPES`), or the
  ESCAPE character, which can be any character.
- The LIKE's collation decides, not the column's:
  `name LIKE 'José%' COLLATE utf8mb4_0900_as_cs` is accent- and
  case-sensitive on a `_ci` column.

MySQL's `wildcmp` recurses once per `%`, and MySQL's stack check does not
run on DuckDB's threads. The generator therefore refuses a pattern with more
than 256 `%` (`like_pattern_wildcards`). A pattern that is not a constant
of the statement is refused too (`like_pattern_not_constant`).

### String expressions, DISTINCT and set operations

A string expression has no stored weight. `mysql_weight()` computes it in
DuckDB, so these run with InnoDB's result: comparisons of expressions with
constants or columns (`SUBSTRING(name, 1, 3) = 'abc'`), IN lists, BETWEEN,
ORDER BY and GROUP BY an expression, MIN / MAX of an expression, simple
CASE, and `x IN (SELECT y ...)` with both sides under the same collation.

`SELECT DISTINCT` and UNION, INTERSECT and EXCEPT compare whole rows. Under
`_ci` and PAD SPACE collations they run on the collation keys of the
columns (the weight column, `mysql_weight()`, or the PAD SPACE key):
DISTINCT as DuckDB's `DISTINCT ON` the keys, and the set operations through
keyed rewrites that keep MySQL's multiplicities for the ALL forms.

`x COLLATE c` is translated as the text of `x` compared under `c`.

### What stays on InnoDB

- UPPER and LOWER (not translated: `unsupported_function`).
- An IN subquery whose two sides have different collations
  (`in_subquery_collation`).
- An expression compared under a collation whose character set cannot hold
  every character of the value (`weight_expression_charset`,
  `like_pattern_charset`, `locate_charset`).
- Comparing a string column with a number.
- LIKE on a binary string, on a constant, or on a CHAR column while
  `sql_mode` has `PAD_CHAR_TO_FULL_LENGTH`.

Each reason is described in [Refusal reasons](../reference/refusals.md).

## TIMESTAMP and time zones

A TIMESTAMP is stored in UTC, in InnoDB and in the copy. The plugin follows
the session time zone wherever MySQL does:

- **Constants** compared with a TIMESTAMP column are converted from the
  session time zone to UTC when the SQL is generated, as MySQL converts
  them.
- **Results** are converted from UTC to the session time zone when each row
  is sent.
- **Date functions** on a TIMESTAMP (`DATE(ts)`, `HOUR(ts)`,
  `DATE_FORMAT(ts, ...)`, `TIMESTAMPDIFF`, `DATE_ADD`, `GROUP BY DATE(ts)`)
  read the value in the session time zone. For UTC and fixed offsets
  (`'+05:30'`, or SYSTEM on a system zone without daylight saving), the
  generated SQL adds the offset. For named zones and a SYSTEM zone with
  daylight saving (`'Europe/Rome'`, `CET`), it calls `mysql_local_time()`,
  MySQL's own conversion. The result therefore follows the time zone tables
  loaded into MySQL (`mysql_tzinfo_to_sql`), transitions and leap seconds
  included, and never DuckDB's own time zone data, which could differ.

`TIMESTAMPDIFF` across a change of the clocks counts wall-clock time, as
MySQL does. In a set operation a TIMESTAMP column cannot be combined with a
DATETIME column (refused).
