# Refusal reasons

When the plugin cannot run a query in DuckDB with exactly InnoDB's result,
it refuses it. This page explains where the reason of a refusal appears and
lists every reason code the plugin reports, grouped by topic, with its
meaning and what to do.

A refusal is not an error by itself:

- with `use_secondary_engine = ON` the query runs on InnoDB, silently;
- with `use_secondary_engine = FORCED` it fails with error 3877
  (`ER_SECONDARY_ENGINE_PLUGIN`): `the DuckDB secondary engine cannot run
  this query: <reason>`;
- a query that can only run in DuckDB (a history table under
  [`duckdb_history_scope = FULL`](../using/history.md), CUBE and GROUPING
  SETS) fails with the same error.

What can be offloaded is described in [SQL support](../using/sql-support.md).

## Where the reason appears

| Where | What it shows |
|---|---|
| [`duckdb_offload_last_refusal`](status.md#duckdb_offload_last_refusal) | The reason of the last refusal on the server (any session). [`duckdb_offload_refused`](status.md#duckdb_offload_refused) counts the refusals. |
| Error 3877 | With `FORCED`, or for a query that can only run in DuckDB. |
| Optimizer trace | A `duckdb_offload` object with `"refused": "<reason>"`. |
| [EXPLAIN](../using/explain.md) | A refused query shows an InnoDB plan (no `in secondary engine DUCKDB`); with `FORCED`, EXPLAIN fails with the reason. |

```sql
SET SESSION use_secondary_engine = FORCED;
SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
-- ERROR 3877: the DuckDB secondary engine cannot run this query:
--   unsupported_function:upper

SET SESSION use_secondary_engine = ON, optimizer_trace = 'enabled=on';
SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
SELECT JSON_EXTRACT(TRACE, '$**.duckdb_offload') FROM information_schema.OPTIMIZER_TRACE;
SHOW GLOBAL STATUS LIKE 'duckdb_offload_last_refusal';
```

A query below `secondary_engine_cost_threshold` (and not caught by
[`duckdb_offload_min_rows`](variables.md#duckdb_offload_min_rows)) is never
tried in DuckDB, so it has no refusal reason (see
[Queries in DuckDB](../using/queries.md#when-mysql-uses-duckdb-changing-the-thresholds)).

### How to read a code

- Many codes carry a detail after a colon: the table, column, function or
  collation concerned (`not_loaded:shop.orders`,
  `unsupported_function:upper`, `collation:name (latin1_german2_ci)`).
- A few codes carry a sentence that explains them
  (`sum_or_avg_of_float: DuckDB adds FLOAT / DOUBLE values ...`).
- Codes produced by DuckDB itself carry DuckDB's message
  (`duckdb_execution: <DuckDB error>`), cut to about 200 characters.

Most codes in the groups "Translation internals" mark plan shapes that the
translator does not handle; they are rare, and a report of the query helps.

## Tables and copies

| Code | Meaning | What to do |
|---|---|---|
| `not_loaded:<db>.<table>` | The table has no usable DuckDB copy: never loaded, unloaded, or stale. | Load it (`ALTER TABLE ... SECONDARY_LOAD`); for a stale copy see [Load, unload and drop](../using/load-unload.md). |
| `table_refreshing:<db>.<table>` | The copy is being rebuilt after a DDL (queued or running on the applier's refresh worker). | Wait until [`DUCKDB_TABLES.STATE`](information-schema.md#duckdb_tables) is `LOADED`; see [DDL](../using/ddl.md). |
| `diverged:<db>.<table>` | A history request with `force` changed live rows of the copy: it no longer matches InnoDB. | `ALTER TABLE ... SECONDARY_LOAD` (resync, history kept); see [History requests](../using/history-requests.md). |
| `no_primary_key` | The table has no primary key. | Tables without a primary key cannot have a copy. |
| `not_secondary_column:<column>` | The column is excluded from the secondary engine (`NOT SECONDARY`). | Do not use the column in queries meant for DuckDB. |
| `table_not_open` | The table was not open when the query was translated. | Internal; report the query. |
| `table_function` | A table function (`JSON_TABLE`) in FROM. | Not supported. |

## Session, statement and freshness

| Code | Meaning | What to do |
|---|---|---|
| `unsupported_statement` | Not a SELECT (INSERT ... SELECT, CREATE ... SELECT, UPDATE, DELETE). | Only reads are offloaded. |
| `written_in_transaction` | The session wrote in its open transaction: DuckDB does not have its uncommitted rows. | Commit first. |
| `sql_mode:PAD_CHAR_TO_FULL_LENGTH` | The deprecated mode pads CHAR values; the copy stores them without trailing spaces. | Remove the mode. |
| `history_scope_full_without_privilege` | `duckdb_history_scope` is `FULL` but the account lacks `DUCKDB_HISTORY_READER`. | Grant the [privilege](privileges.md#duckdb_history_reader) or use `LIVE`. |
| `history_view_without_privilege:<db>.<view or table>` | A [history view](../using/history.md#history-views) whose definer (the invoker for `SQL SECURITY INVOKER`, or for `duckdb_history()` in the query) lacks `DUCKDB_HISTORY_READER`. | Grant the [privilege](privileges.md#duckdb_history_reader) to the definer, or read a view created by `duckdb_history_view`. |
| `history_marker_misplaced` | `duckdb_history()` outside a `WHERE` or `ON` condition joined with `AND` (select list, `OR`, `NOT`, ...), or a marker of the statement not found as such a condition. | Use a history view, or write it as `duckdb_history(t.col) = 1`, a conjunct of `WHERE` or `ON`. |
| `history_marker_argument` | A marker written in the query without a column, or whose argument is not a column of a base table (an expression, a derived table's column). | Use a history view, or pass a column of the history table. |
| `history_marker_ambiguous` | A marker written in the query whose column an equality links to another table: MySQL may have moved it to the other table's column. | Use a [history view](../using/history.md#history-views): its table reads the history whatever the equalities. |
| `history_view_shape:<db>.<view>` | A view that calls `duckdb_history()` reads more than one table. | Create the view with `duckdb_history_view` (one table); join it with other tables in the query. |
| `history_archived_at_cast` | `duckdb_archived_at()` outside `CAST(... AS DATETIME(6))`, or cast with other decimals (the view's column written by hand). | Read the view's `archived_at` column; create the view with `duckdb_history_view`. |
| `history_archived_at_view` | An `archived_at` column the translator cannot tie to one history view (MySQL lost the view reference and the statement reads more than one history view). | Read `archived_at` from one history view in the statement, and report the query: MySQL normally keeps the reference. |
| `history_marker_not_history:<db>.<table>` | `duckdb_history()` names a table without a history copy. | Use it only on tables with `retain_history`. |
| `applier_behind` | With [`duckdb_offload_wait_applied`](variables.md#duckdb_offload_wait_applied) the applier did not apply the session's last commit within [`duckdb_offload_wait_timeout_ms`](variables.md#duckdb_offload_wait_timeout_ms) (or the wait was killed). | Check the applier lag ([`DUCKDB_TABLES.APPLY_LAG_SECONDS`](information-schema.md#duckdb_tables)); raise the timeout. |
| `applier_not_running` | The binlog applier is stopped or in error, so the session's commit cannot reach DuckDB. | Check [`duckdb_apply_reader_state`](status.md#duckdb_apply_reader_state); see [Troubleshooting](../operations/troubleshooting.md). |
| `binary_log_position_unknown` | The plugin could not read the binary log position to wait for. | Check that the binary log is enabled. |
| `sql_calc_found_rows` | `SQL_CALC_FOUND_ROWS` in the query. | Not supported. |

When a multi-statement transaction is open (`autocommit = 0`, `BEGIN`),
MySQL does not ask the plugin at all; with `FORCED` the error says
"autocommit=0 or an open transaction: MySQL does not run queries of
multi-statement transactions in a secondary engine (use autocommit=1)".

## Execution and resources

These come from DuckDB while it prepares or starts the query (DuckDB runs
joins, aggregates and sorts before the first row). With `ON`, InnoDB then
answers the query.

| Code | Meaning | What to do |
|---|---|---|
| `out_of_memory: DuckDB ran out of memory (duckdb_memory_limit = N MB): raise it, or run fewer heavy queries at once (...)` | DuckDB exceeded [`duckdb_memory_limit`](variables.md#duckdb_memory_limit). Counted in [`duckdb_offload_out_of_memory`](status.md#duckdb_offload_out_of_memory). | Raise `duckdb_memory_limit`, or lower [`duckdb_max_concurrent_queries`](variables.md#duckdb_max_concurrent_queries) / adjust [`duckdb_short_queries_reserved`](variables.md#duckdb_short_queries_reserved). See [Resources](../config/resources.md). |
| `duckdb_execution: <DuckDB error>` | Any other DuckDB error at the start of the query, for example a full temporary disk. | Read DuckDB's message; for a full disk, check the disk of `duckdb_tmp_path`. |
| `duckdb_prepare: <DuckDB error>` | DuckDB could not prepare the generated SQL (a type it does not accept). | Report the query. |
| `duckdb_connection: <error>` | The plugin could not open a DuckDB connection (for example the repository is closed). | Check [`duckdb_enable`](variables.md#duckdb_enable) and the error log. |
| `decimal_overflow: a DECIMAL value exceeds DuckDB's 38 digits ...` | A DECIMAL result did not fit in 38 digits, under [`duckdb_decimal_overflow`](variables.md#duckdb_decimal_overflow) `= FALLBACK`, or also with fewer decimals under `ROUND`. | See [DECIMAL results above 38 digits](../using/queries.md#decimal-results-above-38-digits). |
| `unsigned_out_of_range: an unsigned subtraction is negative on a row DuckDB evaluated ...` | An unsigned subtraction went below 0 on a row DuckDB evaluated. | InnoDB answers as MySQL does; see [Unsigned arithmetic](../using/queries.md#unsigned-arithmetic). |
| `decimal_scale_above_37` | A DECIMAL result has more than 37 decimals. | Not supported. |

## Collations and strings

| Code | Meaning | What to do |
|---|---|---|
| `collation:<column> (<collation>, copy without weights: reload it)` | The copy was loaded before the column had a weight column. | Reload the copy. |
| `collation:<column> compared as <collation>` | A column is compared under a collation of another character set than its own. | Compare under the column's collation, or one of utf8mb4. |
| `collation:comparison (<collation>)`, `collation:<collation>`, `collation:<column> (<collation>)` | A comparison or ordering under a collation the plugin cannot reproduce in that context. | Report the query with the collation. |
| `weight_expression_charset (<charset> as <collation>)` | An expression compared under a collation whose character set cannot hold every character of the expression (not utf8mb4). | Use a utf8mb4 collation in the comparison. |
| `weighted_constant_charset` | A constant has characters the comparison's character set cannot hold. | Fix the constant. |
| `weight_without_field` | Internal: a weight needed for an item with no column. | Report the query. |
| `in_subquery_collation` | `x IN (SELECT y ...)` with x and y under different collations. | Use the same collation on both sides (`COLLATE`). |
| `grouped_string_value_in_join` | Under [`duckdb_grouped_spelling`](variables.md#duckdb_grouped_spelling) `= STRICT`: a group holds values equal under the collation but stored differently (`'a'` and `'a '`, `'A'` and `'a'`); InnoDB shows the first one it meets. | Accept with `ANY` (the default), or group by the primary key. |
| `grouped_string_value_in_rollup` | Under `STRICT`: a ROLLUP over a `_ci` or PAD SPACE column (the spelling check does not reach the subtotal rows). | Use `ANY`. |
| `padded_min_max_in_join`, `padded_min_max_in_window` | Under `STRICT`: MIN / MAX of a `_ci` or PAD SPACE string in a join or over a window. | Use `ANY`. |
| `padded_min_max_of_expression`, `padded_min_max_key` | MIN / MAX of such a string where no primary key can break ties (an expression over several tables). | Not supported in that form. |
| `padded_order_too_long` | ORDER BY on a PAD SPACE string longer than 4096 characters. | Not supported. |
| `string_number_comparison` | A string compared with a number (MySQL converts both to DOUBLE). | Compare with a string constant, or CAST explicitly to a number type the plugin supports. |
| `string_function_argument:<function>` | A string function on a binary string or on a value that is not a string. | Not supported. |
| `length_of_charset:<charset>` | LENGTH() on a character set other than utf8mb3, utf8mb4 or ascii (the copy holds UTF-8). | Use CHAR_LENGTH(), or run on InnoDB. |
| `trim_string` | TRIM with a removal string that is not one constant character. | Not supported. |
| `locate_charset (<charset> as <collation>)` | INSTR / LOCATE / POSITION on a value whose character set the collation's cannot hold. | Use a utf8mb4 collation. |
| `concat_of_binary`, `concat_argument` | CONCAT (or GROUP_CONCAT) of a binary string, a BIT value, a DOUBLE, a value with fractional seconds, or a DATE / DATETIME constant: MySQL prints them its own way. | Not supported. |
| `value_charset`, `literal_charset` | A value or literal has characters that cannot be converted to UTF-8. | Fix the value. |
| `value_nul`, `literal_nul` | A string value or literal contains a NUL byte. | Not supported. |

### LIKE

| Code | Meaning |
|---|---|
| `like_pattern_not_constant` | The pattern is a column or an expression of the row. |
| `like_pattern_wildcards` | More than 256 `%` in the pattern (the recursion depth of MySQL's LIKE is bounded in DuckDB's threads). |
| `like_on_binary_string` | LIKE on `VARBINARY` or `BLOB`. |
| `like_padded_char` | A CHAR column under `PAD_CHAR_TO_FULL_LENGTH`. |
| `like_pattern_charset` | The pattern has characters the collation's character set cannot hold. |
| `like_argument` | LIKE on a constant or on a value that is not a string. |
| `like_escape_not_constant`, `like_escape` | The ESCAPE character is not a constant, or (on a binary collation) not a single ASCII character. |

## Types, literals and comparisons

| Code | Meaning |
|---|---|
| `mixed_time_comparison` | A TIME value compared with a value that is not a TIME column or constant (for example a DATETIME). |
| `mixed_timestamp_comparison` | A TIMESTAMP compared with another temporal type, a string or a number column. |
| `mixed_temporal_comparison` | A DATE / DATETIME compared with a string or number column. |
| `multiple_equality_types` | A chain of equalities whose members are of kinds that compare differently. |
| `temporal_literal`, `temporal_literal_with_time`, `time_literal` | A constant that cannot be read as the DATE, DATETIME or TIME it is compared with (or a DATE compared with a constant that has a time part). |
| `timestamp_literal_in_dst_gap` | A TIMESTAMP constant falls in the gap of a clock change in the session time zone. |
| `timestamp_function_time_zone` | The session time zone is not available. |
| `value_not_finite` | A DOUBLE value that is infinite or NaN. |
| `decimal_value_over_38_digits`, `decimal_literal_over_38_digits`, `decimal_value` | A DECIMAL constant or parameter of more than 38 digits, or one that cannot be printed. |
| `literal`, `unsupported_literal:<n>`, `unsupported_value_type` | A constant of a kind the translator does not handle. |
| `unsupported_result_type` | A column of the result whose type the plugin cannot send back from that expression (for example a JSON or GEOMETRY expression, a VECTOR, a BIT or TIME expression). |
| `enum_index` | An ENUM / SET index needed for a value that is not an ENUM / SET column. |
| `enum_order_outside_base_table` | ORDER BY an ENUM / SET computed in a derived table (`MIN(e)`): its index is not available. |
| `simple_case_on_special_column`, `simple_case_on_temporal`, `simple_case_types` | A simple CASE on a TIME, YEAR or BIT column, on a temporal value, or mixing string and number WHEN values. |
| `column_type_in_function:<function>` | A YEAR, BIT, TIME, ENUM or SET column inside a function that does not take it. |
| `json_or_geometry_in_function:<function>`, `json_or_geometry_in_aggregate:<function>`, `json_or_geometry_in_group_by`, `json_or_geometry_in_order_by`, `json_or_geometry_in_distinct`, `json_or_geometry_in_set_operation`, `json_or_geometry_in_window`, `json_or_geometry_in_group_concat` | A JSON or spatial column used beyond selecting it, IS NULL and COUNT. |

## Functions and arithmetic

| Code | Meaning |
|---|---|
| `unsupported_function:<name>` | The function is not translated (UPPER, LOWER, ASCII, EXP, POW, RAND, SYSDATE, REGEXP, JSON functions, bit operators ...). |
| `integer_argument:<function>` | An argument that must be an integer is not (LOCATE's start position, the count of DATE_ADD with a column). |
| `arithmetic_on_non_number` | Arithmetic on a string or temporal value. |
| `arithmetic_on_unsigned` | Unsigned `+` or `*` that could leave 0..2^64-1. |
| `exact_division`, `exact_division_precision`, `div_of_non_integer` | A division whose exact MySQL result cannot be reproduced (DOUBLE in a DECIMAL division, a scale beyond DuckDB's range, DIV of non-integers). |
| `round_digits_not_constant`, `truncate_digits_not_constant`, `truncate_of_double`, `truncate` | ROUND / TRUNCATE with non-constant digits, or TRUNCATE of a DOUBLE. |
| `greatest_least_unsigned`, `greatest_least_arguments` | GREATEST / LEAST of unsigned integers, or of values that are not numbers. |
| `cast_source:<cast>`, `cast_as_binary`, `cast_decimal_over_38_digits` | A CAST / CONVERT outside the supported sources and targets (see [CAST and CONVERT](../using/sql-support.md#cast-and-convert)). |
| `date_function_argument` | A date function on a value that is not a DATE, DATETIME or TIMESTAMP. |
| `date_add_result_type`, `date_add_unit` | Date arithmetic whose result is not a DATE or DATETIME, or a column count with a two-unit interval. |
| `interval_value_with_warning`, `interval_out_of_range` | An interval MySQL reads with a warning, or parts beyond MySQL's limits. |
| `extract_unit` | EXTRACT(WEEK ...) or another unit not translated. |
| `timestampdiff_argument`, `timestampdiff_unit` | TIMESTAMPDIFF on TIME values or non-constant strings. |
| `str_to_date_zero_dates` | STR_TO_DATE under a `sql_mode` without NO_ZERO_DATE / NO_ZERO_IN_DATE (DuckDB cannot hold zero dates). |
| `str_to_date_charset`, `str_to_date_argument`, `str_to_date_type` | STR_TO_DATE on another character set, a non-string argument, or an unexpected result type. |
| `lc_time_names` | DATE_FORMAT, DAYNAME or MONTHNAME with `lc_time_names` other than `en_US`. |
| `date_format_code`, `date_format_format` | DATE_FORMAT with a week code (`%U %u %V %v %X %x`) or a format that is not a constant. |
| `in_list_not_constant` | An IN list with values that are not constants. |
| `truth_test`, `truth_test:<name>` | An IS TRUE / FALSE / UNKNOWN form the translator does not handle. |

## Aggregates, grouping and windows

| Code | Meaning |
|---|---|
| `sum_or_avg_of_float: ...` | SUM / AVG of FLOAT / DOUBLE under [`duckdb_offload_float_aggregates`](variables.md#duckdb_offload_float_aggregates) `= REFUSE`. |
| `std_or_variance: ...` | STD / VARIANCE under `duckdb_offload_float_aggregates = REFUSE`. |
| `sum_or_avg_of_non_number`, `std_or_variance_of_non_number` | SUM / AVG / STD / VARIANCE of strings, temporal values or special columns. |
| `bit_aggregate_argument:<function>`, `bit_aggregate_decimal_range` | BIT_AND / OR / XOR of DOUBLE, strings or special columns, or of DECIMAL beyond 18 integer digits. |
| `unsupported_aggregate:<function>` | The aggregate is not translated (JSON_ARRAYAGG, JSON_OBJECTAGG ...). |
| `aggregate_arguments`, `nested_aggregate`, `aggregate_of_outer_query` | An aggregate with several arguments, an aggregate inside an aggregate, or an aggregate of an outer query used in a subquery. |
| `ungrouped_column:<column>` | A column shown or sorted without an aggregate and not in GROUP BY (or beside aggregates in a query without GROUP BY), without `ONLY_FULL_GROUP_BY` (MySQL shows the value of a row its plan chooses), under [`duckdb_offload_ungrouped_columns`](variables.md#duckdb_offload_ungrouped_columns) `= REFUSE` (the default); with `ANY_VALUE`, a `_ci` or PAD SPACE string of a derived table (`(no key to choose the row)`). `ungrouped_column:archived_at`: a history view's `archived_at` after `GROUP BY`, neither grouped nor in an aggregate. |
| `history_key_not_unique:<column>` | A column neither grouped nor aggregated that MySQL accepts as dependent on the grouped primary key (`ONLY_FULL_GROUP_BY`), in a history table read with its archived rows (`FULL` scope, a [history view](../using/history.md#history-views)): there the key is not unique (a purged row and a later row with its key), so the group may hold different values. | Group by the column too, or use an aggregate such as `MAX(col)`. |
| `group_concat_charset`, `group_concat_arguments`, `group_concat_distinct_argument` | GROUP_CONCAT with a result character set other than utf8mb4 / utf8mb3 / ascii, no fields, or DISTINCT on a special column. |
| `group_concat_order` | Under `STRICT`: GROUP_CONCAT without ORDER BY over several tables. |
| `group_concat_distinct_order` | GROUP_CONCAT(DISTINCT ...) with ORDER BY on other expressions. |
| `enum_order_in_rollup`, `enum_key_in_rollup_over_join` | ORDER BY a non-grouped ENUM / SET in a ROLLUP, or an ENUM / SET key of a ROLLUP over a join not named in ORDER BY. |
| `rollup_key`, `unknown_olap_type`, `grouping_sets_count`, `grouping_sets_keys`, `grouping_sets_info` | Internal shapes of ROLLUP, CUBE or GROUPING SETS the translator does not handle. |
| `window_function:<name>` | A window function that is not translated. |
| `window_frame`, `window_frame_offset`, `window_range_order` | A GROUPS frame or EXCLUDE; an offset that is not a non-negative constant; RANGE with an offset without one numeric (or, with INTERVAL, temporal) ORDER BY key. |
| `window_default_type` | LEAD / LAG whose default or result would need MySQL's own printing of a DOUBLE or fractional seconds, or TIME / YEAR / BIT / ENUM / SET / JSON mixed with another type. |
| `ntile_argument`, `nth_value_argument`, `lead_lag_offset` | NTILE / NTH_VALUE without a positive integer constant, LEAD / LAG without a non-negative integer offset. |
| `window_without_window` | Internal: a window function with no window. |

## Query structure

| Code | Meaning |
|---|---|
| `recursive_cte` | A recursive CTE. |
| `lateral_derived_table` | A LATERAL derived table. |
| `row_subquery`, `row_in_subquery` | A row subquery, or a row constructor on the left of IN (`(a, b) IN (SELECT ...)`). |
| `quantified_subquery` | An ANY / ALL / MIN-MAX subquery form the server did not rewrite into a join. |
| `correlated_scalar_subquery_without_aggregate` | A correlated scalar subquery without an aggregate (MySQL raises an error when a key has several rows). |
| `in_subquery_types`, `in_subquery_set_operation`, `in_subquery_columns`, `in_subquery_operand` | An IN subquery whose sides compare differently, whose subquery is a set operation, or whose shape is not handled. |
| `set_operation_mixed_types` | A set operation mixing kinds in one column (a number with a string, TIMESTAMP with DATETIME). |
| `set_operation_columns`, `set_operation_type`, `set_operation_without_result_table` | Set operation shapes the translator does not handle. |
| `limit_not_constant`, `offset_not_constant` | LIMIT or OFFSET that is not a constant or parameter. |
| `outer_or_other_table_column[:<table>.<column>]` | A column the translator cannot attach to a table of the query. |

### Translation internals

These mark plan shapes of the server's optimizer the translator does not
handle. They should be rare; a report of the query helps:
`cache_without_expression`, `condition_across_semijoins`,
`semijoin_not_at_top_level`, `empty_semijoin_nest`, `empty_join_nest`,
`join_condition_on_first_table`, `empty_multiple_equality`, `no_table`,
`derived_without_query`, `derived_column_count`, `subquery_without_query`,
`in_optimizer`, `unsupported_item:<n>`.

## Errors that are not refusals

Some conditions stop a query with an error instead of a refusal:

- under `duckdb_history_scope = FULL`, the `duckdb_guard` plugin stops a
  statement that reads a history table and cannot run in DuckDB (not a
  SELECT, `use_secondary_engine = OFF`, `duckdb_enable = OFF`, a stale copy);
  it is counted in [`duckdb_guard_rejected`](status.md#duckdb_guard_rejected).
  See [FULL scope guard](../architecture/guard.md);
- a scalar subquery with more than one row (error 1242), KILL QUERY (1317)
  and `max_execution_time` (3024) are MySQL's own errors, never retried on
  InnoDB;
- an unsigned subtraction below 0 in a statement that can only run in DuckDB
  is error 1690;
- while a query waits for a place among
  [`duckdb_max_concurrent_queries`](variables.md#duckdb_max_concurrent_queries),
  KILL QUERY and `max_execution_time` end it with the usual error, also with
  `ON` (a killed query never goes on to InnoDB).
