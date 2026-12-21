# DWL#16: Target release and portability (Percona Server, MySQL 9.7, 8.4)

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (decision and MySQL 9.7 build), GA (8.4 if chosen)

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
8.3+). None of this has been built against upstream MySQL 9.7 or 8.4.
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
4. MariaDB: out of scope (decided 2026-11-26).
5. From the comparison with other implementations (2026-12-21): a path for
   managed clouds. DUCKDB_SE cannot be loaded into RDS or Aurora, but it
   can run on a self-managed replica of them. Check which source settings
   the services allow (`binlog_row_metadata = FULL`, GTIDs, tagged GTIDs
   for purges), test a replica of an RDS source, and document it on the
   manual's Replicas page (DBTrail's reach on managed clouds is its main
   advantage).

## Dependent Tasks

- DWL#1 (build integration).

## High Level Architecture

A separate clone or worktree of upstream MySQL 9.7 with the plugin
directory and the build files copied in; differences recorded and fixed
in the plugin, not in the server.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Upstream MySQL 9.7: build, unit tests, MTR suite pass.
- 8.4 (if decided): the same.

## Open points

- Target release for GA (9.7, 8.4 or both).
- Where upstream MySQL lives: a remote in this repository or a separate
  clone.
