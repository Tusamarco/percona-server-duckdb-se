# DWL#16: Target release and portability (Percona Server, MySQL 9.7, 8.4)

Affects: Percona Server 9.7 — Status: in progress, branch `duckdb-beta-dwl16` (created 2026-11-28; 16a and 16b done 2026-12-27, 16c assessed 2026-12-28) — Target: Beta (MySQL 9.7 build), last step of GA (8.4 port, decided 2026-12-28); 16d (a replica of RDS / Aurora) runs in parallel, outside the Beta and GA plan

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Decide the release the product targets and keep the plugin buildable on
the servers that matter: Percona Server 9.7 (the POC base), upstream MySQL
9.7 (wanted, 2026-11-26), and 8.4 LTS (nice to have).

### CURRENT STATE

The plugin lives in `storage/duckdb` with build integration in
`extra/duckdb`, `cmake/duckdb.cmake` and one line in `plugin.defs`; no
server code is changed. It uses the secondary engine API, the external
executor hook, `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`, the audit API for the
guard, transaction observers, the session service, tagged GTIDs (MySQL
8.3+). Built and tested against upstream MySQL 9.7.4 on 2026-12-27 (16a, 16b
below): one difference, SET_VAR on plugin variables, now handled. 8.4 not
built yet.
Checked 2026-12-21 by reading the Percona Server 8.4.11 tree (branch
`8.4`), not built: the external executor hook
(`JOIN::override_executor_func`, `USE_EXTERNAL_EXECUTOR`),
`HTON_SECONDARY_ENGINE_SUPPORTS_DDL`,
`set_execute_only_in_secondary_engine` and tagged GTIDs
(`TRANSACTION_GTID_TAG`) are all there.

## Requirements

1. A build and the full MTR suite against upstream MySQL 9.7 (same source
   layout): list of differences (Percona-only symbols, headers, services).
2. Differences removed or isolated behind a small compatibility header.
3. 8.4 LTS: check the interfaces the plugin needs (external executor hook,
   `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`, SQL-layer foreign keys,
   secondary-only statements, tagged GTIDs) and estimate the port; decide.
   Decided 2026-12-28 (Marco): the port is the last step of GA, after the
   other GA worklogs, so that keeping two server lines does not slow
   development (see 16c).
4. MariaDB: out of scope (decided 2026-11-26).
5. From the comparison with other implementations (2026-12-21): a path for
   managed clouds. DUCKDB_SE cannot be loaded into RDS or Aurora, but it
   can run on a self-managed replica of them. Check which source settings
   the services allow (`binlog_row_metadata = FULL`, GTIDs, tagged GTIDs
   for purges), test a replica of an RDS source, and document it on the
   manual's Replicas page (DBTrail's reach on managed clouds is its main
   advantage).
   Scope clarified 2026-12-28 (Marco): only RDS / Aurora as the source of
   a self-managed replica; done as 16d, in parallel with the plan.

## Dependent Tasks

- DWL#1 (build integration).

## High Level Architecture

A separate clone or worktree of upstream MySQL 9.7 with the plugin
directory and the build files copied in; differences recorded and fixed
in the plugin, not in the server.

## Low Level Design

### 16a: upstream MySQL 9.7.4 (2026-12-27)

- Source: the upstream tag `mysql-9.7.4` (commit `780b506e`) is already
  in our history (Percona merged it), so no clone and no remote: a
  `git worktree` at that commit, `/opt/mysql_source/mysql-9.7.4-dwl16`,
  with `storage/duckdb/`, `extra/duckdb/` (submodule contents),
  `cmake/duckdb.cmake` and the `plugin.defs` line copied in (`rsync -av`);
  debug build in `/opt/mysql_source/mysql-9.7.4-build` (clang-21, the same
  options, router off). Our commits touch nothing else in the server.
- The plugin uses 136 server headers; 36 differ between upstream and
  Percona, which also means a plugin built for one server does not load in
  the other (class layouts): one build per server (DWL#21).
- Build: every plugin file compiled except one symbol,
  `PLUGIN_VAR_HINTUPDATEABLE` (11 errors, our 11 session variables).
  Percona defines it and changed the server so that `SET_VAR` can set
  plugin variables; upstream accepts in `SET_VAR` only variables of kind
  `STATIC` (`System_variable_tracker::is_hint_updateable`, sql/set_var.h),
  never `PLUGIN` (also component variables): no flag set by a plugin can
  change that.
- Unit tests 54/54. MTR (with the flag at 0): 90 of 103 pass; 12 fail
  because upstream ignores `SET_VAR(duckdb_...)` with warning 3637 and runs
  the statement with the session value (`guard`: 70 rows instead of 100,
  live rows where the hint asked for FULL); `vector_table_applier` fails
  on its HNSW vector index (Percona only). Everything else (offload,
  applier, history, backup, DDL, collations) is the same.

### 16b: SET_VAR applies or the statement fails (2026-12-27)

- `ha_duckdb.cc`: `PLUGIN_VAR_HINTUPDATEABLE` is 0 where the server does
  not define it; the same source builds on both servers.
- The guard (`duckdb_guard.cc`) refuses a statement whose `SET_VAR` on a
  `duckdb_` variable would be dropped, at the two moments a hint can be:
  - post-parse (new subscription): `ER_NOT_HINT_UPDATABLE_VARIABLE`
    (MySQL) or `ER_UNRESOLVED_HINT_NAME` (a misspelled name, both servers)
    on a `duckdb_` name among the current statement's parser warnings
    (only with `DA_KEEP_PARSE_ERROR`, so a warning kept from the previous
    statement does not count). An error there stops the statement, a
    `PREPARE` and a `CREATE PROCEDURE` with such a hint;
  - first table access (Percona Server, where the hint is applied at the
    start of execution and a check error is turned into a warning):
    `ER_SPECIFIC_ACCESS_DENIED_ERROR` naming `DUCKDB_HISTORY_READER`
    (FULL without the privilege: before, live rows with a warning), or
    `ER_WRONG_VALUE_FOR_VAR` / `ER_WRONG_TYPE_FOR_VAR` naming a `duckdb_`
    variable. This was a gap on Percona Server too, fixed first.
- On MySQL our variables are set with `SET SESSION`; the manual says so
  (Queries, "SET_VAR on Percona Server and MySQL").
- Tests: new `hint_guard` (same result file on both servers; on Percona
  each of the 11 variables applies as a hint); the 12 tests that used
  `SET_VAR` set the session instead (`include/full_scope.inc`,
  `session_var_set.inc` / `session_var_restore.inc`);
  `vector_table_applier` skips without HNSW indexes.
- Bug found while converting the tests (fixed first, its own commit):
  after `duckdb_import`, whose chunks commit in an internal session, the
  caller's next DuckDB query could run before the applier brought the
  imported rows when the session had already sent a query to DuckDB (its
  recorded position was its own last commit). Under parallel load
  `live_import` read a FULL count without them. The import now moves the
  caller's position to the end of the binary log when it returns
  (`note_writes_by_other_session`); MTR `live_import_wait_debug` (0 rows
  without the fix).
- Full suite (2026-12-28, after the commits): Percona Server 9.7.4 105/105;
  upstream MySQL 9.7.4 104 pass, `vector_table_applier` skipped (no HNSW);
  unit tests 54/54 on both.
- Feature request for Oracle (Marco opens it):
  `DWL-16-mysql-feature-request.md`.

### 16c: 8.4 LTS, first assessment (2026-12-28)

Measured by a syntax check (`clang++-21 -fsyntax-only -std=gnu++20`) of
every plugin file against upstream MySQL 8.4.7 (its source and the
generated headers of an existing 8.4.7 build, read only); not built, not
run. Percona 8.4.11 differs from upstream 8.4 mostly by additions (it has
`PLUGIN_VAR_HINTUPDATEABLE`).

- The interfaces the design rests on are there: the external executor
  hook (`JOIN::override_executor_func`, `USE_EXTERNAL_EXECUTOR`),
  `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`,
  `set_execute_only_in_secondary_engine`,
  `find_secondary_engine_offload_fail_reason`, the binlog storage
  observer, tagged GTIDs (`TRANSACTION_GTID_TAG`).
- 14 of 31 files compile unchanged (applier, changes, DDL, lake, executor,
  registry, sessions, collations, JSON, I_S, import, check). 103
  errors in the other 17 (some counted twice, in a shared header), most
  in the query generator (offload: 80):
  - `Item_multi_eq` / `MULTI_EQ_FUNC` is `Item_equal` /
    `MULT_EQUAL_FUNC` in 8.4 (renamed in 9.x);
  - the temporal value classes (`Time_val`, `Date_val`, `Datetime_val`,
    `my_temporal.h`, `Item::val_time` / `val_datetime`,
    `Item_cache_date` / `_time`) are 9.x: the literals, the type
    conversion and the row decoder use them (those two files stop at the
    missing header, so their count is low);
  - `Query_term_set_op` members (`first_distinct`, `last_distinct`,
    `types_array`, `child`), `NESTED_JOIN` visibility, some function
    signatures (one more argument in 9.7), `GROUPING_SETS_TYPE`,
    `MYSQL_TYPE_VECTOR`, `Item_func_add_interval`, `BOOL_IF_FUNC`;
  - `Log_info` is `LOG_INFO`; `create_table_def_key` /
    `MAX_DBKEY_LENGTH`, `Table_share_foreign_key_info::fk_name`,
    `TEMPORARY_TABLE_USAGE`, one `const` on the digest storage.
- One semantic difference: 8.4 has no SQL-layer foreign keys
  (`innodb_native_foreign_keys` is 9.x). InnoDB applies cascades itself
  and they are not in the binary log, so on 8.4 a child of a cascading
  foreign key is always refused, as with `innodb_native_foreign_keys=ON`
  on 9.7.
- Estimate: the code changes are mechanical except the temporal
  conversion (a compatibility layer for the value classes) and the set
  operation and multiple-equality walks in the generator; a few days of
  work, then the full suite on 8.4. The lasting cost is two server lines
  in one source: a compatibility header with version checks, and every
  change to the generator tested on both.
- Decision (Marco, 2026-12-28): the 8.4 port is the last step of GA. Until
  then we develop on 9.7 only and do not add compatibility code for 8.4;
  the list above is the starting point, to be checked again then (the 9.7
  code will have grown).

### 16d: a replica of an RDS / Aurora source (2026-12-28)

Decided with Marco (2026-12-28): only a self-managed DUCKDB_SE server as a
replica of an Amazon RDS for MySQL or Aurora MySQL source; nothing of ours
runs inside AWS. The work runs in parallel with the Beta and GA plan:
a documentation analysis and a step-by-step test plan
(`tests_to_run/DWL-16-rds-source-test-plan.md`) that Marco runs when he has time; we
decide after his results. From the documentation (not checked on an
instance yet):

- Usable sources: RDS for MySQL 8.4 and 9.7, Aurora MySQL 8.4. Not RDS
  8.0 or Aurora MySQL 3 (8.0-based): 8.0 to a 9.7 replica skips 8.4 LTS,
  which MySQL does not support.
- AWS describes an external replica of RDS only as an export path, not as
  a permanent topology (support question, not a technical stopper).
- `binlog_format = ROW` and GTIDs can be set on both; RDS 8.4 defaults to
  `gtid_mode = OFF_PERMISSIVE`. Whether RDS allows `binlog_row_image` and
  `binlog_row_metadata` to be changed is not documented; they may not
  matter, since the replica writes its own row events (test step 7).
- Tagged GTIDs (history purges): documented on Aurora MySQL 8.4.10+; not
  documented on RDS for MySQL, where `rds_superuser_role` does not list
  `TRANSACTION_GTID_TAG` (test step 8).
- Binary log retention: at most 7 days on RDS (none by default), 90 days
  on Aurora.
- Compressed binary logs are already handled by the reader.

## Test Plan

- Upstream MySQL 9.7: build, unit tests, MTR suite pass.
- 8.4 (last step of GA): the same.

## Open points

- Target release: decided 2026-12-28, 9.7 (Percona Server and MySQL) for
  the Beta and GA, the 8.4 port as the last step of GA.
- Where upstream MySQL lives: a remote in this repository or a separate
  clone.
