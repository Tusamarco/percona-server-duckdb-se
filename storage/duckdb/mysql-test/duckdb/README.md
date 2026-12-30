# MTR suite `duckdb`

Copyright (c) 2026-present, Marco Tusa. GPL v2.

Tests of the DuckDB secondary engine (`storage/duckdb`). The suite lives in
the plugin directory (no files in the server's `mysql-test/`); MTR finds it
by path.

## Run

From the build directory (debug or release):

```bash
cd <build>/mysql-test
MTR_SHUTDOWN_TIMEOUT=120 ./mtr --suite=<source>/storage/duckdb/mysql-test/duckdb --parallel=2
./mtr --suite=<source>/storage/duckdb/mysql-test/duckdb guard history     # some tests
```

The suite runs on Percona Server and on upstream MySQL 9.7 with the same
result files (DWL-16). Tests set `duckdb_` variables for the session, never
with `SET_VAR` (except `hint_guard`); `vector_table_applier` is skipped where
the server has no HNSW vector index.

`t/suite.opt` loads `ha_duckdb.so` from `<build>/plugin_output_directory`
(`$MTR_BINDIR`, set by the build's `mtr` wrapper); `my.cnf` sets the binlog
options the engine needs and a small DuckDB (512M, 2 threads). On a debug build
the last full run (2026-12-30: 114 tests, 119 runs with the combinations, `--parallel=2`) took about 82
minutes of wall time, mostly loads and DuckDB commits. On a busy machine a test can exceed MTR's
default 15-minute limit: add `--testcase-timeout=45`.

Row order of the copies (DWL-24 24c): a layout never changes a result.
`offload_window`, `offload_aggregates`, `offload_ungrouped`,
`offload_join_distinct` and `offload_lateral` have a `.combinations` file
and run twice, `key_order` (copies in primary key order) and `clustered`
(debug point `duckdb_load_cluster_auto`: every copy without `cluster_by`
sorted by its first non-key column that can be sorted), against the same
result file. The whole offload set on clustered copies, on a debug build
(about 45 minutes):

```bash
./mtr --suite=<source>/storage/duckdb/mysql-test/duckdb --parallel=2 --force \
  --mysqld=--debug=d,duckdb_load_cluster_auto $(cd <source>/storage/duckdb/mysql-test/duckdb/t && ls offload_*.test | sed 's/\.test$//')
```

## Layout

| File | Content |
|---|---|
| `my.cnf`, `t/suite.opt` | server options, plugin |
| `t/<test>.combinations` | the five offload tests run with copies in key order and clustered (DWL-24 24c) |
| `include/have_duckdb.inc` | skips without the plugin; suppressions for the plugin's expected warnings |
| `include/wait_applier.inc` | waits until the applier is idle at the binary log end (a debug build's DuckDB commit can exceed the freshness wait) |
| `include/duckdb_compare.inc` | `$query` with OFF and FORCED: results compared (`--diff_files`), the FORCED run must have run in DuckDB |
| `include/duckdb_compare_ci.inc` | as `duckdb_compare.inc`, with both results lowercased before the comparison: grouped strings that may show any spelling of values equal under a case-insensitive collation (`duckdb_grouped_spelling = ANY`) |
| `include/duckdb_compare_sets.inc` | statements InnoDB cannot run (CUBE, GROUPING SETS: error 6033): `$query` in DuckDB (FORCED) against `$reference`, its UNION ALL equivalent on InnoDB, rows compared sorted, then shown in DuckDB's order |
| `include/duckdb_refused.inc` | `$query` refused with FORCED (reason recorded), ON gives the InnoDB rows |
| `include/tables_*.inc` | test tables (as `project_duckdb/offload_queries/duckdb_offload_setup.sql`) |
| `include/cleanup.inc` | drops the test tables, discards stale history copies |
| `include/duckdb_plan_shape.inc` | the shape of the DuckDB statement for `$query` (EXPLAIN notes): cross product, DISTINCT derived table, NOT EXISTS, LATERAL |
| `include/full_scope.inc` | runs `$full_query` with `duckdb_history_scope = FULL` set for the session around it (DWL-16: MySQL does not let `SET_VAR` set plugin variables, so the tests use the session; the hint is covered by `hint_guard`) |
| `include/session_var_set.inc`, `include/session_var_restore.inc` | set `$session_var` to `$session_value` for the session and put the old value back (the same reason) |
| `include/hint_applies.inc` | Percona Server: a `SET_VAR` hint on `$hint_var` applies for the statement and leaves the session value (`hint_guard`) |
| `include/crash_cycle.inc` | debug build, one crash cycle: records the applied position, arms `$crash_point`, runs `$crash_statement`, restarts mysqld, waits for the applier, checks the position did not go back (the `crash_*` tests) |

## Tests

| Test | Covers (project_duckdb/tests_to_run/manual-test-plan.md) |
|---|---|
| `duckdb_plugin` | plugins, engine, variables, load / unload, refused load (sections 1-10) |
| `applier` | DML of every type, large transaction in pieces, DDL refresh, RENAME, TRUNCATE (12-17) |
| `history` | purge with the tag, LIVE / FULL, unload confirmation, stale copy, structure check, check only, reattach (19, 20) |
| `live_import_wait_debug` | debug build: after `duckdb_import` (chunks committed in an internal session) the caller's next DuckDB query waits for the imported rows, also when the session had sent a query to DuckDB before (applier held with `duckdb_hold_committer`; before the fix: 0 rows) (2026-12-27) |
| `lake_space` | debug build, DWL-13 step 2: `duckdb_lake_file_bytes` / `_used_` / `_free_`, `DUCKDB_TABLES.DATA_BYTES` (computed only when read), unload frees blocks and a load reuses them (restarts make the checkpoints), `duckdb_apply_binlog_held_bytes` with the committer held and a refused purge (2026-12-28) |
| `binlog_disk_stop` | debug build, DWL-13 step 3: the binary log disk short (debug point `duckdb_binlog_disk_short`, 0 bytes free): nothing held, a warning only; logs held (committer held, two rotations), `super_read_only` set, `duckdb_binlog_disk_stop` ON, a write refused, the applier still applying; the DBA undoes it with the disk still short: no new stop; free space back and short again: a new stop; `NONE`: nothing (2026-12-29) |
| `binlog_disk_stop_rpl` | debug build, DWL-13 step 3 on a replica: its receiver stops (`STOP REPLICA IO_THREAD`), the SQL thread goes on, `super_read_only` untouched, the source's new rows wait; `START REPLICA IO_THREAD` and the copies catch up (2026-12-29) |
| `offload_wait_rotation` | bug fix 2026-12-29: a session's first offloaded query after a binary log rotation with no commit since does not wait for `duckdb_offload_wait_timeout_ms` (its freshness target is the last commit, not the end of the new file); a later commit is still waited for |
| `rewrite_copy` | DWL-13 step 4: `duckdb_rewrite_copy` on a history copy with scattered archived rows (live rows by primary key, then archived ones by `__archived_at`, seen through `duckdb_export` CSV), the applier writing into the new table; a clustered copy sorted again after appends; the copy's own order key kept when only the attribute changed; a case-insensitive string key sorted by weights; refusals (2026-12-29) |
| `compact_lake` | debug build, DWL-13 step 4: `duckdb_compact_lake()` after an unload: the file under half its size, no `.old` / `.compact` left, the copy identical and the applier going on, writes made during the compaction applied after it; crash after the copy (the `.compact` file removed at restart) and between the renames (`.old` put back); refusals (arguments, transaction, BACKUP_ADMIN, repository closed) (2026-12-29) |
| `cluster_by` | DWL-24 24b: the copy sorted by the `cluster_by` column at load, reload, resync and rebuild after DDL (row order read through `duckdb_export` CSV), NULLs last, weights for `utf8mb4_0900_ai_ci`, archived rows a second sorted run, `DUCKDB_TABLES.CLUSTER_BY` following a rename in place and cleared by a drop, refusals (missing, JSON, spatial column, invalid value); copies equal to InnoDB (2026-12-28) |
| `cluster_by_runs_debug` | DWL-24 24b, debug build: a clustered load in runs (debug point `duckdb_load_small_runs`, 2048 rows a run): every run sorted, `CLUSTER_RUNS` equal to the runs in the export, archived rows of a resync copied in runs; copies equal to InnoDB (2026-12-28) |
| `applier_leftmost_in` | DWL-24 24a: deletes and archive marks with the leftmost key column's values as an IN list next to the key join (integers, at most 16 values) or the join alone; composite and single-column keys, negative and the largest unsigned values, BIT and YEAR, a string key, a history copy; every copy equal to InnoDB (2026-12-28) |
| `hint_guard` | DWL-16: a `SET_VAR` hint on a `duckdb_` variable applies or the statement fails, the same result on Percona Server and MySQL: a misspelled name refused (also PREPARE, CREATE PROCEDURE), other variables' warnings left alone, SHOW WARNINGS not stopped; Percona Server: every hint-updatable session variable applies, also prepared; MySQL: refused at parse; a hint the check refuses (FULL without DUCKDB_HISTORY_READER, a wrong value) refused (2026-12-27) |
| `guard` | FULL scope guard, UPDATE / DELETE / TRUNCATE under FULL stopped (34); a query DuckDB cannot run (`GET_LOCK`) refused, a window function run (2026-12-04) |
| `apply_reader_position` | The reader position inside a reading pass (debug point `duckdb_hold_reader_after_trx`): not behind the applied position (2026-12-07, found on a 64-thread TPC-C run) |
| `i_s_tables` | INFORMATION_SCHEMA.DUCKDB_TABLES: states, RENAME, stale history copy, unload, PROCESS privilege, lake closed (35) |
| `lake_ducklake_refused` | A DuckLake lake of a version before 2026-11-25, never migrated: start refused with the upgrade path through the tag `duckdb-ducklake-migration`, files untouched (DuckLake removed 2026-12-17) |
| `super_read_only` | refresh after DDL and a column change in place with `super_read_only=ON` (a replica), user statements refused (18) |
| `cached_tables` | cached secondary tables across unload / reload, duckdb_enable, DROP (27) |
| `decimal_overflow` | DECIMAL results declared above 38 digits: run first, FALLBACK / ROUND / ERROR, ON and FORCED |
| `foreign_keys` | tables with foreign keys: ON DELETE / ON UPDATE CASCADE, SET NULL, RESTRICT; tagged purge archives cascaded history rows |
| `transactions` | autocommit=0 and BEGIN: no secondary engine, FORCED gives the reason (was a debug assertion) |
| `offload_rules` | cost threshold, duckdb_offload_min_rows, read your own writes, transaction that wrote, EXPLAIN notes, max_execution_time (21, 27, 28, 30) |
| `offload_6a`, `offload_6b`, `offload_6c1`, `offload_6c2`, `offload_6c3`, `offload_division`, `offload_weights` | the query lists `project_duckdb/offload_queries/duckdb_offload_*_queries.sql`, InnoDB vs DuckDB |
| `offload_time` | TIME: constants in every form, negative and > 24 h values, fractions, refusals (37) |
| `offload_enum` | ENUM and SET: value and index contexts, invalid value, history copy across a definition change, refusals (38) |
| `offload_like` | LIKE on binary collations (latin1_bin, utf8mb4_bin): trailing spaces, case, accents, escapes, NO_BACKSLASH_ESCAPES; a non-binary collation through COLLATE (since DWL-09 2a) (40) |
| `offload_like_ci` | DWL-09 2a: LIKE under non-binary collations through `mysql_like()` (MySQL's wildcmp in DuckDB), 40 queries against InnoDB: accents and case, ß (one character for LIKE), Turkish i, emoji, Å / AA, trailing spaces and tabs, latin1 and cp1251, CHAR, ESCAPE (non-ASCII too), NOT LIKE, NULL, COLLATE on either side, expressions; more than 256 `%` refused (2026-12-01) |
| `offload_locate_ci` | DWL-09 2d: INSTR / LOCATE / POSITION under non-binary collations and LOCATE's start position through `mysql_locate()`, 22 queries against InnoDB (6 collations, latin1, cp1251, sharp s, Turkish i, emoji, start 0 / negative / NULL / beyond the end, empty needle, a column as needle, COLLATE, NULL, WHERE / ORDER BY / GROUP BY); a DECIMAL start position refused (2026-12-04) |
| `offload_distinct_ci` | DWL-09 2c: SELECT DISTINCT (expressions, ORDER BY / LIMIT, after GROUP BY and aggregates, PAD SPACE) and UNION / INTERSECT / EXCEPT, DISTINCT and ALL, mixed and chained, NULLs, on `_ci` and PAD SPACE strings: under ANY values compared case-insensitively and row counts exactly, under STRICT byte for byte or refused (2026-12-04) |
| `offload_window` | DWL-09 item 1, window functions, 59 queries against InnoDB: ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE; COUNT / SUM / AVG / MIN / MAX over a window; LEAD / LAG (offsets, defaults of every type pair converted as MySQL does, TIMESTAMP in a session zone), FIRST / LAST / NTH_VALUE; PARTITION BY on `_ci` and PAD SPACE strings, `_bin`, NULLs, ENUM; default frames with peers, ROWS and RANGE frames (DECIMAL offsets, empty frames, a parameter offset, INTERVAL of every unit with month-end clamping, DATE / DATETIME / TIMESTAMP keys); after GROUP BY, over derived tables and CTEs (computed columns, a join of two merged derived tables), in ORDER BY; MIN / MAX of `_ci` text under ANY and STRICT; refused: DOUBLE / fractional-seconds / TIME defaults as text, a two-unit INTERVAL (2026-12-04 / 05) |
| `offload_date_fn` | DWL-09 item 3: TIMESTAMPDIFF with MySQL's calendar rule, every unit, against InnoDB (month ends, leap days, time-of-day and microsecond ties, negative differences, string constants, TIMESTAMP in a session zone); constant intervals of any unit through MySQL's reading (two-unit, negative, non-integer and string values, TIMESTAMPADD, a NULL interval, a parameter); STR_TO_DATE through MySQL's parser run in DuckDB (18 strings, every result type, a format per row, an integer argument); refused: a TIME argument, an interval read with a warning, a sql_mode allowing zero dates; MySQL's warnings raised from DuckDB compared with InnoDB's (DATE_ADD 1441 in the select list and in a WHERE; STR_TO_DATE 1411 / 1292 count and texts) (2026-12-05 to 07) |
| `offload_aggregates` | DWL-09 item 6 against InnoDB: BIT_AND / BIT_OR / BIT_XOR (signed as two's complement, unsigned maximum, DECIMAL rounded, BIT columns, no row, only NULLs, over a window); the STD / VARIANCE family (grouped and over a window, data exact in binary); GROUP_CONCAT (numbers, `_bin` text, DECIMAL, dates, separators, ORDER BY with ENUM, several fields, DISTINCT by value and by `_ci` collation, no row, only NULLs, a join, the cut at group_concat_max_len on a character boundary with warning 1260); refused: DOUBLE / string BIT_* arguments, STD under REFUSE, DISTINCT ordered by another expression, no order in a join under STRICT, a self-join reading both copies (2026-12-07) |
| `offload_cube` | DWL-09 5b: CUBE and GROUPING SETS (InnoDB cannot run them: error 6033) against their UNION ALL definition on InnoDB, rows compared sorted (`duckdb_compare_sets.inc`), then recorded in the documented order (2026-12-11) |
| `offload_round_enum` | DWL-09: ROUND of DOUBLE / FLOAT (MySQL's half-to-even rounding and its edge cases) and an ENUM / SET of a derived table or CTE ordered outside (by index), against InnoDB (2026-12-11) |
| `offload_rollup` | DWL-09 item 5: WITH ROLLUP / ROLLUP() and GROUPING() against InnoDB, most queries without ORDER BY so MySQL's order is compared too (numbers, dates, YEAR() / MONTH(), three levels, COUNT(DISTINCT), GROUPING() in each clause, ORDER BY ties, LIMIT, ENUM, a join, `_ci` and PAD SPACE keys); STRICT refusal; CUBE / GROUPING SETS: 6033 on InnoDB, run in DuckDB since 5b (`offload_cube`) (2026-12-08) |
| `offload_grouped_spelling` | `duckdb_grouped_spelling`: groups holding `'Paris'`, `'paris'`, `'PARIS'` (a column in a join, an expression, a dependent column, MIN / MAX in a join) offloaded under ANY (compared with InnoDB case-insensitively, `duckdb_compare_ci.inc`), refused under STRICT, the SET_VAR hint (2026-12-02) |
| `offload_group_dependent` | DWL-09 item 13: columns dependent on the GROUP BY columns shown without an aggregate, as `any_value()` (TPC-C checks 8 and 9 of sysbench-tpcc, a primary key, an equality, select list / HAVING / ORDER BY); a `_ci` string with two spellings in a group and the mode without `ONLY_FULL_GROUP_BY` refused (2026-12-02) |
| `offload_ungrouped` | DWL-09 follow-up (2026-12-26): `duckdb_offload_ungrouped_columns` without `ONLY_FULL_GROUP_BY`: REFUSE (default) refuses a WooCommerce report sorted by a column not grouped, ANY_VALUE offloads it (the row with the smallest primary key, NULL included), the SET_VAR hint, a `_ci` string sorted under its collation by the value shown, a derived table (a `_ci` string refused, an integer offloaded), `ONLY_FULL_GROUP_BY` unchanged; implicit grouping (aggregates without GROUP BY, the second WooCommerce report, 2026-12-27): refused `ungrouped_column` with REFUSE, ANY_VALUE with the smallest key (NULL included, no rows: NULL) or a derived table offloaded, MySQL's own refusal under ONLY_FULL_GROUP_BY |
| `offload_string_expr_ci` | DWL-09 2b: string expressions under non-binary collations through `mysql_weight()` (MySQL's weight computed in DuckDB), 30 queries against InnoDB: comparisons with constants and columns, a join on an expression, IN, BETWEEN, ORDER BY, GROUP BY counts and values, HAVING, COUNT(DISTINCT), MIN / MAX, simple CASE, IN / NOT IN subqueries (NULL, correlated); a group with two spellings refused (2026-12-01) |
| `offload_grouped_char` | grouped CHAR under binary collations shown in a join (exact); VARCHAR and _ci refused; PAD_CHAR_TO_FULL_LENGTH refused (41) |
| `offload_functions` | functions reviewed against DuckDB: date, number and string functions with edge values; the refused ones (42) |
| `offload_case_enum` | DWL-09 7b: simple CASE on ENUM / SET against InnoDB (string WHEN values under the collation, integer ones on the index / bitmask), dependent `_ci` columns after GROUP BY; mixed WHEN types and an ENUM result refused (2026-12-09) |
| `offload_temp_expr` | DWL-09 7c: expressions MySQL computes into its temporary tables (aggregates of cross-table expressions in a ROLLUP over a join, a window's expression argument over a join, a window function twice in one expression) against InnoDB (2026-12-10) |
| `offload_time_zone` | DWL-09 item 4: date functions on TIMESTAMP columns under zones with daylight saving (MET, Europe/Moscow, leap/Europe/Moscow), Japan and a fixed offset, against InnoDB, values around the transitions (2026-12-10) |
| `apply_lag_table` | DWL-11 11f (debug build): `DUCKDB_TABLES.APPLY_LAG_SECONDS` per table: a table with a batch held in the committer is behind while the other is 0; with the reader held both are behind (the unread binary log counts for every table); a table being refreshed after DDL shows the DDL's age while the other is applied; `APPLIED_ROWS` counts an insert 1 and an update 2 (2026-12-16) |
| `apply_overlap` | DWL-11 11h (debug build, debug point `duckdb_hold_committer`): with a batch held in flight the reader reads ahead (applied position unchanged); 20 order-dependent updates, a FORCED query that waits for both batches, DDL read while a batch is in flight and a kill with a batch in flight and the next one read: the copy equals InnoDB (2026-12-16) |
| `apply_timings` | DWL-11 11a (debug build): `duckdb_apply_time_*_us` grow with reading, writing, committing and a refresh after DDL; `duckdb_apply_last_batch` describes the last batch; the lag while the reader is held, then 0 (2026-12-13) |
| `applier_purge` | Bug fix 2026-12-15 (debug build): the running applier keeps the server from purging the binary log of its applied position and later ones. FLUSH + PURGE while caught up, and while the reader is held behind: warning 1867, the applier keeps running, the copy equals InnoDB; caught up again, the old files purge without a warning. Before, the first case stopped the applier on a false gap |
| `apply_collapse_key` | The applier's collapse key is exact (bug fix 2026-12-15, debug build): VARBINARY keys of one length, DOUBLE keys equal to 6 decimals (and -0 / 0) and composite text keys holding `', '`, in one transaction and across the transactions of one batch: two inserts no longer stop the applier, two deletes both reach DuckDB; the copies equal InnoDB |
| `apply_batch_scale` | DWL-11 11b (debug build): a backlog of 301 transactions (reader held) with `duckdb_apply_batch_max_trx = 10` is applied in 4 to 8 growing batches instead of 30; `duckdb_apply_batch_scale` back to 1 when caught up; the copy equals InnoDB (2026-12-14) |
| `refresh_async` | DWL-11 11c-2 (debug build): a rebuild after DDL held on the refresh worker while the other table's changes reach DuckDB; the table `REFRESHING`, FORCED refused, LIVE on InnoDB, the check answers at once; after the refresh the copy has the rows written since the DDL; the statement after a DDL waits for the worker; killed with the refresh recorded but not queued, the next start runs it (2026-12-15) |
| `crash_applier` | DWL-10 10a (debug build): mysqld killed at each step of an applier batch (read, written, position, committed) and between the pieces of a large transaction; after each restart the copy equals InnoDB and the applied position never goes back (2026-12-12) |
| `crash_load` | DWL-10 10a (debug build): a SECONDARY_LOAD killed in its first transaction, between its two transactions and in the second: no copy, the build table dropped at the restart, the load runs again; a DDL refresh killed and completed after the restart (2026-12-12); a column change in place killed before its commit, made again after the restart (DWL-11 11d) |
| `crash_history` | DWL-10 10a (debug build): a tagged purge and a history request killed before their commit: archived rows and requests applied once (2026-12-12) |
| `applier_lag` | DWL-10 10b (debug build), applier held: `duckdb_offload_wait_applied` with a timeout runs on InnoDB, FORCED refuses (`applier_behind`), FULL waits; a connection's first query sees its earlier writes (2026-12-12) |
| `applier_gap` | DWL-10 10b: a binary log purged before the applier read it (purged with the applier off since 2026-12-15: a running applier keeps them): the applier stops and names the table, queries run on InnoDB, the documented recovery gives a copy equal to InnoDB (2026-12-12) |
| `check_copy` | DWL-10 10c: `duckdb_check_copy()` identical (types, `_ai_ci`, ENUM, DECIMAL, NULLs), a history copy (archived rows counted), a planted difference found with its key (debug point), repair by reload, refusals (no copy, in a transaction, no SELECT privilege) (2026-12-12); a check and a resync stop when the applier starts refreshing the same table, instead of both waiting (DWL-11 bug fix, debug point) |
| `backup_restore` | DWL-14 14a and 14b: `duckdb_backup_begin()` and `duckdb_backup_end()` refusals (relative, missing and outside `secure_file_priv` directories, no `BACKUP_ADMIN` / `FILE`, a backup already in the directory, end without begin or into another directory, DDL during the backup); a simulated restore (binary logs removed, the copy and its binary log segment put in the lake): quiesced, then online with writes and a tagged purge between begin and end, replayed at restore, archived rows kept, `duckdb_check_copy` identical, new writes applied; a segment that ends before InnoDB's point, and a copy without its segment, stop the applier with an error (2026-12-22) |
| `backup_restore_debug` | DWL-14 14b, debug build: XtraBackup's point inside the binary log segment (debug point `duckdb_restore_x_from_file`): the replay stops there and the transaction after it is not applied; mysqld killed after the replay's first batch (`duckdb_hold_committer`, `duckdb_crash_batch_committed`): the next start resumes the replay and the copy equals InnoDB (2026-12-22) |
| `vector_table_applier` | Percona Server 9.7.4 merge check (DWL-25): a table with a VECTOR column and an HNSW index next to a loaded table, written in the same transactions; the copy stays equal to InnoDB, the applier goes on, loading the vector table is refused (2026-12-12) |
| `offload_year` | DWL-09 7a: YEAR columns and YEAR() as numbers against InnoDB (arithmetic, CAST, CONCAT, set operations zero-filled), unsigned subtraction below 0: InnoDB's error 1690 under ON, refusal under FORCED, error 1690 under FULL (2026-12-09) |
| `offload_yb` | YEAR and BIT: load, applier, results (YEAR columns zero-filled, BIT as bytes), unsigned arithmetic, refusals (36) |
| `offload_refusals` | the refusal lists `project_duckdb/offload_queries/duckdb_offload_*_refusals.sql` |
| `offload_counters` | SUM / AVG of FLOAT and DOUBLE (`duckdb_offload_float_aggregates`), FLOAT sent as FLOAT, the offload counters (runs, EXPLAIN, waits), `duckdb_offload_wait_timeout_ms`, the user's `optimizer_switch` kept around offload |
| `binlog_safety` | writes the binary log would not carry in full refused on tables with a copy (sql_log_bin = 0, binlog_format STATEMENT / MIXED, binlog_row_image MINIMAL / NOBLOB); with the guard skipped (debug point) the applier marks the copy stale; binlog_order_commits switched OFF stops the applier (2026-11-26) |
| `binlog_reset` | RESET BINARY LOGS AND GTIDS while copies are loaded; repoint to FIRST |
| `history_restore` | DWL-14 14f: `duckdb_history_restore` from a `duckdb_backup_begin` copy under `duckdb_restore_path` (option file): deleted archived rows back, present ones left, a changed one reported then replaced (mode replace), check only, a time range, a renamed table (source_table), hidden columns (a _ci comparison and ENUM grouping on restored rows), the request log, undo (added rows removed, replaced values back, newest first, undo_purge, session OFF), every refusal (options, file, table, privileges, transaction, structure) |
| `export` | DWL-14 14g-1: `duckdb_export` under `duckdb_files_path` (option file): JSON LIVE export of a history and a classic table (values: DECIMAL, a _ci string, ENUM, TIME, TIMESTAMP in UTC under another time zone, JSON, bytes; archived row and a row pending an undoable delete left out), the manifest, CSV FULL with `__archived_at`, Parquet in a nested directory, the manifest's `gtid_set` equal to `gtid_executed` with the applier idle (after a new binary log), every refusal (options, directory, tables, privileges FILE / SELECT / DUCKDB_HISTORY_READER, transaction), no directory left after a refusal |
| `export_gtid_debug` | DWL-14: the manifest's `gtid_set` in the middle of a binary log (debug build): the export stopped before its snapshot (DEBUG_SYNC `duckdb_export_before_snapshot`) while a transaction commits and is held before its DuckDB commit (`duckdb_hold_committer`): the file lacks its row and `gtid_set` equals `gtid_executed` before it; once applied, the next export holds every GTID |
| `history_restore_rpl` | DWL-14 14f: replicated `duckdb_history_restore` (`'{"replicate": true}'`) from a source to a replica, each with its own `duckdb_restore_path` (option files): both copies restored, refusals before the write (`replicate` not a boolean, `sql_log_bin = 0`), check only counts here, undo on the replica only, a replica whose history differs records it as failed and goes on (repaired by a local restore), the file missing on the replica stops its applier until the file is back and `duckdb_enable` OFF / ON |
| `history_import` | DWL-14 14g-2: `duckdb_history_import` under `duckdb_files_path` (option file): FULL exports in Parquet, CSV and JSON imported back exactly (check only, after a history delete, undo, present rows; hidden weight and ENUM / SET columns: _ci and latin1 comparisons, ENUM order), a changed row reported then replaced (mode replace) and undone, an archive time range, a hand-written JSON batch with a fixed archive time (CHAR spaces, TIMESTAMP offset, JSON printed as MySQL prints it, SET order), every value refused with its reason (DECIMAL rounding, lengths, ENUM, SET, TIME, TIMESTAMP and DATETIME ranges, JSON, YEAR, BIT, NULL key, a latin1 conversion, bytes, NaN, duplicates), the manifest's sha256 and rows, every refusal (options, directory, tables, classic table, columns, archive time, generated column, privileges FILE / DUCKDB_HISTORY_ADMIN / INSERT, transaction), the request log |
| `history_import_rpl` | DWL-14 14g-2: replicated `duckdb_history_import` of a two-table batch from a source to a replica, each with its own `duckdb_files_path` (option files): one request per table, JSON normalized on the applier, `sql_log_bin = 0` refused, check only, undo on the replica only, a replica whose history differs records it as failed and goes on (repaired by a local import), the file missing on the replica stops its applier until the file is back and `duckdb_enable` OFF / ON |
| `live_import` | DWL-14 14g-3: `duckdb_import` under `duckdb_files_path` (option file): Parquet, CSV and JSON exports of a table with every type inserted back exactly (generated column left to InnoDB, with a note), modes insert / missing / replace, chunks with a failure in the middle and the resume call (`skip`), archived rows of a FULL export counted, a hand-written batch of a table with a copy and one without (AUTO_INCREMENT 0, a trigger), foreign keys (manifest order, `foreign_key_checks = 0`), values refused before anything is written (length, duplicate key, the empty ENUM value), missing and extra columns, every refusal (options, `skip`, transaction, tagged `gtid_next`), `sql_log_bin = 0` (a table with a copy refused, one without imported with no GTID), `super_read_only`, privileges FILE / INSERT / UPDATE |
| `live_import_rpl` | DWL-14 14g-3: `duckdb_import` on a source whose replica has no `duckdb_files_path`: a hand-written batch of a table with a copy and one without, in chunks of two rows, reaches the replica through replication and its copy follows; mode replace on both servers |
| `applier_foreign_binlog` | the applier refuses a binary log that is not the one the copies follow: last applied GTID not in gtid_executed, applied position after the end of its file; FIRST and a reload bring the copy back (2026-12-23) |
| `ddl_wait` | T0: the statement after a DDL waits for the copy refresh, with progress; timeout and KILL |
| `ddl_in_place` | DWL-11 11d: ADD / DROP / RENAME / CHANGE / MODIFY COLUMN changed in place (weight and ENUM index columns, defaults, a latin1 ENUM, a history copy whose archived rows keep NULL), the cases that refresh (type, NOT NULL, computed defaults), the reader held behind two ALTERs (refreshed, nothing stops); `duckdb_check_copy` after each |
| `json_geometry` | JSON and spatial columns: load, applier (binary JSON as text), select / IS NULL / COUNT offloaded, functions refused |
| `offload_params` | T1: prepared statement parameters, stored program and user variables |
| `offload_exec_errors` | T2: a DuckDB error at the first chunk falls back to InnoDB (debug point) |
| `offload_now`, `offload_cast`, `offload_date_format` | T3: NOW() family, CAST / CONVERT, DATE_FORMAT |
| `offload_join_distinct`, `offload_group_expr` | grouped strings in joins and grouped string expressions, checked per group |
| `offload_exists_pair` | EXISTS and NOT EXISTS on the same column (TPC-H Q21), NOT IN; the DuckDB plan checked (no cross product, anti join) |
| `offload_lateral` | correlated scalar / ALL / ANY subqueries as LATERAL; uncorrelated IN with GROUP BY left as it is |
| `offload_char_or` | CHAR compared without rtrim (load under PAD_CHAR_TO_FULL_LENGTH), constant SUBSTRING, EXISTS / IN / NOT EXISTS inside OR |
| `offload_timestamp_fn` | functions, DATE_FORMAT, arithmetic and CAST on TIMESTAMP columns under UTC and fixed-offset session zones (2026-11-26); a zone with daylight saving through MySQL's own conversion in DuckDB since DWL-09 item 4 |
| `offload_edge_strings` | D1: edge strings (combining marks, emoji modifiers, ß, Turkish i, trailing spaces vs tabs) under 8 collations: equality, ordering, grouping, distinct, MIN / MAX, joins |
| `generated_columns` | VIRTUAL and STORED generated columns, expression defaults: load, applier, queries, DDL refresh |
| `client_charsets` | results to clients with latin1, utf8mb3, cp1251 and no conversion |
| `query_slots` | `duckdb_max_concurrent_queries = 1`: a query held in its slot (debug sync), a second waits (processlist state) and KILL QUERY ends it with `use_secondary_engine = ON` (no InnoDB answer), a third runs when the slot frees; counters and stage (2026-11-27) |
| `query_out_of_memory` | DuckDB out of memory (DWL#12, 2026-12-19; debug keyword `duckdb_small_memory_limit`): at 8 MB a COUNT(DISTINCT) is refused with the reason `out_of_memory` (InnoDB answers with ON, the error with FORCED), counted in `duckdb_offload_out_of_memory`, a smaller query still runs in DuckDB; at 2 MB the applier waits for memory instead of stopping (`duckdb_apply_out_of_memory_retries`), `duckdb_enable = OFF` ends the wait and ON reads the batch again, raising the limit lets the retry commit; DuckDB and InnoDB equal |
| `checkpoint_threshold` | `duckdb_checkpoint_threshold` and `duckdb_wal_bytes` (DWL#12 step 5, 2026-12-19; section 50): default 256 MiB, range errors, global only; with 64 GiB the WAL grows above 1 MiB with applied rows, at 1 MiB the next applier commit checkpoints and the WAL empties (DuckDB decides from the WAL size before the commit's own writes); the value applied at open across `duckdb_enable` OFF / ON; the copy complete |
| `apply_batch_bytes` | `duckdb_apply_batch_max_bytes` (DWL#12 step 6, 2026-12-20; section 51): default 1 GiB, global only, 0 allowed; 20 KB rows with a 512 KB cap and the reader held: batches closed by bytes, the largest batch at most the cap plus 64 KB; one transaction of 100 rows written in at least 3 pieces; cap 0 closes nothing; InnoDB and DuckDB equal |
| `apply_large_out_of_memory` | A large transaction out of memory (DWL#12 step 6b, 2026-12-20; debug keyword `duckdb_small_memory_limit`): at 2 MB an INSERT of 20,000 rows applied in pieces runs DuckDB out of memory, the applier waits (state code 7, `large transaction` in the state) and retries; the limit raised: applied, equal to InnoDB; again with a DELETE of all rows, ended by OFF / ON |
| `query_lanes` | Lanes (DWL#12, 2026-12-18): 4 running at most, 2 kept for short queries; two HEAVY queries held (debug sync), a third waits in the heavy lane (stage and processlist text) while a SHORT one (SET_VAR hint) runs; `duckdb_short_queries_reserved` 3, above the limit and 0 (raised to 1); the lane from earlier runs of the same shape with other values, `duckdb_short_query_time = 0`, the hint over the history, the InnoDB cost with ON (`duckdb_short_query_cost`), prepared statements (a shape), the history in bytes (`duckdb_lane_history_bytes`; 300 bytes keep one shape, trimmed at once when lowered), `duckdb_lane_history_size = 0` (0 bytes left); optimizer trace, counters and stages |
| `history_request_local` | DWL-08 phase 1: `duckdb_history_count` / `duckdb_history_delete` in local mode with a `_ci` WHERE (same rows as InnoDB), nothing in the binary log, every refusal, the caller's privileges in the WHERE, force on live rows (DIVERGED, reload), the request log and counters (2026-11-28) |
| `history_request_update` | DWL-08 phase 2: `duckdb_history_update` on archived rows compared with InnoDB storing the same values (`_ci` text and weight, ENUM and index, CHAR, DECIMAL, DATE, negative TIME, TIMESTAMP across time zones, NULL, generated column), the refusals, force on a live row (2026-11-29) |
| `history_refresh_purge` | DWL-11 11c-1 (bug fix): rows purged between a DDL and the refresh of a history copy are read back from the binary log and kept as archived rows with their last values: a refresh, a purge before a later ADD COLUMN (NULL), a refresh deferred to a RENAME TABLE (both names), a table turned into a history table (applier held by a debug point) |
| `parallel_load` | bug fix (2026-12-14): six `SECONDARY_LOAD` at once into a database without a lake schema all load (they failed with "Catalog write-write conflict on create"); a RENAME TABLE into another database without a lake schema |
| `history_request_undo` | DWL-08 phase 3: undo per table (`history_undo_days`, global maximum, explicit load refused / DDL capped), marked rows hidden, undo newest first, the session bypass recorded, live rows never undoable, purge, end of the window (debug point), DDL makes requests final, an undo-only attribute change without refresh (2026-11-29) |
| `history_request_replicated` | DWL-08 phase 4, one server: replicated delete and update applied by the server's own applier (`_ci` text, ENUM, DECIMAL, TIMESTAMP in a session zone, a binary string with a quote), one GTID per request, `__duckdb.history_requests`, undo by local id, no double apply after `duckdb_enable` OFF / ON, refusals (`sql_log_bin = 0`, `read_only`), the guard on `__duckdb` (2026-11-29) |
| `history_request_wait` | DWL-08 phase 4 (debug build): `duckdb_history_request_wait_timeout` with the applier held: a replicated request returns `pending` and is applied when the applier goes on; a local one times out with an error, nothing changed (2026-11-29) |
| `history_request_rpl` | DWL-08 phase 4, a source and a replica (`history_request_rpl.cnf`), each with its own lake: the replica applies the replicated requests with the same values and not the local one, records a request for a table it has no copy of as failed and goes on; undo on the replica leaves the source as it is (2026-11-29) |

Not in MTR (project_duckdb/tests_to_run/manual-test-plan.md): restarts with special options and long
runs: startup failures (11), replica with a source (18), the applier
waiting for the InnoDB commit with semi-sync (24), moving the repository file (31),
performance (29).

## Adding a test

- Every test starts with `--source ../include/have_duckdb.inc`, ends with
  `--source ../include/cleanup.inc`, and calls `wait_applier.inc` after
  loads and DML that a FORCED query then reads.
- A query whose InnoDB and DuckDB results must be the same:
  `--let $query= SELECT ...` then `--source ../include/duckdb_compare.inc`
  (one line, no trailing `;`). Results are not recorded, only the query.
- Record with `--record`, after checking the results with
  `project_duckdb/duckdb_offload_compare.sh`.
- The comparison tests were generated from the query lists; a query added to
  a list goes into the matching `offload_*.test` as a `--let` / `--source`
  pair.
