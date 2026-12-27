# DuckDB secondary engine: how-to (moved)

Copyright (c) 2026-present, Marco Tusa. GPL v2.

This file was the reference of the DuckDB secondary engine until
2026-12-21. Its content now lives in the reference manual:

**https://tusamarco.github.io/percona-server-duckdb-se/**

The manual's source is in `project_duckdb/manual/` (MkDocs); the step by
step tutorial stays in `TUTORIAL.md`, which the manual includes as it is.
The full text of this file is in the git history
(`git log -- project_duckdb/HOWTO.md`).

Older documents (worklogs, test plan, design document) refer to sections
of this file by number. Where each section is now:

| HOWTO section | Manual page |
|---|---|
| 1. Build (requirements, steps, MTR suite) | [Building](https://tusamarco.github.io/percona-server-duckdb-se/install/building/) |
| 2. Server configuration (my.cnf, checks) | [Server configuration](https://tusamarco.github.io/percona-server-duckdb-se/config/server/), [Resources](https://tusamarco.github.io/percona-server-duckdb-se/config/resources/) |
| 2. Replicas | [Replicas](https://tusamarco.github.io/percona-server-duckdb-se/config/replicas/) |
| 2. Move and back up the lake | [The lake](https://tusamarco.github.io/percona-server-duckdb-se/config/lake/), [Backup and restore](https://tusamarco.github.io/percona-server-duckdb-se/operations/backup/) |
| 2. Upgrade from a DuckLake lake | [Upgrading](https://tusamarco.github.io/percona-server-duckdb-se/install/upgrading/) |
| 2. Turn it off and on at runtime | [Server configuration](https://tusamarco.github.io/percona-server-duckdb-se/config/server/#turn-it-off-and-on-at-runtime) |
| 3. Create tables, data types and collations | [Tables with a DuckDB copy](https://tusamarco.github.io/percona-server-duckdb-se/using/tables/) |
| 4. Load, unload and drop | [Load and unload](https://tusamarco.github.io/percona-server-duckdb-se/using/load-unload/) |
| 5. Detach and reattach, `adopt_history_from` | [Detach and reattach](https://tusamarco.github.io/percona-server-duckdb-se/using/detach-reattach/) |
| 6. SELECT: thresholds, DECIMAL, YEAR / BIT / TIME, time zones | [Queries in DuckDB](https://tusamarco.github.io/percona-server-duckdb-se/using/queries/) |
| 6. LIKE, string functions, window functions, ROLLUP, GROUP_CONCAT, intervals | [SQL support](https://tusamarco.github.io/percona-server-duckdb-se/using/sql-support/) |
| 6. Live data or full history (`duckdb_history_scope`) | [History, purge and scope](https://tusamarco.github.io/percona-server-duckdb-se/using/history/) |
| 7. EXPLAIN | [EXPLAIN](https://tusamarco.github.io/percona-server-duckdb-se/using/explain/) |
| 8. DELETE, DELETE with purge | [History, purge and scope](https://tusamarco.github.io/percona-server-duckdb-se/using/history/) |
| 8. `duckdb_history_delete`, `duckdb_history_update`, undo | [History requests](https://tusamarco.github.io/percona-server-duckdb-se/using/history-requests/), [Functions](https://tusamarco.github.io/percona-server-duckdb-se/reference/functions/) |
| 9. DDL and the refresh of the copy | [DDL](https://tusamarco.github.io/percona-server-duckdb-se/using/ddl/), [DDL refresh](https://tusamarco.github.io/percona-server-duckdb-se/architecture/ddl-refresh/) |
| 10. Which tables are in the lake, history requests table | [INFORMATION_SCHEMA tables](https://tusamarco.github.io/percona-server-duckdb-se/reference/information-schema/) |
| 10. `duckdb_check_copy`, after a crash, reading the lake while MySQL is down | [Troubleshooting](https://tusamarco.github.io/percona-server-duckdb-se/operations/troubleshooting/) |
| 10. Refusal reasons | [Refusal codes](https://tusamarco.github.io/percona-server-duckdb-se/reference/refusals/) |
| 10. Status variables, monitoring | [Monitoring](https://tusamarco.github.io/percona-server-duckdb-se/operations/monitoring/), [Status variables](https://tusamarco.github.io/percona-server-duckdb-se/reference/status/) |
| 11. Parameters reference | [System variables](https://tusamarco.github.io/percona-server-duckdb-se/reference/variables/), [Status variables](https://tusamarco.github.io/percona-server-duckdb-se/reference/status/) |
| 12. Limitations | [Limitations](https://tusamarco.github.io/percona-server-duckdb-se/operations/limitations/) |

When the code changes, we update the manual: see
`project_duckdb/manual/README.md`.
