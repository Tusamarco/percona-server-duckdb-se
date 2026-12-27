# DWL#9: SQL coverage extension

Affects: Percona Server 9.7 — Status: Beta items done, merged into `duckdb-beta` 2026-12-11; GA items (7 to 12) open (created 2026-11-28; item list and dates: `worklog-index.md`) — Target: Beta (high priority items), GA (the rest)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Translate the SQL that DWL#6 still refuses, in order of how often it
appears in reporting and BI queries. The rule of DWL#6 stays: a construct
is translated with exactly MySQL's semantics or refused with a named
reason (the query then runs on InnoDB); a wrong result is never
acceptable.

### CURRENT STATE

DWL#6 closed with the POC (2026-11-28): TPC-H 22 of 22 offloaded with
identical results. The remaining gaps come from the design document ("SQL
coverage tracker", "SQL gaps by priority"); every one sends the query to
InnoDB today.

## Requirements

| # | Item | Priority | Phase | Notes |
|---|---|---|---|---|
| 1 | Window functions: ROW_NUMBER, RANK, DENSE_RANK, NTILE, LAG, LEAD, FIRST_VALUE, aggregates OVER, frames | high | Beta | ordering and peers under MySQL collations (weight columns), NULL ordering, frame semantics; **done: 1a, 1b 2026-12-04, 1c 2026-12-05** (JSON_ARRAYAGG / JSON_OBJECTAGG over a window with item 11, two-unit intervals with item 3) |
| 2 | LIKE and string functions on `_ci` and other non-binary collations; GROUP BY a string expression, IN, DISTINCT / UNION DISTINCT on such strings | high | Beta | most schemas use `utf8mb4_0900_ai_ci`; may stay partial |
| 3 | TIMESTAMPDIFF, STR_TO_DATE, multi-part interval units | high | Beta | MySQL rounding and invalid-date rules; **done: 3a (TIMESTAMPDIFF, warnings) 2026-12-05, 3b (intervals) 2026-12-06, 3c (STR_TO_DATE) 2026-12-07** |
| 4 | Functions on TIMESTAMP columns under named time zones with daylight saving | high | Beta | **done 2026-12-10**: MySQL's own conversion (`mysql_local_time()`) |
| 5 | ROLLUP / CUBE / GROUPING SETS / GROUPING() | medium | Beta | subtotal rows, NULL markers, ordering; **ROLLUP and GROUPING() done 2026-12-08; CUBE / GROUPING SETS done 2026-12-11 (5b)** |
| 6 | GROUP_CONCAT, STDDEV / VARIANCE, BIT_AND / OR / XOR | medium | Beta | GROUP_CONCAT: separator, ORDER BY, `group_concat_max_len` truncation and its warning; **done: 6a (BIT_*, STD / VARIANCE), 6b (GROUP_CONCAT) 2026-12-07** |
| 7 | CAST / CONVERT from strings, DOUBLE, TIMESTAMP, TIME; casts MySQL clips with a warning; `CONVERT ... USING` | medium | GA | MySQL conversion and truncation rules |
| 8 | `<=>`, row constructors, strings compared with numbers | medium | GA | MySQL's comparison type rules |
| 9 | DATE_FORMAT week codes and comparisons with constants | low | GA | |
| 10 | UPPER / LOWER, ASCII, REGEXP, WEEK, SOUNDEX, FORMAT | low | GA | case mapping and regex engines differ |
| 11 | Recursive CTEs, JSON_TABLE, JSON and spatial functions | low | GA | |
| 12 | Unsigned subtraction, EXP / POW overflow errors, RAND | low | GA | MySQL raises errors DuckDB does not; **unsigned subtraction done with 7a (2026-12-09)** |
| 13 | Columns functionally dependent on the GROUP BY columns, shown without an aggregate (`GROUP BY w_id` showing `w_ytd`) | high | Beta | **done 2026-12-02**: found by the sysbench-tpcc duckdb_check (TPC-C checks 8 and 9 were refused with a DuckDB binder error) |
| 14 | Freshness for every session: an option to wait for the applier's current position (everything committed before the query), not only for the session's own last commit (`duckdb_offload_wait_applied`) | medium | GA | from the comparison with other implementations (2026-12-21); reports reading other sessions' writes |
| 15 | Joins between copied tables and InnoDB-only tables: today the whole query stays on InnoDB | low | GA | from the comparison (2026-12-21), MariaDB's engine does this; to study first: the secondary engine offloads a whole query, so this needs the InnoDB side read into DuckDB or a split plan, without core changes |

Each item: translated exactly or refused with a reason; the offload
reason list, the SQL coverage tracker and HOWTO section 6 updated.

#### Step 2d as implemented (2026-12-04)

- `mysql_locate(haystack VARCHAR, needle VARCHAR, start BIGINT, collation
  INTEGER) → BIGINT` (`duckdb_mysql_functions.cc`), a port of
  `Item_func_locate::val_int()`: both values converted to the collation's
  character set (`native_text()`, now shared), start ≤ 0 or beyond the
  number of characters → 0, an empty needle → the start position, else
  the collation's `strstr` from the start character (`charpos`), the
  match's character offset + start. NULL in, NULL out. (The design note
  named it `mysql_instr()` with the collation's `instr`; MySQL's LOCATE
  uses `strstr`, so the function follows it.)
- Generator (`duckdb_offload_functions.cc`): INSTR, LOCATE and POSITION
  by the function's own collation (not the arguments', which a COLLATE
  can change): a binary collation with two arguments keeps DuckDB's
  `instr`; every other case calls `mysql_locate()`, also LOCATE's start
  position (an integer; NULL gives NULL; another number refused,
  `integer_argument`: MySQL's `val_int()` rounds it). A NULL haystack or
  needle gives NULL. A column or expression of another character set than
  the collation's, which is not utf8mb4, is refused (`locate_charset`).
- `x COLLATE c` is now translated everywhere as the text of `x`
  (`Item_func::COLLATE_FUNC`): MySQL requires `c` to belong to `x`'s
  character set, and every collation-dependent operation reads the
  collation from the item (comparisons key it with `mysql_weight()`, LIKE
  and LOCATE pass it to MySQL's code). Refused before as
  `unsupported_function:collate`.
- MTR `offload_locate_ci` (22 queries against InnoDB: INSTR / LOCATE /
  POSITION under 6 collations and a binary one, sharp s, Turkish i,
  emoji, Å / AA, latin1, cp1251; start positions constant and from a
  column, 0, negative, NULL, beyond the end, with an empty needle; a
  column as needle, COLLATE on the needle, NULL arguments; in WHERE,
  ORDER BY and GROUP BY; a DECIMAL start position refused).
- Seen while writing the tutorial: `LOCATE('GARCIA' COLLATE
  utf8mb4_0900_as_cs, name)` returns 6 for 'jose garcia' on InnoDB too
  (DuckDB, running MySQL's code, agrees); why MySQL's case-sensitive
  search matches there is not understood yet, so the tutorial does not use
  it.

#### Step 2c as implemented (2026-12-04)

Coverage rule decided by Marco (2026-12-04): in beta, whatever is in the
SQL standard and implemented in DuckDB is supported; nothing is left out
as uncommon. So 2c covers every DISTINCT and every set operation on
strings whose equal values may differ in bytes (`_ci`, PAD SPACE), not
only the simple cases of the design note.

- `SELECT DISTINCT` (`Generator::block_sql()`): when a select item is
  such a string, `SELECT DISTINCT ON (<keys>)` over the keys of every item
  (the weight column, `mysql_weight()` of an expression, the PAD SPACE
  key, or the value), evaluated by DuckDB after the block's GROUP BY,
  HAVING and aggregates, before ORDER BY / LIMIT, as MySQL's DISTINCT;
  after GROUP BY the key is computed from the value itself
  (`text_key()`). Under `duckdb_grouped_spelling = STRICT` each such value
  is checked over the row's keys with a named window (`WINDOW __dw AS
  (PARTITION BY <keys>)`, `min(v) OVER __dw IS DISTINCT FROM max(v) OVER
  __dw` raises the marker): the single-table "smallest primary key" rule
  of the design note is not used for DISTINCT (STRICT is the conservative
  mode).
- Set operations (`Generator::combine_keyed()`): when they compare such
  strings, the operands (which carry their weight columns) are combined
  left to right on the keys: UNION ALL as is; UNION DISTINCT as UNION ALL
  then `DISTINCT ON` the keys; INTERSECT / EXCEPT DISTINCT as the left rows
  with / without `EXISTS` a right row whose keys are `IS NOT DISTINCT
  FROM` (NULLs match, as in set operations), then `DISTINCT ON`; INTERSECT
  / EXCEPT ALL as the left rows numbered per key (`row_number() OVER
  (PARTITION BY <keys>)`) kept while the number is at most / above the
  count of right rows with those keys (the standard multiplicities). The
  values come from the left operand, as MySQL's. Under STRICT the left
  rows are checked for two spellings per key before the operation.
- Verified in DuckDB v2.0 first (`duckq`): `DISTINCT ON` with GROUP BY and
  with an ORDER BY outside the select list, named windows with
  `DISTINCT ON` and `error()`, `* EXCLUDE`, `IS NOT DISTINCT FROM` on
  NULLs.
- MTR `offload_distinct_ci` (31 queries: DISTINCT with expressions,
  ORDER BY / LIMIT, GROUP BY and aggregates, PAD SPACE `'a'` / `'a '`;
  UNION / UNION ALL mixes in both orders, INTERSECT / EXCEPT DISTINCT and
  ALL, chains of three, two columns, NULLs; under ANY values compared
  case-insensitively and row counts exactly, under STRICT byte for byte
  or refused).

### Item 1: window functions (design note, 2026-12-04, agreed by Marco the same day)

#### What MySQL supports (the scope: all of it)

- Functions: ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST,
  NTILE(n), LEAD / LAG(expr [, offset [, default]]), FIRST_VALUE,
  LAST_VALUE, NTH_VALUE(expr, n) (FROM FIRST, RESPECT NULLS); the
  aggregates over a window: COUNT, SUM, AVG, MIN, MAX, BIT_AND / OR / XOR,
  STD / STDDEV / STDDEV_POP / STDDEV_SAMP, VARIANCE / VAR_POP / VAR_SAMP,
  JSON_ARRAYAGG / JSON_OBJECTAGG (added 2026-12-04: missed in the first
  version of this note; `Item_sum_json` accepts a window).
- `OVER (PARTITION BY ... ORDER BY ... frame)`, named windows (`WINDOW w AS
  (...)`) and inheritance (`OVER (w ORDER BY ...)`).
- Frames: ROWS and RANGE, with UNBOUNDED PRECEDING / FOLLOWING, CURRENT
  ROW, `N PRECEDING / FOLLOWING`, and for RANGE on a temporal ORDER BY
  `INTERVAL ... PRECEDING / FOLLOWING`; the default frame of the standard
  (with ORDER BY: RANGE from UNBOUNDED PRECEDING to CURRENT ROW, its
  peers included; without: the whole partition).
- Windows after GROUP BY (`SUM(SUM(x)) OVER (...)`, `RANK() OVER (ORDER BY
  COUNT(*) DESC)`), in the select list and in ORDER BY.
- MySQL itself refuses GROUPS frames, EXCLUDE, IGNORE NULLS, NTH_VALUE
  FROM LAST, DISTINCT in a window aggregate (`ER_NOT_SUPPORTED_YET`), and
  its grammar has no `FILTER (WHERE ...)`, no row pattern recognition
  (`MATCH_RECOGNIZE`), no CORR / COVAR / REGR_* aggregates: none reaches
  the plugin, and offering them would need a server core change (checked
  in `sql/window.cc`, `sql/item_sum.cc`, 2026-12-04).

DuckDB has every one of these functions and frames. JSON_ARRAYAGG /
JSON_OBJECTAGG over a window wait for JSON (item 11): refused
`window_function:json_arrayagg` / `json_objectagg` until then.

#### Translation

Today a block with windows is refused (`window`, `window_function`). The
proposal: each window function printed with its window inline, from
MySQL's resolved window (`Window::effective_partition_by()`,
`effective_order_by()`, `frame()`, so named windows and inheritance come
already resolved):

```
<function>(<args>) OVER (PARTITION BY <keys> ORDER BY <keys> <frame>)
```

- **PARTITION BY**: the collation key of each item, as GROUP BY (weight
  columns, `mysql_weight()`, PAD SPACE keys, the value otherwise), so
  `'Paris'` and `'paris'` are one partition under `_ci`.
- **ORDER BY**: the keys of the query's ORDER BY (`order_key()`: weights
  for `_ci`, the PAD SPACE sort key, ENUM by index), with MySQL's NULL
  placement made explicit (`NULLS FIRST` ascending, `NULLS LAST`
  descending). Peers (RANK, DENSE_RANK, RANGE frames, CUME_DIST) are rows
  with equal keys, which is MySQL's notion of peers under the collation.
- **Frame**: printed as MySQL resolved it (units, both borders, the
  offsets as literals; `INTERVAL n unit` for RANGE on DATE / DATETIME /
  TIMESTAMP, computed as MySQL does: TIMESTAMP in the session time zone,
  like the other date functions).
- **Aggregates over a window** reuse the aggregate translation (exact SUM /
  AVG of DECIMAL with MySQL's scale, integer SUM as DECIMAL, the
  `duckdb_offload_float_aggregates` rule for FLOAT / DOUBLE), each inner
  aggregate call of that translation (`sum(...)`, `count(...)`) getting
  the same `OVER (...)`.
- **MIN / MAX of a `_ci` / PAD SPACE string over a window**: equal values
  spelled differently tie; the value shown follows
  `duckdb_grouped_spelling` (ANY: any spelling; STRICT: refused), as for
  MIN / MAX in a join.
- **LEAD / LAG with a default**: MySQL's result type comes from the
  expression and the default together (`Item_lead_lag`: the aggregated
  type of both). The default is converted as MySQL converts it, also when
  it is of another kind (a string for a number, a date for a number), so
  the result is InnoDB's (revised 2026-12-04 with Marco, coverage rule:
  first version refused another kind). Any case found in 1c that cannot be
  made exact is shown to Marco before it is refused.
- **NTILE(n)**: n a positive integer constant or parameter, as MySQL
  requires.
- **Result types**: ROW_NUMBER, RANK, DENSE_RANK, NTILE, COUNT as BIGINT
  (UNSIGNED where MySQL declares it), PERCENT_RANK and CUME_DIST as
  DOUBLE, read back as for the other expressions (`output_kind()`).

#### Ties

ROW_NUMBER, FIRST_VALUE, LAST_VALUE, NTH_VALUE, LEAD / LAG over rows that
tie in the window's ORDER BY are not defined by SQL: MySQL's answer
depends on its sort, DuckDB's on its own. Both are correct, as for the
spelling of a group. The tests compare with an ORDER BY that has no ties
(ending with the primary key), and check the tied case by values that do
not depend on the order (counts, sums over the whole partition).

#### Steps

| Step | Content | Test |
|---|---|---|
| 1a | The window specification (PARTITION BY / ORDER BY keys, frames, named and inherited windows), ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE | `offload_window` |
| 1b | Aggregates over a window (COUNT, SUM, AVG exact, MIN / MAX, BIT, STD / VARIANCE), windows after GROUP BY, in ORDER BY | `offload_window` |
| 1c | LEAD / LAG, FIRST_VALUE, LAST_VALUE, NTH_VALUE, RANGE with INTERVAL | `offload_window` |

Each against InnoDB on edge data (NULLs, `_ci` strings, DECIMAL, dates,
TIMESTAMP in a session zone, ties), TPC-H unchanged, and the sysbench-tpcc
analytic set extended with a few ranking queries.

#### Decisions for Marco

1. Windows printed inline from MySQL's resolved window (named windows and
   inheritance need no separate handling).
2. Ties in a window's ORDER BY: DuckDB's order among peers is accepted
   (as undefined as MySQL's); tests use orders without ties.
3. MIN / MAX of `_ci` strings over a window follow
   `duckdb_grouped_spelling`.
4. LEAD / LAG defaults of another type kind: converted with MySQL's type
   rules (revised 2026-12-04; first version: refused).
5. The order of steps 1a to 1c.

### Step 1a as implemented (2026-12-04)

- `aggregate()` hands every window function (`m_is_window_function`) to
  `window_function()`; the block-level refusal `window` is gone.
- `window_over()` prints `OVER (PARTITION BY ... ORDER BY ...)` from
  `Window::effective_partition_by()` / `effective_order_by()`:
  - PARTITION BY: `string_key()` for strings that are not RAW (weight
    column, `mysql_weight()`, PAD SPACE key), the value otherwise;
  - ORDER BY: `order_key()`, ENUM / SET by `enum_index()`, `ASC NULLS
    FIRST` / `DESC NULLS LAST`;
  - a JSON or spatial item: refused `json_or_geometry_in_window`.
- `window_function()`: `row_number()`, `rank()`, `dense_rank()`,
  `percent_rank()`, `cume_dist()` with the window; `ntile(n)` with n the
  value of a positive integer constant or parameter (`ntile_argument`
  otherwise); every other window function refused
  `window_function:<name>` until 1b / 1c. The frame is not printed: the
  ranking functions ignore it (MySQL and DuckDB).
- Test `offload_window` (23 queries against InnoDB, all run in DuckDB).
  `guard` used a window function as its example of a query DuckDB cannot
  run under FULL: now `GET_LOCK()`, and the window query runs.
- Measured on a release build, 300,000 rows (TUTORIAL 4.9): top two totals
  per region with RANK / DENSE_RANK / ROW_NUMBER over a GROUP BY 0.03 s
  (InnoDB 0.62 s); NTILE(4) per region 0.22 s (InnoDB 3.46 s).
- Found while writing the tutorial, not caused by windows, still refused
  (to cover under the coverage rule): `ROUND()` of a DOUBLE
  (`round_of_double`, e.g. `ROUND(PERCENT_RANK() OVER w, 4)`), and an ENUM
  column of a derived table in the outer ORDER BY
  (`enum_order_outside_base_table`). **Both covered 2026-12-11** (section
  "The two refusals from the tutorial").

### Step 1b as implemented (2026-12-04)

- `window_function()` sends COUNT, SUM, AVG, MIN, MAX over a window to
  `aggregate_call(s, over)`, the body of `aggregate()` with ` OVER (...)`
  after each aggregate call it prints (`sum(x) OVER w`, the exact AVG as
  `sum(x) OVER w` divided by `count(x) OVER w`, `arg_min(...) FILTER
  (...) OVER w`). A window aggregate does not count as an aggregate level,
  so the aggregates of the GROUP BY inside it are allowed.
- `window_over(w, true)` adds the frame from `Window::frame()` unless MySQL
  marks it `m_originally_absent` (the default frame, the same in DuckDB):
  ROWS / RANGE BETWEEN two borders (`window_border()`); an offset is a
  constant or parameter printed as a literal; RANGE with an offset only on
  one numeric ORDER BY item (`window_range_order` otherwise; MySQL refuses
  the other cases itself); INTERVAL offsets refused `window_interval`
  (1c); GROUPS and EXCLUDE, which MySQL refuses, `window_frame`.
- MIN / MAX of PAD / WEIGHT strings over a window: ANY prints `arg_min /
  arg_max` on the sort key, STRICT refuses `padded_min_max_in_window`.
- Three places where the server's plan hands a window function columns of
  its temporary tables instead of the statement's items:
  - an aggregate of the GROUP BY inside a window function (`SUM(SUM(x))
    OVER`): a column of the window's table named after the aggregate's
    result column; `grouped_aggregate()` finds the aggregate among the
    block's items by that name (two different aggregates with one name:
    refused as before);
  - a column of the same table twice (`ws a JOIN ws b`):
    `source_column()` now picks the copy whose alias the column still
    names;
  - the weight of a `_ci` column through a temporary column
    (`weight_expr()`): mapped back with `source_column()`.
- Test `offload_window`: 39 queries against InnoDB, all run in DuckDB,
  plus a prepared statement with a frame offset as a parameter, MIN / MAX
  of `_ci` text under STRICT refused, LAG and FIRST_VALUE refused until
  1c.
- Measured on a release build, 300,000 rows (TUTORIAL 4.9): daily totals
  with a running total and a 7-day average 0.04 s (InnoDB 0.44 s); share
  of each customer in its region 0.09 s (InnoDB 0.65 s).
- BIT_AND / OR / XOR and STD / VARIANCE over a window come with item 6
  (those aggregates are not translated without a window either): through
  `aggregate_call()` they get the window form at the same time.

### Step 1c as implemented (2026-12-05)

- LEAD / LAG: `lead(v, n[, d]) OVER (...)` without frame; n the value of a
  non-negative integer constant or parameter (`lead_lag_offset`
  otherwise). DuckDB, like MySQL, gives the default only beyond the
  partition.
- `window_value()` converts the value and the default to the function's
  result type (MySQL types LEAD / LAG as IFNULL(expr, default),
  `Item_lead_lag::resolve_type`): numbers cast to the result's number type
  (BIGINT / UBIGINT, DECIMAL(p,s), DOUBLE); DATE / DATETIME / TIMESTAMP
  (in the session zone, `temporal_arg()`) cast to DATE or TIMESTAMP; in a
  text result integers and DECIMAL as `CAST(... AS VARCHAR)` (MySQL's
  text), DATE / DATETIME / TIMESTAMP without fractional seconds through
  `strftime`; ENUM / SET values as their text (the read-back accepts an
  ENUM / SET result from a window function, `output_kind()`). Refused
  `window_default_type`: a DOUBLE or fractional seconds as text (MySQL
  prints them its own way), TIME, YEAR, BIT mixed with another type, JSON.
  Decision 4 of the design note is met: every other pair is converted, and
  the test compares each with InnoDB.
- FIRST_VALUE / LAST_VALUE / NTH_VALUE(v, n) with the window and its frame;
  n a positive integer constant or parameter (`nth_value_argument`).
- RANGE with `INTERVAL n unit`: `window_over()` reads the frame before the
  ORDER BY keys; the single key is the value itself, a DATE as TIMESTAMP,
  a TIMESTAMP in the session zone (`local_timestamp()`, fixed offsets);
  the border `to_<unit>s(n)` (QUARTER as 3 months), units YEAR to
  MICROSECOND; two-unit intervals refused `window_interval_unit` (item 3).
- Columns handed to window functions through the plan's temporary tables,
  now mapped back in more cases (`source_column()`): a derived table's or
  view's column by the origin of its fields (database, table, column), a
  computed column of a derived table by the alias and name the query
  uses, and a merged derived table's alias through the query block's
  table list (`merge_underlying_list`), for a join of two derived tables
  over the same base table. Aggregates over a window (1b) gain the same
  cases.
- Test `offload_window`: 59 queries against InnoDB, all run in DuckDB,
  plus the parameter case and 5 refusals.
- Release build, 300,000 rows (TUTORIAL 4.9): day-over-day LAG 0.03 s
  (InnoDB 0.35 s), rolling week with RANGE INTERVAL 0.02 s (0.35 s), best
  and second customer per region with FIRST_VALUE / NTH_VALUE over a
  derived table 0.04 s (0.66 s).
- Item 1 is complete apart from JSON_ARRAYAGG / JSON_OBJECTAGG over a
  window (with item 11) and two-unit intervals (with item 3).

### Item 3: TIMESTAMPDIFF, STR_TO_DATE, intervals (design note, 2026-12-05, agreed by Marco the same day)

#### TIMESTAMPDIFF(unit, a, b)

MySQL (`Item_func_timestamp_diff::val_int`): both arguments as DATETIME
(DATE at midnight, TIMESTAMP in the session time zone, a string constant
parsed by MySQL); NULL if either is NULL or not a valid date (the copies
hold no zero or invalid dates: the load refuses them).

- MICROSECOND to WEEK: the difference in microseconds, truncated toward
  zero to whole units (`seconds / 86400 / 7` for WEEK).
- MONTH, QUARTER, YEAR: complete months by MySQL's own algorithm: from the
  earlier to the later value, months = 12 x years + month difference,
  minus 1 when the later day of month is smaller, or the same day with an
  earlier time of day; QUARTER and YEAR are months / 3 and months / 12,
  truncated; the sign of the difference applied at the end.
- DuckDB's `date_diff` counts boundaries crossed and its `date_sub`
  counts complete parts with its own end-of-month rule; neither is
  MySQL's (checked in DuckDB v2.0.0, 2026-12-05):

  | From, to | MySQL TIMESTAMPDIFF(MONTH) | DuckDB date_diff | DuckDB date_sub |
  |---|---|---|---|
  | 2024-01-31, 2024-02-01 | 0 | 1 | - |
  | 2024-01-31, 2024-02-29 | 0 | - | 1 |
  | 2024-03-31, 2025-02-28 | 10 | - | 11 |

Proposal: written out in SQL, exactly MySQL's algorithm: the microsecond
difference (`epoch_us(b) - epoch_us(a)`) for the small units; for months
`year()`, `month()`, `day()`, the time of day and the microseconds of both
values, ordered by the sign, in one CASE expression. No new function.
Refused: TIME arguments (MySQL puts them on the current date), strings
that are not constants.

#### STR_TO_DATE(str, format)

MySQL (`Item_func_str_to_temporal`, `extract_date_time()`, 311 lines):
its own lenient parser (`'2024-1-5'` matches `%Y-%m-%d`, English month
and day names, `%U %u %V %v %X %x %j` week and day-of-year codes, `%p`,
literal characters, trailing text ignored with a warning); the result
type from a constant format (DATE with date codes only, TIME with time
codes only, DATETIME with both; DATETIME when the format is not a
constant); NULL with a warning for a value that does not parse, or a zero
date under NO_ZERO_DATE / NO_ZERO_IN_DATE. DuckDB's `strptime` is strict
and its codes differ: not usable.

Proposal: as `mysql_like()` / `mysql_locate()`, a function registered in
DuckDB, `mysql_str_to_date(str, format, result_type, sql_mode_flags)`,
running a port of `extract_date_time()` and `date_should_be_null()` in
the plugin (`duckdb_mysql_functions.cc`; MySQL's code, GPL like the
plugin, credited in the comment), returning DATE, TIMESTAMP or the
microseconds of a TIME as the result type asks. Any format, constant or a
column. The session's `sql_mode` flags are passed as a constant, so the
NULL rules are the session's.

#### Intervals of two units and non-integer values

`DATE_ADD(d, INTERVAL '1:30' HOUR_MINUTE)`, `INTERVAL '1-6' YEAR_MONTH`,
`INTERVAL 1.5 DAY`, `INTERVAL '2' DAY` (and the same in window frames)
are refused today: only an integer count of one unit is translated.

Proposal: for a constant interval (literal, parameter, user variable),
MySQL's own `get_interval_value()` computes its parts (years, months,
days, hours, minutes, seconds, microseconds, sign) with MySQL's parsing
and rounding; the plugin adds them as MySQL's `date_add_interval()` does:
YEAR / QUARTER / MONTH / YEAR_MONTH as a number of months (clamped to the
month's end), every other unit as one exact number of microseconds. A
non-constant interval keeps today's rule (an integer column of one unit),
otherwise refused.

#### Warnings (decided with Marco: raised, not dropped)

MySQL raises warnings where these functions give NULL or cut a value (a
string that does not parse, trailing text, a date out of range). The
offloaded query raises them too:

- A warning registry in the plugin: the functions registered in DuckDB
  learn their DuckDB connection when they are bound
  (`duckdb_scalar_function_get_client_context`,
  `duckdb_client_context_get_connection_id`) and record each warning
  under it, with MySQL's code and text and the value (`1292 Truncated
  incorrect date value: '2024-1-5 garbage'`, `1411 Incorrect datetime
  value ... for function str_to_date`, `1441 Datetime function: datetime
  field overflow`). One map keyed by connection, under a mutex (no
  `thread_local`).
- When the statement ends, the plugin pushes them to the client's
  session with MySQL's codes, up to `max_error_count`, as the DECIMAL
  rounding warnings already are; `SHOW WARNINGS` shows them.
- The error log gets one line per statement that raised warnings (the
  event, not each warning), at Note level (shown with
  `log_error_verbosity = 3`): the count and the first warning.
- Documented differences: with several warnings their order can differ
  from InnoDB's (DuckDB reads rows in parallel); beyond `max_error_count`
  the warnings kept can be other rows' (the same total); MySQL raises a
  warning each time its plan evaluates the expression (twice per row in
  GROUP BY, found in 3c), DuckDB once per row.
- DATE_ADD beyond year 9999, silent today, raises MySQL's 1441 through the
  same registry.
- The registry is built in step 3a (DATE_ADD overflow as its first user)
  and serves 3b, 3c and later functions refused today only because of
  their warnings.

#### Steps

| Step | Content | Test |
|---|---|---|
| 3a | TIMESTAMPDIFF, every unit, DATE / DATETIME / TIMESTAMP (session zone), month-end and time-of-day edges, negative differences; the warning registry, DATE_ADD overflow warnings | `offload_date_fn` (new) |
| 3b | Constant intervals of any unit through `get_interval_value()`: DATE_ADD / DATE_SUB / ADDDATE / SUBDATE / TIMESTAMPADD and `+ INTERVAL`, window frames | `offload_date_fn`, `offload_window` |
| 3c | STR_TO_DATE through `mysql_str_to_date()`: every format code, lenient input, week codes, TIME results, NULL rules per sql_mode | `offload_date_fn` |

#### Decisions for Marco

1. TIMESTAMPDIFF written out in SQL with MySQL's algorithm (not DuckDB's
   date_diff / date_sub).
2. STR_TO_DATE through a port of MySQL's parser registered in DuckDB.
3. Constant intervals of any unit through MySQL's `get_interval_value()`.
4. Warnings raised as MySQL raises them (client warnings with MySQL's
   codes, one Note line per statement in the error log), differences in
   order and beyond max_error_count documented. (First proposal, warnings
   dropped: rejected by Marco.)
5. The order 3a, 3b, 3c.

### Step 3a as implemented (2026-12-05)

- TIMESTAMPDIFF in `function()`: both arguments as TIMESTAMP (DATE /
  DATETIME / TIMESTAMP through `temporal_arg()`, the session zone for
  TIMESTAMP; another constant through MySQL's own reading,
  `typed_literal()`); WEEK to MICROSECOND as `sign(us) * (abs(us) //
  unit)` with `us = epoch_us(b) - epoch_us(a)`; MONTH / QUARTER / YEAR as
  MySQL's algorithm over `least()` / `greatest()` of the two values
  (year, month, day, seconds of the day, microseconds), the sign at the
  end. TIME arguments and non-constant strings refused
  (`timestampdiff_argument`).
- Warning registry (`duckdb_mysql_functions.cc`): `mysql_warning(code,
  message)`, volatile, with a bind callback that keeps the DuckDB
  connection id (`duckdb_scalar_function_get_client_context`); a map of
  connection id to warnings (at most 65535 texts kept, all counted) under
  a mutex; a bind-data copy callback, since DuckDB copies expressions
  (a filter pushed down): without it the copy had no bind data and the
  server crashed (found by the full suite on `offload_functions`, fixed
  before commit, and tested with a WHERE in `offload_date_fn`).
  `duckdb_offload.cc` clears the connection's warnings at each
  run (`start_warnings()`), and after the rows are sent pushes them to the
  session with MySQL's codes and texts (`push_warnings()`: the kept ones,
  then the remainder counted) and writes one Note line to the error log.
- DATE_ADD beyond year 9999 (and before year 0): `CAST(mysql_warning(1441,
  'Datetime function: datetime field overflow') AS ...)` in the THEN
  branch, so the warning is raised for each such row, as MySQL; the text
  formatted from MySQL's own message (`ER_THD_NONCONST`).
- Test `offload_date_fn` (new): 6 queries against InnoDB (every unit,
  month ends, leap days, time-of-day and microsecond ties, negative
  differences, DATE with DATETIME, string constants, WHERE / GROUP BY,
  TIMESTAMP in a +05:30 session), a TIME argument refused, and the DATE_ADD
  overflow warnings compared with InnoDB's (`SHOW WARNINGS`,
  `@@warning_count`, in the select list and in a WHERE, no warning without
  overflow).
- Release build, 300,000 rows (TUTORIAL 4.10): orders in 30-day age
  buckets with TIMESTAMPDIFF 0.02 s (InnoDB 0.39 s).

### Step 3b as implemented (2026-12-06)

- `interval_sql()`: a constant interval read by MySQL's own
  `get_interval_value()` (its parsing of two-unit strings, its rounding of
  1.5 DAY, 1.5 SECOND as 1 s + 500000 us), printed as MySQL's
  `date_add_interval()` adds it: `to_months(+/-n)` for YEAR / QUARTER /
  MONTH / YEAR_MONTH, `to_days(+/-n)` for DAY / WEEK, `to_microseconds(+/-n)`
  for every other unit. A NULL interval gives a typed NULL. Refused: a
  value MySQL reads with a warning (`interval_value_with_warning`: the
  session's condition count is compared around the call; MySQL would raise
  it for each row), parts beyond MySQL's limits (`interval_out_of_range`).
  The warning from a refused value does not stay on the session: when the
  query falls back, InnoDB's run shows exactly its own (checked).
- DATE_ADD / DATE_SUB / ADDDATE / SUBDATE / TIMESTAMPADD / `+- INTERVAL`:
  a constant interval of any unit through `interval_sql()`; a column keeps
  the one-unit integer rule. The year range check and warning 1441 of 3a
  apply.
- Window frames: `window_border()` uses `interval_sql()` for INTERVAL
  borders (two units, non-integer values); the `window_interval_unit`
  refusal is gone.
- Tests: `offload_date_fn` 7 more queries against InnoDB (every two-unit
  unit, negative intervals, non-integer and string values, a DATE with time
  units, TIMESTAMPADD, YEAR_MONTH clamping, a NULL interval, in a WHERE),
  a parameter as the interval, the overflow with YEAR_MONTH and its
  warning, an interval read with a warning refused; `offload_window`: the
  former refusal of `'1:30' HOUR_MINUTE` is now a comparison (with DAY_HOUR,
  1.5 DAY, YEAR_MONTH frames); `offload_functions` and the manual list
  `offload_queries/duckdb_offload_fn_refusals.sql`: the same case moved
  from the refusals to the compared queries (found by the full suite).

### Step 3c as implemented (2026-12-07)

- `mysql_str_to_date(str, format, type, flags, msg_wrong, msg_trunc)` ->
  TIMESTAMP and `mysql_str_to_time(...)` -> BIGINT (TIME microseconds),
  registered in DuckDB (volatile, NULLs handled inside, the connection
  from bind as `mysql_warning()`), run a port of MySQL's
  `extract_date_time()` (sql/item_timefunc.cc, GPL v2) that calls MySQL's
  own helpers (`check_word` with the English locale, `my_strtoll10`,
  `year_2000_handling`, `calc_daynr`, `calc_weekday`,
  `get_date_from_daynr`, `check_date`, `check_datetime_range`), and
  `date_should_be_null()`. Its two warnings (1411 at `err`, 1292 for
  trailing text) go to the registry, formatted with MySQL's own message
  templates passed by the generator (`ER_THD_NONCONST`, the session's
  language).
- Generator: the result type from MySQL (`data_type()`: DATE, DATETIME,
  TIME); the flags of MySQL's `eval_flags()` from the session's
  `sql_mode`; DATE as `CAST(... AS DATE)`. Refused: DATE / DATETIME
  results when `sql_mode` lacks NO_ZERO_DATE or NO_ZERO_IN_DATE
  (`str_to_date_zero_dates`: zero dates cannot exist in DuckDB), strings
  of other character sets than utf8mb4 / utf8mb3 / ascii / binary
  (`str_to_date_charset`); an integer first argument as its digits.
- The select list's read-back accepts a TIME result from STR_TO_DATE.
- Test `offload_date_fn`: 18 strings (lenient input, English names, `%D`,
  `%r %T %p`, `%f`, week codes, `%j`, trailing text, invalid dates, a
  month 13, a zero date, empty, NULL), 5 queries against InnoDB (constant
  formats of each result type, a format per row, an integer argument, in
  WHERE / GROUP BY), the warnings compared (`@@warning_count` for the
  table: 8 and 8; `SHOW WARNINGS` row by row: the same codes and texts),
  the zero-date `sql_mode` refused.
- Measured (release build, 300,000 rows, TUTORIAL 4.10): month totals of
  dates imported as text 0.15 s (InnoDB 0.46 s). Found there: InnoDB raised
  600 warnings for 300 rows with trailing text, DuckDB 300: MySQL's plan
  evaluates an expression in GROUP BY twice per row; with
  `COUNT(STR_TO_DATE(...))` both raise 300. Documented as the third
  difference of the warnings (with their order and max_error_count): the
  rows are the same, DuckDB counts once per row.
- Item 3 is complete.

### Item 6: GROUP_CONCAT, STDDEV / VARIANCE, BIT_AND / OR / XOR (design note, 2026-12-07, agreed by Marco the same day)

Read in MySQL 9.7's code (`sql/item_sum.cc`, `item_sum.h`).

#### BIT_AND, BIT_OR, BIT_XOR

MySQL: the result is BIGINT UNSIGNED; NULLs ignored; on no row (or only
NULLs) BIT_AND gives 18446744073709551615 (all bits set), BIT_OR and
BIT_XOR 0; integer arguments as their 64 bits (a negative value is its
two's complement); DECIMAL rounded to an integer first; binary strings
bit by bit as strings (MySQL 8). DuckDB: `bit_and / bit_or / bit_xor` on
integers, NULL on no row.

Proposal: `coalesce(bit_and(CAST(x AS UBIGINT-by-bits)), 18446744073709551615)`
(and 0 for OR / XOR), the cast keeping the bits of a negative value;
DECIMAL rounded half away from zero as MySQL, then cast. Over a window
too (through `aggregate_call()`). Refused: DOUBLE arguments (MySQL's
rounding of a DOUBLE to an integer to verify first), binary string
arguments (bitwise on byte strings: DuckDB has it only for BIT strings).

#### STD / STDDEV / STDDEV_POP / STDDEV_SAMP, VARIANCE / VAR_POP / VAR_SAMP

MySQL: DOUBLE, computed in floating point with a running mean and sum of
squares (and an inverse step for moving window frames); NULL for no row,
and for the sample forms with one row. DuckDB: `stddev_pop`, `stddev_samp`,
`var_pop`, `var_samp`, also in DOUBLE with its own running algorithm and
parallel merge.

Proposal: translated, under the rule we already have for SUM / AVG of
FLOAT / DOUBLE (`duckdb_offload_float_aggregates`: APPROXIMATE, the
default, runs them in DuckDB with possibly different last digits; REFUSE
keeps them on InnoDB), since the result is floating point in both
engines whatever the argument type. Over a window too.

#### GROUP_CONCAT([DISTINCT] expr [ORDER BY ...] [SEPARATOR s])

MySQL:
- the values as text (numbers and dates as MySQL prints them), NULLs
  skipped, NULL when every value is NULL;
- DISTINCT and ORDER BY under the collation (`'Paris'` and `'paris'` one
  value under `_ci`; ORDER BY by weight), separator `,` by default;
- the result is cut at `group_concat_max_len` bytes (default 1024!) at a
  character boundary, with warning 1260 "Row %u was cut by GROUP_CONCAT()"
  once per cut group, where %u is a counter of the values MySQL has
  concatenated so far in the whole statement: its number depends on the
  order in which the plan meets the rows;
- the result type VARCHAR, or a BLOB / TEXT when `group_concat_max_len`
  is above 512 (in characters of the result).
- Not a window function in MySQL.

DuckDB: `string_agg(x, sep ORDER BY ...)`, `DISTINCT` on bytes, no length
limit.

Proposal:
- `string_agg(text, separator ORDER BY keys)` with the values as text
  through the same rules as CONCAT (integers, DECIMAL with its scale,
  DATE, DATETIME / TIMESTAMP without fractional seconds; DOUBLE and
  fractional seconds refused, MySQL prints them its own way);
- DISTINCT on the collation keys (the 2c machinery: `DISTINCT ON` the
  weight, the spelling shown follows `duckdb_grouped_spelling`) and
  ORDER BY on the sort keys (`order_key()`, NULL placement as MySQL);
- the cut done as MySQL: a function registered in DuckDB,
  `mysql_group_concat_cut(text, max_len)`, cutting at
  `group_concat_max_len` bytes on a UTF-8 character boundary and
  recording warning 1260 in the registry (one per cut group, as MySQL);
  the result's character set must be utf8mb4 / utf8mb3 / ascii (MySQL
  counts bytes in it; the copy is UTF-8), others refused;
- the number in the warning's text cannot be MySQL's (it counts rows in
  MySQL's processing order): we give the number of values in the cut
  group, and document it, as the order of warnings.

#### Order without ORDER BY

SQL leaves the order of GROUP_CONCAT without ORDER BY undefined, as the
order of rows that tie in a window. InnoDB usually concatenates in the
order it reads (primary key order for a scan), DuckDB in parallel
chunks. Two choices:
- (a) as for ties and spellings: `duckdb_grouped_spelling = ANY` gives
  DuckDB's order (same values, maybe another order); STRICT refuses
  GROUP_CONCAT without ORDER BY;
- (b) without ORDER BY, order by the table's primary key when the query
  has one table (InnoDB's order in a plain scan, but not guaranteed:
  MySQL may read through a secondary index), else as (a).

Proposal: (b), with (a)'s rule where (b) cannot apply.

#### Steps

| Step | Content | Test |
|---|---|---|
| 6a | BIT_AND / OR / XOR, STD / VARIANCE family, grouped and over a window | `offload_aggregates` (new) |
| 6b | GROUP_CONCAT: text of values, DISTINCT and ORDER BY on collation keys, separator, the cut and warning 1260, order without ORDER BY | `offload_aggregates` |

#### Decisions for Marco

1. BIT_*: integers and DECIMAL as MySQL; DOUBLE and binary strings
   refused for now (reasons above).
2. STD / VARIANCE under `duckdb_offload_float_aggregates` (approximate
   last digits accepted by default, as SUM / AVG of DOUBLE).
3. GROUP_CONCAT cut at `group_concat_max_len` with warning 1260, its row
   number not MySQL's (documented).
4. GROUP_CONCAT without ORDER BY: (b) primary key order on one table,
   otherwise as `duckdb_grouped_spelling` (ANY: DuckDB's order, STRICT:
   refused).
5. The order 6a, 6b.

### Step 6a as implemented (2026-12-07)

- `aggregate_call()`: STD_FUNC / VARIANCE_FUNC as `stddev_pop`,
  `stddev_samp`, `var_pop`, `var_samp` of `CAST(x AS DOUBLE)` (sample or
  population from MySQL's `func_name()`), refused under
  `duckdb_offload_float_aggregates = REFUSE`, strings, dates and special
  columns refused; SUM_BIT_FUNC as `bit_and / bit_or / bit_xor`: unsigned
  integers as UBIGINT, signed ones combined as BIGINT and read back as
  unsigned (two's complement through HUGEINT), DECIMAL as `round()` then
  BIGINT (more than 18 integer digits refused), the empty group's value
  through `coalesce` (all bits for BIT_AND, 0 otherwise). DOUBLE,
  strings, ENUM / SET / TIME / JSON refused.
- `window_function()`: the same over a window, with frames.
- Test `offload_aggregates` (new): 8 queries against InnoDB (signed,
  unsigned with the maximum, DECIMAL 2.50 / -2.50, BIT columns, no row,
  only NULLs, window forms, the STD / VARIANCE family grouped and over a
  window on data exact in binary: groups of 2, 4 and 8 rows, so the
  floating point results must be identical), DOUBLE and string BIT_*
  arguments refused, STD refused under REFUSE.

### Step 6b as implemented (2026-12-07)

- `aggregate()` sends GROUP_CONCAT to `group_concat()` (read through the
  public accessors `has_distinct()`, `get_separator_str()`,
  `get_group_concat_max_len()`, `get_order_array()`; the arguments are
  the fields, then the ORDER BY items). The fields' text through
  `concat_text()`, factored out of CONCAT.
- Without DISTINCT: `string_agg(text, sep ORDER BY keys [, primary key])`;
  no ORDER BY with several tables: DuckDB's order under ANY,
  `group_concat_order` under STRICT.
- DISTINCT (read in MySQL: a unique filter keyed by the fields with
  `Field::cmp`, the first row met kept, walked in key order without ORDER
  BY): `list_sort(list(DISTINCT struct_pack(k0 := key, ..., v := text))
  FILTER (WHERE text IS NOT NULL), 'ASC' | 'DESC')`, the keys the
  collation's equality keys; with `_ci` / PAD SPACE fields the first of
  each run of equal keys kept (`list_filter(..., lambda x, i: ...)`, DuckDB
  v2.0's lambda syntax), STRICT refused; then
  `array_to_string(list_transform(..., lambda x: x.v), sep)`. ORDER BY on
  the same fields in one direction accepted; otherwise
  `group_concat_distinct_order`.
- The cut: `mysql_group_concat_cut(text, values, max_len, message)`,
  registered in DuckDB (volatile, connection from bind): at max_len bytes
  on a UTF-8 boundary, warning 1260 recorded with the count of values of
  the group (MySQL's counter runs over the statement in its reading
  order: rows identical, warning count identical, the numbers differ,
  documented).
- Result character sets other than utf8mb4 / utf8mb3 / ascii refused
  (`group_concat_charset`).
- Known gap, found by the test: a self-join (`gc a JOIN gc b`) where the
  aggregate reads a column of both copies is refused, as before: the
  server materializes the join for GROUP BY, and its temporary column
  carries the table name, not the alias, and no link to the original
  column (checked: no result field recorded). A join of two different
  tables works. **Closed by 7c (2026-12-10)**: the column is now traced
  through the temporary table's copy list (`temp_table_source()`);
  `offload_aggregates` compares it with InnoDB.
- Test `offload_aggregates`: 10 more queries against InnoDB (numbers,
  `_bin` text, DECIMAL, dates, separators, ORDER BY with ENUM, several
  fields, DISTINCT on numbers / `_bin` / several fields, DISTINCT on `_ci`
  text compared case-insensitively, no row, only NULLs, a join), the cut
  at 12 bytes (`Köln,Málag`: a character boundary) with the warning count
  compared (3 and 3), the refusals.
- Release build, 300,000 rows (TUTORIAL 4.11): last orders per customer
  0.02 s (InnoDB 0.17 s); statuses, BIT_OR, STDDEV_POP, VAR_SAMP per
  region 0.05 s (InnoDB 0.68 s), the floating point results differing from
  the 14th significant digit (InnoDB's own regions, the same data, differ
  among themselves there too).
- Item 6 is complete (JSON_ARRAYAGG / JSON_OBJECTAGG with item 11).

### Item 5: ROLLUP and GROUPING() (design note, 2026-12-07, agreed by Marco 2026-12-08)

#### What MySQL 9.7 accepts (checked on the release build)

- `GROUP BY a, b WITH ROLLUP` and `GROUP BY ROLLUP(a, b)`, with
  `GROUPING(col, ...)` in the select list, HAVING and ORDER BY, and ORDER
  BY / LIMIT on the result.
- `CUBE(...)` and `GROUPING SETS (...)`: error 6033 "'CUBE' is not
  supported" on InnoDB. Correction found while testing (2026-12-08): 6033
  is `ER_CANNOT_EXECUTE_IN_PRIMARY`; MySQL 9.7 runs them only in a
  secondary engine (HeatWave does). They do reach the plugin; DuckDB has
  both. Proposed as step 5b (below).
- Today every ROLLUP query is refused by the plugin (`rollup`).

#### MySQL's result (checked: InnoDB, the same queries)

- The detail rows, then for each level the subtotal rows (the rolled-up
  columns NULL, `GROUPING(col)` 1), and the grand total.
- Without ORDER BY the rows come sorted by the grouping keys, ascending
  under the collation, real NULL keys first; each subtotal right after its
  group, the grand total last:

  ```
  k     j     s   GROUPING(k) GROUPING(j)
  NULL  NULL  6   0 0     <- real NULL k and j
  NULL  1     2   0 0
  NULL  NULL  8   0 1     <- subtotal of k = NULL
  a     NULL  3   0 0
  a     1     5   0 0
  a     NULL  8   0 1
  B     1     4   0 0     <- 'B' and 'b' one value of k under _ai_ci ...
  b     2     1   0 0
  b     NULL  5   0 1     <- ... their subtotal, one spelling
  NULL  NULL  21  1 1     <- grand total
  ```

- With ORDER BY: that order, rows with equal ORDER BY keys keeping it
  (`ORDER BY k`: the real NULL group 8 before the grand total 21, both
  NULL).
- `GROUPING(a, b)` is a bitmask, `a` the high bit, as in the standard and
  DuckDB.

#### Translation

- `GROUP BY ROLLUP(<keys>)` with the keys of GROUP BY (weight columns,
  `mysql_weight()`, PAD SPACE keys), so `'b'` and `'B'` roll up together
  under `_ci`; the value shown for a grouped `_ci` / PAD SPACE column
  follows `duckdb_grouped_spelling` (ANY: one of the spellings; STRICT:
  checked or refused), as for plain GROUP BY.
- `GROUPING(col, ...)` as DuckDB's `grouping(<the same keys>)` (DuckDB
  requires the grouping expressions themselves).
- MySQL's rollup items (the group columns wrapped for the rollup rows,
  the aggregates switched per level) unwrapped to the statement's own
  expressions.
- Order: without ORDER BY, `ORDER BY grouping(k1), k1 ASC NULLS FIRST,
  grouping(k2), k2 ASC NULLS FIRST, ...` (MySQL's order above); with
  ORDER BY, the user's keys followed by the same list as the tie-break.
- The rest as today: DISTINCT aggregates, HAVING, LIMIT, joins.

#### Decisions for Marco

1. Scope: ROLLUP and GROUPING() (CUBE and GROUPING SETS: see the
   correction above and step 5b).
2. The order of MySQL without ORDER BY reproduced (sorted keys, subtotal
   after its group, grand total last), and kept as the tie-break after a
   user ORDER BY.
3. Grouped `_ci` spellings in subtotal rows follow `duckdb_grouped_spelling`.
4. One step, test `offload_rollup` (new): keys of every kind (NULLs,
   `_ci`, PAD SPACE, ENUM, dates), one to three levels, GROUPING() in each
   clause, HAVING, ORDER BY, LIMIT, DISTINCT aggregates, joins, compared
   with InnoDB.

### Item 5 (ROLLUP) as implemented (2026-12-08)

- `block_sql()`: `ROLLUP_TYPE` accepted; the GROUP BY items unwrapped from
  MySQL's `Item_rollup_group_item` (as often as wrapped: twice in HAVING);
  each item's grouping key recorded (`Block::group_keys`) by one helper
  for every branch of the GROUP BY loop; `GROUP BY ROLLUP(<keys>)`; the
  order `grouping(k1), k1 ASC NULLS FIRST, ...` (an ENUM / SET by
  `min(<its index>)`, the same for the group) as ORDER BY, or appended
  after the user's ORDER BY as its tie-break.
- `function()`: `rollup_group_item` as `CASE WHEN grouping(key) = 1 THEN
  NULL ELSE <value> END` (the value through the usual grouped-column
  path: `any_value` / the grouped spelling rule); `grouping` as
  `grouping(<keys>)`; both exempt from the special-column rule (they only
  pass a column through). `rollup_key()` finds the key, also for a column
  the server hands through its temporary table (`source_column()`).
- `aggregate()`: `Item_rollup_sum_switcher` unwrapped (`unwrap_sum()`):
  DuckDB computes every level itself.
- STRICT with a grouped `_ci` / PAD SPACE key: refused
  (`grouped_string_value_in_rollup`).
- Test `offload_rollup` (new): 15 queries against InnoDB, most without
  ORDER BY so MySQL's order is compared too (numbers, dates, YEAR() /
  MONTH() keys, three levels, COUNT(DISTINCT), GROUPING() in the select
  list / HAVING / ORDER BY, ORDER BY ties, LIMIT, ENUM by index, a join,
  `_ci` and PAD SPACE keys compared case-insensitively), the STRICT
  refusal, CUBE / GROUPING SETS: 6033 on InnoDB, refused in DuckDB.
- Release build, 300,000 rows (TUTORIAL 4.12): two levels with GROUPING()
  0.03 s (InnoDB 0.57 s).
- Fixed before the commit, found by the windmills_htap benchmark
  (2026-12-08, report a4 different from InnoDB): over a join MySQL may
  copy the joined rows into a temporary table and hand the select list,
  HAVING and ORDER BY plain columns instead of `rollup_group_item`; a
  subtotal row showed a value where MySQL shows NULL. Now every grouped
  column outside an aggregate of a ROLLUP block is wrapped the same way
  (`expr()`, also through `source_column()`). In such a plan an ENUM / SET
  key sorts by index or by string depending on the plan
  (`mysql-quirks.md`): refused unless the query's ORDER BY names it
  (`enum_key_in_rollup_over_join`, the plan read from the access path:
  STREAM / MATERIALIZE under the rollup's sort). ORDER BY a grouped ENUM /
  SET sorts its string (MySQL sorts the rollup's output), another ENUM /
  SET in ORDER BY is refused (`enum_order_in_rollup`). Seven more
  queries in `offload_rollup` (joins, ENUM ORDER BY, the refused shape
  compared with InnoDB).

### The two refusals from the tutorial, as implemented (2026-12-11)

- ROUND of a DOUBLE / FLOAT: MySQL's `my_double_round()`: `rint(v *
  10^d) / 10^d` (`d < 0`: `rint(v / 10^d) * 10^d`), the value itself
  when the product is not finite or `d >= 309`, 0 when `d <= -309`. rint
  (half to even) written with operations exact on doubles: a fraction of
  exactly .5 (`abs(x - trunc(x)) = 0.5`) goes to `2 * round(x / 2)`, any
  other to `round(x)`; DuckDB's own rounding functions are not relied
  on. 10^d as the double literal `1e<d>`, as MySQL's table of powers.
  NULL digits give NULL. Compared on halves, 2.675, 1.005, -0.0, 1e+-300,
  subnormals, d from -400 to 400, FLOAT, AVG / STD, PERCENT_RANK.
- An ENUM / SET column of a derived table or CTE ordered outside:
  measured, MySQL's materialized copy keeps the ENUM type and sorts by the
  index (a UNION result sorts by the string, already handled). A simple
  derived block now exports, for a plain ENUM / SET column, its index
  column `__n_<name>` (`min()` when grouped; `TableInfo::indexes`), and
  `enum_index()` uses it. An ENUM computed by an expression (`MIN(e)`)
  stays refused (its order in MySQL not measured).
- Test `offload_round_enum` (new).

With these, the DWL-09 Beta items are done: 1 to 6 and 13, and the gaps
G1 to G6 found by windmills_htap. Items 7 to 12 are GA.

### Item 4 (named time zones) as implemented (2026-12-10)

- `mysql_local_time(ts TIMESTAMP, zone UBIGINT) -> TIMESTAMP` (new, in
  `duckdb_mysql_functions`): the zone's own `Time_zone::gmt_sec_to_TIME()`,
  as MySQL converts a TIMESTAMP for the session; microseconds kept.
  `time_zone_id()` hands DuckDB an id for the session's zone object
  (MySQL keeps its zone objects until shutdown; a registry under a mutex,
  the same zone always the same id). The call only reads the zone, as
  MySQL's sessions do concurrently.
- `local_timestamp()`: UTC and fixed offsets keep the added offset; any
  other zone (named, SYSTEM with daylight saving) uses
  `mysql_local_time()` instead of the refusal
  `timestamp_function_time_zone`.
- Compared with InnoDB on the release build: Europe/Rome,
  America/New_York, SYSTEM (CET), Australia/Lord_Howe (half-hour DST),
  right/Europe/Paris (leap seconds), fixed offsets; values on both sides of
  the transitions; DATE, HOUR, MINUTE, DATE_FORMAT with microseconds,
  DAYOFWEEK, GROUP BY DATE / HOUR, TIMESTAMPDIFF, DATE_ADD, CAST AS DATE.
  Cost: 1.4 M rows, `GROUP BY DATE(ts), HOUR(ts)`: 0.08 to 0.10 s against
  0.07 to 0.09 s with a fixed offset (InnoDB 1.37 s).
- Test `offload_time_zone` (new): the zones MTR loads (MET,
  Europe/Moscow, leap/Europe/Moscow, Japan) and a fixed offset.

### Step 7c (expressions in MySQL's temporary tables) as implemented (2026-12-10)

- MySQL computes some expressions into a temporary table and hands the
  next steps a column of it: the rows copied (STREAM) before a ROLLUP's
  sort, a window's input over a join, a window function's result used
  twice in one expression. The generator traced back only plain columns
  (`source_column()`); such a column was refused
  (`outer_or_other_table_column`).
- `temp_table_source()` (new): walks the access paths of the block and
  of the enclosing ones (STREAM, WINDOW, TEMPTABLE_AGGREGATE,
  MATERIALIZE operands) and looks the column up in each
  `Temp_table_param::items_to_copy` (expression, result field); the
  expression is printed in its place. Used by `expr()` after the plain
  column and grouped-aggregate traces, and by `weight_expr()`. A column
  it cannot find stays refused.
- Test `offload_temp_expr` (new); the minimal forms of G4 to G6 and the
  benchmark's reports cq2 (G4), a8 (G5) and m3 (G6) compared on the
  release build.
- windmills_htap after 7a to 7c (small set, release build): 25 of 25
  requests and reports identical to InnoDB (cq2 and a4 with an ORDER BY
  naming their ENUM key, the ROLLUP-over-join rule); DuckDB 0.02 to
  0.13 s, InnoDB up to 3.3 s on the larger reports.

### Step 7b (simple CASE on an ENUM / SET) as implemented (2026-12-09)

- Measured on InnoDB: string WHEN values compare the ENUM / SET text under
  the CASE's collation (`'INDUSTRY'` matches `industry` under `_ai_ci`,
  `'business '` does not under NO PAD, `'X'` matches `'X '` under the
  PAD SPACE `utf8mb4_bin`); integer WHEN values compare the index /
  bitmask; mixed WHEN values compare each by its own type.
- `special_args()`: the operand of a simple CASE is left to the CASE
  branch. `function()` CASE_FUNC: an ENUM / SET operand with string WHEN
  values goes through the existing string path (keys under
  `compare_collation()`); with integer constants it is printed as
  `CASE <index> WHEN n ...` (`enum_index()`). Mixed WHEN values, other
  special columns (TIME, YEAR, BIT) as operand and an ENUM / SET as a
  THEN / ELSE value stay refused.
- Found on the way: after GROUP BY, a column that depends on the group (a
  primary key grouped) compared under a weight collation printed its
  weight column bare, a DuckDB binder error (a refusal: InnoDB answered),
  also for VARCHAR. `weight_expr()` now wraps it in `any_value()` (the
  weights are equal within the group). PAD SPACE keys already worked.
- Test `offload_case_enum` (new). windmills_htap cq1 and c3: identical to
  InnoDB (c3 0.085 s against 2.2 s, small set).

### Step 7a (YEAR as a number) as implemented (2026-12-09)

Agreed 2026-12-09 (G2, G3 below, and the subtraction rule).
- MySQL types YEAR and YEAR() BIGINT UNSIGNED (measured): `+`, `*`, `/`,
  `DIV`, `%` and unary minus run; a subtraction below 0 raises error 1690
  on the rows MySQL evaluates. A set operation's YEAR result column is
  sent zero-filled (`0000`) whichever operand comes first; `CAST(y AS
  CHAR)` and `CONCAT(y, '')` of a column zero-filled, of YEAR() not.
- `numeric()`: YEAR (column or expression) as its year number;
  `unsigned_column_max()`: a YEAR expression at most 9999, so `+` and
  `*` go through `unsigned_arith()` as a YEAR column does.
- `unsigned_minus()` (new): any unsigned integer subtraction computed in
  HUGEINT; a result outside 0..2^64-1 raises `kUnsignedRange` with
  MySQL's text of the expression (`print(QT_NO_DATA_EXPANSION)`, as
  `raise_numeric_overflow()`). The statement then runs first
  (materialized, as the grouped check): a marker sends it to InnoDB
  (`unsigned_out_of_range`), or, when it can only run in DuckDB (FULL),
  ends it with ER_DATA_OUT_OF_RANGE and that text.
- `output_kind()` / `make_holder()`: a YEAR `TYPE_HOLDER_ITEM` (set
  operation result) as a YEAR column (zero-filled holder).
- `cast()`: YEAR sources for SIGNED, UNSIGNED, DECIMAL, DOUBLE, CHAR (a
  column `lpad(.., 4, '0')`); CONCAT likewise; `special_args()` lets a
  YEAR column through to CAST and CONCAT. `CAST(... AS YEAR)` stays
  refused.
- Test `offload_year` (new). windmills_htap p2 and m2: identical to
  InnoDB (p2 0.065 s against 1.075 s, small set).

### Gaps found by windmills_htap (2026-12-08, to schedule)

The benchmark's 25 requests and reports, written as an analyst would,
without regard to the plugin: 19 run in DuckDB with results identical to
InnoDB's, six are refused (InnoDB answers under LIVE; FULL scope fails).
Each reduced to its smallest refused form:

| # | Construct | Refusal | Report |
|---|---|---|---|
| G1 | simple CASE on an ENUM / SET: `CASE kind WHEN 'industry' THEN ...` (the searched form `CASE WHEN kind = ...` runs) | `column_type_in_function:case` | cq1, c3 |
| G2 | arithmetic on YEAR(): `YEAR(d) - YEAR(e)`, `YEAR(d) - 2000` | `arithmetic_on_non_number` | p2 |
| G3 | YEAR() in a UNION ALL operand (`SELECT YEAR(since) ... UNION ALL SELECT YEAR(until) ...`) | `unsupported_result_type` | m2 |
| G4 | ROLLUP over a join with an aggregate of an expression across tables (`SUM(ct.share * cu.id)`) | `outer_or_other_table_column` | cq2 |
| G5 | a window function whose argument is an expression, over a join (`LAG(s.k + 1) OVER ...` with a JOIN) | `outer_or_other_table_column` | a8 |
| G6 | the same window function twice in one expression (`(p - LAG(p) OVER w) / LAG(p) OVER w`) | `outer_or_other_table_column` | m3 |

G2 and G3 probably share a cause (YEAR()'s type taken as a year, not a
number). G4 to G6 are columns of MySQL's temporary tables the generator
cannot trace back to the statement.

### Step 5b (CUBE and GROUPING SETS) as implemented (2026-12-11)

Agreed 2026-12-10 (order: ROLLUP's extended).
- `block_sql()`: CUBE_TYPE and GROUPING_SETS_TYPE handled as ROLLUP
  (`rollup` now means any of the three). `GROUP BY CUBE(<keys>)`;
  GROUPING SETS rebuilt from MySQL's own representation, the set bits of
  each GROUP BY element (`ORDER::grouping_set_info`, set i holds the
  elements whose bit i is set; `()` included).
- Order without ORDER BY: per key `grouping(key)`, the key, NULLs first;
  an ENUM / SET key by its index whatever the plan (no MySQL order to
  match, so the ROLLUP-over-join ENUM refusal does not apply: it would
  only make the query fail, InnoDB cannot answer).
- Test `offload_cube` (new) with `duckdb_compare_sets.inc` (new): each
  statement against its definition, a UNION ALL of plain GROUP BYs on
  InnoDB, rows compared sorted, then recorded in DuckDB's order (CUBE of
  two keys, CUBE over a join with HAVING GROUPING() and COUNT(DISTINCT),
  GROUPING SETS with `()`, a `_ci` key with a real NULL).
  `offload_rollup`: CUBE under FORCED runs.

### Step 5b (as proposed 2026-12-08): CUBE and GROUPING SETS

MySQL 9.7 parses `GROUP BY CUBE(...)` and `GROUP BY GROUPING SETS (...)`
and runs them only in a secondary engine: on InnoDB they fail with 6033.
DuckDB has both, with the same semantics (standard SQL). Proposal:
translate them as ROLLUP is translated (the keys of GROUP BY, GROUPING()
the same). Two points differ from ROLLUP:

1. No InnoDB reference: the tests compare with the equivalent UNION ALL of
   plain GROUP BY queries on InnoDB (one per grouping set, the other
   columns NULL), which is what the standard defines them as.
2. No MySQL order to reproduce without ORDER BY (InnoDB cannot run them):
   proposal, the order of ROLLUP's rule extended (by grouping() of each
   key, then the key), documented; or DuckDB's order.

### duckdb_grouped_spelling (decided 2026-12-02)

A grouped `_ci` or PAD SPACE string whose group holds values equal under
the collation but spelled differently (`'Paris'`, `'paris'`) has no
defined value in MySQL either: it shows the first row it meets, which
depends on its plan. Until now the plugin refused such queries (InnoDB
answered), to stay byte for byte equal to InnoDB. Marco's decision: serve
as much as possible from DuckDB, with user control, when the meaning does
not change. The session variable `duckdb_grouped_spelling` (also a
`SET_VAR` hint):

- `ANY` (default): `any_value()` of the group: one of its spellings, the
  same value for the collation. Covers a grouped column in a join
  (`grouped_value()`), a grouped string expression
  (`grouped_expression()`), a column dependent on GROUP BY (item 13), MIN /
  MAX of such strings in a join (`arg_min` / `arg_max` on the key, any
  spelling among equal keys; refused before as `padded_min_max_in_join`).
  No in-query check, so no first run during optimization either.
- `STRICT`: the rule before: a group with more than one spelling sends the
  query to InnoDB (`grouped_string_value_in_join`,
  `padded_min_max_in_join`). For byte-for-byte comparisons: the
  sysbench-tpcc `duckdb_check` and the MTR tests that compare bytes set
  it.

Exact in both modes, unchanged: the primary key in GROUP BY, a CHAR
column under a binary collation, one table (the smallest primary key).
The same variable will decide SELECT DISTINCT and UNION / INTERSECT /
EXCEPT on such strings (2c). MTR `offload_grouped_spelling` (both modes,
the hint; ANY compared with InnoDB case-insensitively, with
`duckdb_compare_ci.inc`).

### Item 13 as implemented (2026-12-02)

Under `ONLY_FULL_GROUP_BY` (MySQL's default) a column that is neither
grouped nor aggregated is accepted only when MySQL proves it functionally
dependent on the GROUP BY columns (a primary key, an equality): it has one
value per group. DuckDB has no such rule and refused the SQL at prepare
(`Binder Error: column "w_ytd" must appear in the GROUP BY clause`), so
InnoDB answered. Now `Generator::expr()` (`duckdb_offload_blocks.cc`)
prints such a column, in the select list, HAVING or ORDER BY of a grouped
block, as `any_value(col)`: exact, since the group holds one value. A
`_ci` or PAD SPACE string can be dependent through an equality under the
collation and still be spelled differently in a group: it follows the
grouped string rule (`grouped_value()`: one spelling per group, checked in
the query, otherwise InnoDB answers; with `duckdb_grouped_spelling = ANY`,
any spelling). Without `ONLY_FULL_GROUP_BY` MySQL
shows some row's value: refused, `ungrouped_column:<name>` (since
2026-12-26 offloaded on request with `duckdb_offload_ungrouped_columns =
ANY_VALUE`: see Follow-ups). MTR
`offload_group_dependent` (TPC-C checks 8 and 9 as sysbench-tpcc runs
them, dependence through a primary key and through an equality, select
list / HAVING / ORDER BY, a `_ci` string with one and with two spellings,
the mode without `ONLY_FULL_GROUP_BY`).

## Dependent Tasks

- DWL#6 (query offload: generator, exactness rules, refusal reasons).

## High Level Architecture

Each item is a step in the DWL#6 style: design note, implementation in the
generator (`duckdb_offload_*.cc`), MTR comparison test (OFF against
FORCED), TPC-H unchanged, the tracker updated. Window functions and `_ci`
LIKE need their own design notes (collation-aware ordering and matching in
DuckDB).

## Low Level Design

### Item 2: strings under `_ci` and other non-binary collations (design note, 2026-11-30, for Marco's review)

Order agreed 2026-11-30: item 2 first, then window functions (item 1).

#### What is refused today, and where

All in the generator; each refusal sends the query to InnoDB.

| Construct | Refusal | Where |
|---|---|---|
| `col LIKE 'pattern'` on a non-binary collation | `collation:<col> (<collation>)` | `duckdb_offload_functions.cc: Generator::function()`, `LIKE_FUNC` |
| A string **expression** (not a column, not a constant) compared, grouped, ordered, in IN, MIN / MAX: `UPPER(name) = 'X'`, `GROUP BY SUBSTRING(name, 1, 3)` | `collation:expression (<collation>)` | `duckdb_offload_strings.cc: Generator::weight_expr()`, the single place that gives a weight |
| `SELECT DISTINCT name` / `UNION` (DISTINCT) / `INTERSECT` / `EXCEPT` on a `_ci` column or expression | `collation:...` (`distinct_padded_string` / `set_operation_padded_string` for PAD SPACE binary) | `duckdb_offload_blocks.cc` (DISTINCT list, set operations) |
| `INSTR` / `LOCATE` with a non-binary argument | `collation:...` | `duckdb_offload_functions.cc`, string functions |
| `IN (subquery)` on non-RAW strings | `in_subquery_collation` | `duckdb_offload_blocks.cc` |
| Simple `CASE x WHEN ...` on non-RAW strings | `collation:...` | `duckdb_offload_functions.cc`, `CASE_FUNC` |

Columns compare, group and order exactly already (stored weight columns
`__w_<col>`, DWL-06 A1/A2); constants get their weight computed by the
generator. What is missing is a weight (or a match) computed **at query
time**, inside DuckDB.

#### How MySQL does it (what we must reproduce)

- **LIKE** (`Item_func_like` → the collation's `wildcmp`, e.g.
  `strings/ctype-uca.cc: my_wildcmp_uca_impl()`): **character by
  character**, each pattern character against one string character with
  `my_uca_charcmp()` (equal weights), `_` = one character, `%` = any
  sequence (recursion per `%`), the escape character. It is **not** a
  comparison of whole-string weights: under `utf8mb4_0900_ai_ci`
  `'ß' = 'ss'` is true but `'ß' LIKE 'ss'` is false; `'a' LIKE 'á'` is
  true. Trailing spaces count (no PAD SPACE in LIKE).
- **Comparison, GROUP BY, DISTINCT, ORDER BY**: the collation's
  `strnncollsp` / `strnxfrm`, i.e. the weight string we already store for
  columns.
- **INSTR / LOCATE**: the collation's `instr` (character positions).

So neither DuckDB's LIKE / ILIKE nor `strip_accents()`, nor DuckDB's ICU
collations, can be exact: contractions, expansions (ß), ignorable
characters, the Turkish i and the per-character LIKE rule all differ.

#### Proposal: MySQL's own code as DuckDB functions

The plugin registers DuckDB scalar functions, written in C++ in the
plugin, that call MySQL's collation code (`CHARSET_INFO`) on the values:
exact by construction, since it is the same code InnoDB's queries use.

| DuckDB function (internal) | Calls | Unlocks |
|---|---|---|
| `mysql_like(s VARCHAR, pattern BLOB, escape INTEGER, coll INTEGER) → BOOLEAN` | `cs->coll->wildcmp` | LIKE / NOT LIKE on any collation |
| `mysql_weight(s VARCHAR, coll INTEGER) → BLOB` | `strnxfrm` (`collation_weight_utf8()`, already used by loads) | every place `weight_expr()` serves: comparisons, IN, BETWEEN, GROUP BY, ORDER BY, MIN / MAX, CASE, IN (subquery) on string expressions |
| `mysql_instr(s VARCHAR, sub BLOB, coll INTEGER) → BIGINT` | `cs->coll->instr` | INSTR / LOCATE / POSITION |

- **Registration**: once, when the lake opens, with the C API
  (`duckdb_create_scalar_function`, `duckdb_register_scalar_function`);
  DuckDB puts it in the system catalog, visible to every connection
  (`src/main/capi/v1/scalar_function-c.cpp`). Not persisted in the file.
- **Threads**: DuckDB runs the function in its own worker threads.
  MySQL's collation functions are pure (read-only tables, the collation
  already initialised by the query's column, in the server thread, before
  DuckDB runs). The recursion guard `my_string_stack_guard` checks the
  stack only when `current_thd` is set (`sql/mysqld.cc:
  check_enough_stack_size()`), so in DuckDB's threads there is no check.
  The recursion goes one level deeper per `%` of the pattern (consecutive
  `%%` count once), about 128 bytes per level (MySQL's own estimate, in the
  comment of that function): the generator refuses patterns with more than
  **256** `%` (about 32 KB of stack, against the megabytes of a DuckDB
  worker thread). It is a stack bound, not a performance rule (revised
  2026-12-01; the first draft said 16, far more cautious than needed).
- **Charsets**: the copy stores text as UTF-8. For `utf8mb4`, `utf8mb3`
  and `ascii` the bytes go to MySQL as they are; other charsets (latin1,
  cp1251, ...) are converted from UTF-8 first, as `collation_weight_utf8()`
  does. Constants (pattern, search string) are converted to the
  collation's charset by the generator, once, and passed as BLOB.
- **NULL**: DuckDB's default NULL handling (NULL in, NULL out) is MySQL's
  for all three.
- **Errors**: no exception leaves the function; a conversion error stops
  the query with a marker, which becomes a refusal (InnoDB answers), as
  the grouped-value check does today.
- **Columns keep their stored weights**: `mysql_weight()` is used only for
  expressions; a plain column still uses `__w_<col>` (no cost added to
  what works today).

#### DISTINCT and set operations

`SELECT DISTINCT name` under `_ci` returns one spelling per group of equal
values ('Rome', 'ROME'): MySQL shows the first row it meets. (Since
2026-12-02 `duckdb_grouped_spelling` decides, as for GROUP BY: ANY shows
any spelling; the rule below is STRICT's.) We reuse the
rule GROUP BY already follows (`Generator::grouped_value()`): DISTINCT is
written as GROUP BY the weight, and the value shown is the one of the
smallest primary key on one table, or, in a join, the group's only
spelling, checked in the query itself (more than one spelling: the marker
refusal, InnoDB answers). `UNION` / `INTERSECT` / `EXCEPT` (DISTINCT):
the same check per group (the first row met in a UNION depends on the
order of the blocks; we do not reproduce it, we only accept groups with
one spelling).

#### Steps (each with its MTR test, OFF against FORCED)

| Step | Content | Test |
|---|---|---|
| 2a | Function registration, `mysql_like()`, LIKE / NOT LIKE on every collation (escape, `_`, `%`, contractions, ß, Turkish i, ignorables, trailing spaces, latin1 / cp1251 columns) | `offload_like_ci` |
| 2b | `mysql_weight()` for string expressions: comparisons, IN, GROUP BY, ORDER BY, MIN / MAX, CASE, IN (subquery) | `offload_string_expr_ci` |
| 2c | DISTINCT and set operations on `_ci` strings | `offload_distinct_ci` |
| 2d | INSTR / LOCATE / POSITION (`mysql_instr()`) | in `offload_string_expr_ci` |

All on the edge data of `offload_edge_strings`, under its 8 collations;
TPC-H 22 of 22 unchanged; the offload reason list, the SQL coverage
tracker and HOWTO section 6 updated per step.

#### Cost, to measure in 2a

A function call per row, opaque to DuckDB: no filter pushdown into the
scan and no pruning by statistics for that condition (other conditions of
the WHERE still prune). The work per row is what MySQL does per row, but
on DuckDB's threads in parallel and over columnar data. We measure
`LIKE '%x%'` on a 10-million-row `_ci` column against InnoDB on the
release build; if the cost is high, a later optimisation is a prefilter
DuckDB can push down (for example a necessary condition on the weight
column for `LIKE 'prefix%'`), never replacing the exact check.

Time grows with the shape of the pattern, not with the number of `%`
alone: `'abc%'`, `'%abc%'`, `'%a%b%'` are about linear per row, while a
backtracking pattern (a long string of `a` against `'%a%a%...%c'`, which
fails only at its end) can cost about the length of the string raised to
the number of `%` segments. MySQL pays the same, with the same function
on the same values; DuckDB spreads the rows over its threads, but checks
KILL QUERY only between chunks of rows, not inside one call (MySQL cannot
interrupt one call either). In 2a we also measure such a pattern with 8,
16 and 32 `%` on DuckDB and on InnoDB and report both.

#### Not in item 2

- UPPER / LOWER and REGEXP (item 10): `mysql_*` functions on `cs->cset`
  could do them later the same way.
- FIND_IN_SET, STRCMP, FIELD on `_ci` strings: after 2b they reduce to
  weight comparisons; added if real queries need them.

#### Decisions for Marco

1. MySQL's collation code inside DuckDB's threads, through registered
   functions: the core idea of this note.
2. Patterns with more than 256 `%` refused (a stack bound outside
   MySQL's threads; time is measured, not limited).
3. DISTINCT / UNION on `_ci`: the GROUP BY rule (first row by primary key
   on one table, otherwise only single-spelling groups).
4. The order of the steps 2a to 2d.

All four agreed by Marco on 2026-12-01.

#### Step 2a as implemented (2026-12-01)

- `duckdb_mysql_functions.cc/.h` (new): `mysql_like(s VARCHAR, pattern
  BLOB, escape INTEGER, collation INTEGER) → BOOLEAN`, a DuckDB C API
  scalar function calling the collation's `wildcmp` as
  `Item_func_like::val_int()` does (a wildcard that is the escape
  character is not a wildcard; NULL in, NULL out). Values of character
  sets other than utf8mb4 / utf8mb3 / ascii are converted from the copy's
  UTF-8 first. No exception leaves the function (errors through
  `duckdb_scalar_function_set_error`). Registered by `Lake::open_duckdb()`
  right after the admin connection, in DuckDB's system catalog.
- Generator (`duckdb_offload_functions.cc`, `LIKE_FUNC`): the path is
  chosen by the LIKE's own collation (`compare_collation()`), not the
  column's: binary collations keep DuckDB's LIKE, every other collation
  calls `mysql_like()` with the pattern converted to the collation's
  character set (a BLOB literal; `blob_literal()` now shared from
  `duckdb_offload_strings.cc`), MySQL's escape value (any character, not
  only ASCII) and the collation number. `col COLLATE x LIKE ...` looks
  through the COLLATE (same text, collation x). New refusals:
  `like_pattern_wildcards` (more than 256 `%`, `kMaxLikeWildcards`),
  `like_pattern_charset`, `like_padded_char` (a CHAR column under
  `PAD_CHAR_TO_FULL_LENGTH`).
- Before 2a, a binary column under a non-binary LIKE (`bn LIKE 'É%'
  COLLATE utf8mb4_0900_ai_ci`) was refused (`unsupported_literal`, checked
  on the `duckdb-poc` code): never a wrong result; now it is offloaded.
- MTR: `offload_like_ci` (new, 40 queries against InnoDB: accents and
  case, ß, Turkish i, emoji with modifiers, Å / AA, trailing spaces and
  tabs, latin1 and cp1251 columns, CHAR, ESCAPE including `ESCAPE 'é'`
  and `ESCAPE '_'`, NOT LIKE, NULL, COLLATE on either side, expressions,
  the 256 `%` limit). Four tests expected a LIKE to be refused and now
  compare it with InnoDB instead: `offload_like` (`latin1_general_ci`),
  `offload_enum` (a SET column), `offload_cast` (`CAST(i AS CHAR)`),
  `offload_refusals` (a `_ci` column).
- Cost (`perf/like_ci_setup.sql`, `perf/like_ci_run.sh`,
  `perf/results-2026-12-01-like-ci.txt`; release build, 10 million rows
  under `utf8mb4_0900_ai_ci`, best of 3, results identical):

  | Query | InnoDB | DuckDB |
  |---|---|---|
  | `LIKE '%strasse%'` | 3.51 s | 0.58 s |
  | `LIKE 'straße%'` | 2.14 s | 0.18 s |
  | `LIKE '%muller%sud%'` | 3.32 s | 0.49 s |
  | `LIKE 'caf_ %'` | 2.02 s | 0.18 s |
  | `GROUP BY name LIKE 'i%'` | 3.87 s | 0.19 s |
  | `'%a' x k || '%c'` on 200 rows of 24 `a`, k = 8, 16, 32 | 0.008-0.011 s | 0.010-0.014 s |

  The function call per row (no pushdown) still leaves DuckDB 6 to 20
  times faster here. The backtracking pattern, expected to cost about
  the length of the string raised to the number of `%`, is linear on both
  sides: `wildcmp` returns "not found" as soon as the deepest level cannot
  find the next literal, which ends every level above it. The estimate of
  this note was wrong for that shape; other shapes were not searched. The
  256 limit stays, for the stack.

#### Step 2b as implemented (2026-12-01)

- `mysql_weight(s VARCHAR, collation INTEGER) → BLOB` (in
  `duckdb_mysql_functions.cc`): `collation_weight_utf8()`, the function
  the loads use for archived rows, so an expression's weight is byte for
  byte what a weight column would hold (PAD SPACE: trailing spaces left
  out). Registered with `mysql_like()`.
- `Generator::weight_expr()` (`duckdb_offload_strings.cc`): a string
  expression (not a column, not a constant) is keyed as
  `mysql_weight(<expr>, <collation>)`. Refused
  (`weight_expression_charset`) when the expression's character set
  differs from the comparison's and that is not utf8mb4: a value that
  does not convert would stop the query with an error instead of
  sending it to InnoDB. Every caller of `string_key()` / `order_key()`
  gains it: comparisons, IN, BETWEEN, ORDER BY, joins.
- GROUP BY an expression under a weight collation
  (`duckdb_offload_blocks.cc`): grouped on its weight; the value shown
  goes through `grouped_expression()` (single spelling per group or the
  marker refusal), as PAD SPACE expressions already did (TPC-H Q22).
- MIN / MAX of an expression on one table: `arg_min` / `arg_max` on the
  weight with the table's primary key as tie-break, as for a column.
- Simple CASE on a non-RAW string operand: written as a searched CASE
  comparing the keys under the CASE's collation (`compare_collation()`).
- `x IN (SELECT y ...)` with x and y under the same non-RAW collation:
  `key(x) IN (SELECT key(v) FROM (<subquery>) AS s(v))`
  (`Generator::text_key()` keys the derived column); an IN, not an
  EXISTS, so NULL and NOT IN behave as MySQL's. Different collations stay
  refused (`in_subquery_collation`). Correlated subqueries work.
- The message of `grouped_string_value_in_join` said "by its join order";
  it also applies to grouped expressions on one table now, so it says
  "the first one it meets, which depends on its plan" (the reason name is
  kept for compatibility).
- MTR: `offload_string_expr_ci` (new, 30 queries against InnoDB, on the
  edge data under 6 collations and a table of cities: comparisons with
  constants and columns, a join on an expression, IN, BETWEEN, ORDER BY,
  GROUP BY counts and values, HAVING, COUNT(DISTINCT expression), MIN /
  MAX, simple CASE, IN / NOT IN subqueries with NULL and a correlated one;
  a group with two spellings refused).
  Six cases other tests expected to be refused now compare with InnoDB
  instead: `offload_refusals` (GROUP BY a CASE string under the
  connection's `_ci` collation; IN subqueries with both sides under one
  PAD SPACE or one `_ci` collation) and `offload_date_format` (ORDER BY
  `DATE_FORMAT(d, '%M')` and `'%e'`, a `DATE_FORMAT` result compared with
  a string). Found with a probe that ran every expected refusal of the
  suite's two affected tests under FORCED and read the offload counter.
- Cost (`perf/string_expr_ci_run.sh` on the data of `like_ci_setup.sql`,
  `perf/results-2026-12-01-string-expr-ci.txt`; release build, 10
  million rows, best of 3, results identical):

  | Query | InnoDB | DuckDB |
  |---|---|---|
  | `LEFT(name, 6) = 'STRASS'` | 2.34 s | 0.44 s |
  | `LEFT(name, 4) IN ('cafe', 'naiv')` | 2.76 s | 0.67 s |
  | `GROUP BY LEFT(name, 3)`, counts | 5.49 s | 0.43 s |
  | `ORDER BY SUBSTRING(name, 3), id LIMIT 5` | 3.46 s | 0.56 s |
  | `MIN / MAX(SUBSTRING(name, 1, 6))` | 3.40 s | 0.68 s |
  | baseline `name = '...'` (stored weight column) | 2.19 s | 0.085 s |

  Computing the weight per row costs DuckDB 5 to 8 times the stored
  weight of the baseline; it stays 4 to 13 times faster than InnoDB.

## Test Plan

- One MTR test per item (`duckdb_compare.inc`), with the edge data of
  `offload_edge_strings` (combining marks, ß, Turkish i, trailing spaces).
- TPC-H 22 of 22 still identical; the 41 other offload queries unchanged.
- A query mix of real BI tools (Metabase, Superset generated SQL) as a
  coverage measure.

## Open points

- Order after window functions: by real usage (ask early beta users for
  their refused reasons, DWL#20 aggregated refusal reasons).
- Whether `_ci` LIKE can be exact in DuckDB, or stays refused for some
  collations.

## Follow-ups

- Item 13, done 2026-12-26 (Marco, after a WooCommerce report:
  `GROUP BY product_id ORDER BY date_created DESC LIMIT 100`, refused
  `ungrouped_column`): `duckdb_offload_ungrouped_columns` = REFUSE
  (default) | ANY_VALUE, global, session and SET_VAR. Without
  `ONLY_FULL_GROUP_BY` MySQL shows the value of a row its plan chooses,
  which we cannot reproduce; ANY_VALUE shows the row with the smallest
  primary key of the column's table (`arg_min_null`, NULL included), for
  the value and its sort weight alike, so a `_ci` string is never sorted
  by a value from another row; a `_ci` string of a derived table (no key)
  stays refused. Precedent: `duckdb_offload_float_aggregates`. MTR
  `offload_ungrouped`.
- Bug fixed 2026-12-27 (Marco, a second WooCommerce report: SUMs without
  GROUP BY beside `COALESCE(coupons_count, 0)`, a column of a LEFT JOIN
  derived table): a block with aggregates and no GROUP BY is one group,
  but the rule above ran only after an explicit GROUP BY, so the column
  reached DuckDB's binder ("must appear in the GROUP BY clause"), with
  DuckDB's text as the refusal. The block is now treated as grouped
  (`Query_block::is_implicitly_grouped()`): refused `ungrouped_column`, or
  offloaded with ANY_VALUE. With it, a column of a derived table (no key)
  shows `first()`, the first row DuckDB meets, NULL included: `any_value()`
  skips NULLs, a value MySQL could not show when the rows met first hold
  NULL (a LEFT JOIN without a match). MTR `offload_ungrouped`.
