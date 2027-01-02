# DuckDB secondary engine: worklogs

Worklogs for the DuckDB secondary engine, one per function, in the style of
MySQL worklogs (Description, Requirements, Dependent Tasks, High Level
Architecture, Low Level Design), plus a Test Plan. The overall design is in
`duckdb-secondary-engine-design.md` (v0.7, 2026-12-26); each worklog refers to
it instead of repeating it, and the design document wins in case of conflict.

Numbering uses the local prefix DWL (DuckDB worklog) to avoid confusion with
MySQL WL numbers.

Status refers to the `duckdb-beta` branch, where finished work is integrated
after its tests; `9.7-duckdb`, the main line, was aligned with
`duckdb-beta` on 2026-12-21 (same code and library pins; the POC is the tag
`duckdb-poc`). These worklogs, this index and `ROADMAP.md` (the stages,
from skate to Formula One) are edited on the beta branches.

DWL#1 to DWL#8 are the POC. DWL#9 to DWL#23 (created 2026-11-28) are the
work from POC to beta and to general availability, from the design
document's "Production readiness", "SQL gaps by priority", "Phased plan"
and "Open questions"; each says its target (Beta or GA), the target being
a proposal to agree. DWL#24 (created 2026-12-04) came from a discussion
with Marco on indexes in the DuckDB copies, DWL#25 (created 2026-12-11)
from a proposal for vector search in the copies, DWL#26 (created
2026-12-19) collects optimizations measured or designed and parked until
a measurement asks for them.

| ID | Title | Status | Depends on |
|---|---|---|---|
| [DWL#1](DWL-01-build-integration.md) | Build integration of DuckDB, DuckLake and CRoaring | Implemented, verified; DuckLake and CRoaring removed 2026-12-17 (DuckDB is the only submodule) | none |
| [DWL#2](DWL-02-plugin-infrastructure.md) | Plugin infrastructure, configuration and DuckLake storage | Implemented (2a, executor pool); MTR `duckdb_plugin`; 2026-11-25: storage moved to a native DuckDB file, `repository.duckdb`, with a one-time migration of DuckLake lakes (removed 2026-12-17: such a lake now refuses the start and names the tag `duckdb-ducklake-migration`; MTR `lake_ducklake_refused`) | DWL#1 |
| [DWL#3](DWL-03-secondary-load-unload.md) | Secondary tables: SECONDARY_LOAD and SECONDARY_UNLOAD | 3a implemented, under test; 3b (reattach, resync, adopt_history_from, structure check, confirmed discard, two-transaction load) implemented, verified on a throwaway instance; MTR `duckdb_plugin`, `history`, `foreign_keys`, `json_geometry` | DWL#2 |
| [DWL#4](DWL-04-binlog-applier.md) | Change propagation: binlog applier | 4a verified; 4b implemented, under test; 4c-1 implemented, under test (gaps and repoint verified); 4c-2 implemented, under test; 4d (DDL refresh, compressed payloads) implemented, verified on a throwaway instance; MTR `applier`, `super_read_only`, `binlog_reset`, `ddl_wait`, `json_geometry` | DWL#3 |
| [DWL#5](DWL-05-history-retention.md) | History retention: purge marker and archive marks | Implemented (fixed purge tag, counters, `duckdb_history_scope` and `DUCKDB_HISTORY_READER`), verified on a throwaway instance; MTR `history` | DWL#4 |
| [DWL#6](DWL-06-query-offload.md) | Query offload through the external executor | Done for the POC (2026-11-28); the remaining SQL coverage continues in DWL#9. 6a (single table, external executor, read your own writes) and 6b (expressions, PAD SPACE collations, TIMESTAMP constants) verified on the reference instance; 6c-1 (joins, semi/anti joins, derived tables, views, CTEs) and 6c-2 (UNION, INTERSECT, EXCEPT) verified on the reference instance; 6c-3 (subqueries) implemented, verified on a throwaway instance; types, DECIMAL overflow, LIKE, grouped CHAR, function review implemented, MTR tests; T1 parameters and variables, T2 DuckDB errors at the start of execution, JSON and spatial columns (2026-11-23); NOW() family, CAST / CONVERT, DATE_FORMAT, NOT EXISTS as anti join (2026-11-24), MTR tests; TPC-H 22 of 22 | DWL#3, DWL#4, DWL#5 |
| [DWL#7](DWL-07-full-scope-guard.md) | FULL scope guard plugin | Implemented (duckdb_guard audit plugin), verified on a throwaway instance; MTR `guard` | DWL#6 |
| [DWL#8](DWL-08-history-maintenance.md) | History maintenance: `duckdb_history_delete` and `duckdb_history_update` (loadable functions; local by default, replicated through the binary log on request) | Done (2026-11-29): `duckdb_history_delete`, `duckdb_history_update`, `duckdb_history_count`, undo per table, local and replicated mode (MTR `history_request_local`, `_update`, `_undo`, `_replicated`, `_rpl`); part of the POC | DWL#4, DWL#5, DWL#6, DWL#7 |
| [DWL#9](DWL-09-sql-coverage-extension.md) | SQL coverage extension: window functions, `_ci` LIKE, TIMESTAMPDIFF / STR_TO_DATE, named time zones, ROLLUP, GROUP_CONCAT, CAST rest, ... | Beta items done, merged into `duckdb-beta` 2026-12-11; GA items (7 to 12) open — target Beta (high priority), GA (rest). Done: item 2 (`_ci` LIKE, string expressions, DISTINCT / set operations, LOCATE; 2026-12-01 to 12-04), item 13 (dependent GROUP BY columns, 2026-12-02), item 1, window functions (1a ranking, 1b aggregates over a window and frames, 2026-12-04; 1c LEAD / LAG, FIRST / LAST / NTH_VALUE, INTERVAL frames, 2026-12-05), item 3 (3a TIMESTAMPDIFF and MySQL's warnings raised from DuckDB, 2026-12-05; 3b intervals of any unit, 2026-12-06; 3c STR_TO_DATE through MySQL's parser, 2026-12-07), item 6 (6a BIT_AND / OR / XOR, STD / VARIANCE; 6b GROUP_CONCAT; 2026-12-07), item 5 ROLLUP and GROUPING() (2026-12-08), 7a YEAR as a number and checked unsigned subtraction, 7b simple CASE on ENUM / SET (2026-12-09), 7c expressions in MySQL's temporary tables (2026-12-10): the gaps found by windmills_htap closed; item 4 named time zones (2026-12-10), 5b CUBE / GROUPING SETS, ROUND of DOUBLE and ENUM ordered through derived tables (2026-12-11): **Beta items done** (7 to 12 are GA); follow-up 2026-12-26: `duckdb_offload_ungrouped_columns` (REFUSE | ANY_VALUE, MTR `offload_ungrouped`) | DWL#6 |
| [DWL#10](DWL-10-crash-safety-consistency.md) | Crash safety and consistency check | Done (merged into `duckdb-beta` 2026-12-13): 10a crash points and `crash_*` tests, 10b lag and gap tests (two bugs fixed), 10c `duckdb_check_copy()`, 10d `crash_loop.sh` (5 kills under load, PASS on a debug instance); still to run: hours of the crash loop on a release build (thebeast). Libraries checked at the merge: DuckDB v2.0.1, CRoaring v5.6.1, DuckLake kept at 55cc50cf (both removed 2026-12-17) | DWL#3, DWL#4, DWL#8 |
| [DWL#11](DWL-11-apply-throughput-ddl-refresh.md) | Apply throughput, lag targets and refresh after DDL (non-blocking, incremental) | Done 2026-12-16, merged into `duckdb-beta` 2026-12-17 (full MTR suite: 85 of 86 then the one test fixed and passing; lag targets left to the beta users' workloads) — target Beta (must-have); first measurement 2026-12-07 (sysbench-tpcc on thebeast: larger batches keep up with 498 writers, defaults too small); 11a timings 2026-12-13, 11d column changes in place 2026-12-13; 11c-1 fix (purges kept by a history refresh) 2026-12-13; check / resync deadlock with a refresh fixed 2026-12-14; concurrent loads into a new schema fixed 2026-12-14; second measurement and 11b adaptive batches 2026-12-14; 11c-2 refreshes on a worker thread 2026-12-15; reader profiled 2026-12-15 (malloc and per-row copies about 40% of the reader), collapse-key bug fixed (VARBINARY / DOUBLE / composite text keys); the applier keeps the binary logs it needs from PURGE / expiry (false gap fixed); 11g read path without copies 2026-12-15 (reading -35 to -38% per transaction); 11h reading overlaps committing 2026-12-16 (catch-up +26% at equal commit cost; the DuckDB commit, mostly checkpoints, is now the limit); 11f lag and rows applied per table in DUCKDB_TABLES 2026-12-16; 11e closed as not needed (reading no longer the limit) | DWL#4 |
| [DWL#12](DWL-12-resource-governance.md) | Resource governance: per-query memory, short queries behind heavy ones, container-aware CPUs | Done 2026-12-21 (branch `duckdb-beta-dwl12`, merged into `duckdb-beta`): design 2026-12-17; step 1 measured; step 2 lanes for short and heavy queries done 2026-12-18 (MTR `query_lanes`); step 3 out of memory done 2026-12-19 (MTR `query_out_of_memory`); step 4 memory gate measured and parked in DWL#26 (2026-12-19); step 5 `duckdb_checkpoint_threshold` default 256 MiB and `duckdb_wal_bytes` done 2026-12-19 (MTR `checkpoint_threshold`), checkpoint thread parked in DWL#26; step 6 batch byte cap `duckdb_apply_batch_max_bytes` default 1 GiB and retry of large transactions out of memory done 2026-12-20 (MTR `apply_batch_bytes`, `apply_large_out_of_memory`); step 7 CPUs available from the CPU affinity and the cgroup CPU quota done 2026-12-20 (unit tests `DuckdbCpus`); library check 2026-12-21 (DuckDB v2.0.1 is the latest release); full suite 2026-12-21: `query_lanes` failed on a reused server (lane history trim), fixed, then 91 of 91 passed, unit tests 54 of 54; reference manual added with the merge — target Beta (must-have) | DWL#2, DWL#6 |
| [DWL#13](DWL-13-storage-space-lifecycle.md) | Storage space lifecycle: repository size, checkpoints, compaction | Done, merged into `duckdb-beta` 2026-12-30 (b53b1e39ede; full MTR suite 114 tests, 119 runs, and unit tests 54 passed; DuckDB v2.0.1 still the latest). Branch `duckdb-beta-dwl13`: tests A and B recorded 2026-12-27 (A: 3 days of updates and plain deletes, the file 3,202,887,680 bytes throughout, blocks reused, 40.5% of the file free at the end; B: unload and reload, free blocks reused, no growth); step 2 coded 2026-12-28: lake file, used and free bytes and binary logs held as status variables, `DUCKDB_TABLES.DATA_BYTES` computed only when read (MTR `lake_space`); step 3 coded 2026-12-29: when the binary log disk runs short while the applier holds logs, `duckdb_binlog_disk_action` STOP (a source `super_read_only`, a replica `STOP REPLICA IO_THREAD`) or NONE, limit `duckdb_binlog_disk_min_free` (MTR `binlog_disk_stop`, `binlog_disk_stop_rpl`; bug fixed first: freshness wait after a rotation, MTR `offload_wait_rotation`); step 4 coded 2026-12-29: `duckdb_rewrite_copy` (one copy rebuilt in load order inside DuckDB, archived rows after the live ones, InnoDB writes never wait) and `duckdb_compact_lake` (the repository copied into a new file without free space, checked, swapped; crash recovery at open), both BACKUP_ADMIN (MTR `rewrite_copy`, `compact_lake`); tests C-E done 2026-12-30 (`perf/results-2026-12-30-dwl13-space-cde.txt`: the file grows linearly with the archive, history requests free space inside it, 55.8% free after D, a compaction gives back 64%; one InnoDB secondary index found corrupt by `CHECK TABLE`, the copy identical) — target Beta (must-have) | DWL#2, DWL#4, DWL#8 |
| [DWL#14](DWL-14-backup-restore-provisioning.md) | Backup, restore and replica provisioning | Beta steps done, merged into `duckdb-beta` 2026-12-26 (130cfeb7d33; full MTR suite 102 tests and unit tests 54 passed); open: 14e (waits for the XtraBackup team), 14h on hold, manual test 53 step 15 (sysbench); `gtid_set` in the export manifest done 2026-12-26 (branch `duckdb-beta-dwl14X`): a server provisioned from an export replicates with `SOURCE_AUTO_POSITION = 1` (MTR `export`, `export_gtid_debug`, hand test 58g) — target Beta (must-have); design note agreed 2026-12-21 (binary log segment for the hot backup, CLONE if the protocol allows it); 14a done 2026-12-22: `duckdb_backup_begin()` for a backup with XtraBackup while nothing commits, the restore recognized at start (Previous_gtids plus gtid_purged equal to the cut) or refused, MTR `backup_restore`, manual test 53 with XtraBackup 9.7.2-3; 14b online backup coded 2026-12-22: `duckdb_backup_end()` copies the binary log segment written during XtraBackup, the restore replays it up to InnoDB's point (resumed after a crash), DDL during the backup refused, MTR `backup_restore` and `backup_restore_debug`, manual test 53 rewritten and run with XtraBackup under a write load on 2026-12-23 (sysbench step 15 still to run); 14d CLONE 2026-12-23: the clone plugin cannot carry the copy (engines in no defined order, DuckDB before InnoDB in the spike), so the two functions go around CLONE INSTANCE and the copy is moved by hand (manual, Backup and restore), tested by hand with a write load, test 54; bug fixed first: the applier refuses a binary log the copies do not follow (MTR `applier_foreign_binlog`); 14c point-in-time recovery 2026-12-23: `mysqlbinlog | mysql` after a restore, tagged purges keep their tag (manual test 55, no code); 14h logical backup: proposal for the mydumper maintainers (`DWL-14h-mydumper-proposal.md`), on hold until Marco discusses it; 14f restore of one table's history: local `duckdb_history_restore` from a backup under the new `duckdb_restore_path` done 2026-12-23 (MTR `history_restore`), its undo and the replicated mode (`"replicate": true`, each server reads the backup from its own `duckdb_restore_path`, MTR `history_restore_rpl`) the same day, hand test 56 passed (14f done); 14g import and export, design agreed 2026-12-24 (`duckdb_files_path`, batches with a manifest, live rows through InnoDB in chunks, archived rows into the copy): 14g-1 `duckdb_export` done 2026-12-24 (MTR `export`, manual page Import and export); 14g-2 `duckdb_history_import` done 2026-12-24 (archived rows from a batch into the history copies, every value checked against MySQL, local and replicated, MTR `history_import` and `history_import_rpl`, hand test 57 passed 2026-12-25); 14g-3 `duckdb_import` done 2026-12-25 (live rows of a batch into InnoDB in chunks of INSERTs with the caller's account, then to the copies by the applier and to the replicas by replication; modes insert / missing / replace, resume with `skip`, MTR `live_import` and `live_import_rpl`), hand test 58 passed 2026-12-25 (a new server provisioned from a FULL export under a write load, then a replica from the export position), bug fixed first: a KILL during a loadable function's DuckDB task now reports `interrupted`; bug fixed before the merge (2026-12-26, found by MTR `crash_load`): the reader starts only once the server is operating, so after a crash the check of the last applied GTID sees a complete `gtid_executed` | DWL#2, DWL#4, DWL#5 |
| [DWL#15](DWL-15-ci-quality-gates.md) | CI and quality gates: CI, sanitizers, differential testing, performance regression | Planned — target GA (moved from Beta 2026-12-24) | all |
| [DWL#16](DWL-16-target-release-portability.md) | Target release and portability: Percona Server, upstream MySQL 9.7, 8.4 | In progress (branch `duckdb-beta-dwl16`): 16a upstream MySQL 9.7.4 built and tested 2026-12-27 (one difference: SET_VAR cannot set plugin variables there); 16b the guard refuses a SET_VAR on a `duckdb_` variable that would be ignored (also FULL without the privilege on Percona Server), the full suite passes on both servers (2026-12-28: Percona 105/105, MySQL 104 + 1 skipped); 16c 8.4 assessed 2026-12-28, the port decided as the last step of GA; 16d (a replica of an RDS / Aurora source) is a documentation analysis and a test plan Marco runs in parallel, outside the Beta and GA plan — target Beta (MySQL 9.7), last step of GA (8.4) | DWL#1 |
| [DWL#17](DWL-17-history-retention-completion.md) | History retention completion: partition archiving, history name, erasure | 17a-17d done, full suite passed 2027-01-02, merge left (branch `duckdb-beta-dwl17`): rule "no design may lose history" (Marco); 17a tagged TRUNCATE / DROP / TRUNCATE PARTITION archive the removed rows, done (MTR `history_ddl_archive`, `history_ddl_archive_rpl`, status `duckdb_history_ddl_mixed_windows`); 17b durability enforced, done (MTR `history_durability`: load requires `innodb_flush_log_at_trx_commit=1`, the guard refuses changing it or `sync_binlog` while history copies exist, a server started without them stops writes); 17c erasure procedure done (manual `operations/erasure.md`, new `duckdb_history_redact` for request statements that keep the subject's data, MTR `history_erasure_rpl`); 17d history name: history views (`duckdb_history_view`, marker `duckdb_history`, MTR `history_view`, `history_view_rpl`), 17d-2 done 2027-01-01, 17d-3 `archived_at` column of the view done 2027-01-01; 17e (AS OF, every row version) measured and parked 2027-01-02 (DWL#26 item 7) — target GA | DWL#3, DWL#5, DWL#8 |
| [DWL#18](DWL-18-table-type-coverage.md) | Table and type coverage: tables without primary key, VECTOR, DECIMAL above 38, partial JSON | Planned — target GA | DWL#3, DWL#4, DWL#6 |
| [DWL#19](DWL-19-security-encryption.md) | Security: encryption at rest, encrypted binary logs, privilege review | Planned — target GA | DWL#2, DWL#4 |
| [DWL#20](DWL-20-observability-completion.md) | Observability completion: refusal reasons aggregated, lag per table, repository size | Planned — target GA | DWL#4, DWL#6 |
| [DWL#21](DWL-21-packaging.md) | Packaging: packages, container image, size, ICU | Planned — target GA | DWL#1, DWL#16 |
| [DWL#22](DWL-22-upgrade-policy.md) | Upgrade policy: repository version, DuckDB upgrades, server upgrades | Planned — target GA | DWL#1, DWL#2 |
| [DWL#23](DWL-23-operations-guide.md) | Operations guide: sizing, monitoring, runbooks | Planned; monitoring and troubleshooting pages in the reference manual (2026-12-21) — target GA | all |
| [DWL#24](DWL-24-data-layout-and-indexes.md) | Data layout and indexes for every selective access (equality, IN, ranges, several columns, joins), on live and archived rows: zone maps, DuckDB ART indexes (within their limits), clustering, live and archived rows apart, generator rewrites, own key-to-rowid tables if needed | Code steps merged into `duckdb-beta` 2026-12-29 (b4eab97c00c; full MTR suite 108 tests, 114 runs, and unit tests 54 passed); open: the release measurements of 24a and 24b (`tests_to_run/DWL-24a-in-list-test-plan.md`, `DWL-24b-cluster-by-test-plan.md`), question S7 (top-N on a clustered copy). Branch `duckdb-beta-dwl24`, 2026-12-28: 24a the leftmost key column's values as an IN list next to the applier's key join (integers, at most 16 values; MTR `applier_leftmost_in`), sysbench confirmation to run; 24b clustering at load, attribute `cluster_by` (sorted in runs of at most a quarter of `duckdb_memory_limit`, so the temporary directory never holds the table; `DUCKDB_TABLES.CLUSTER_BY` / `CLUSTER_RUNS`; MTR `cluster_by`, `cluster_by_runs_debug`), committed 2026-12-28, release measurement to run; 24c the offload tests on clustered copies (debug point `duckdb_load_cluster_auto`, all 45 pass; five tests run both ways through `.combinations`), done 2026-12-28. Measured 2026-12-05 (perf/results-2026-12-05-dwl24-spike.txt): indexes deferred; live / archived apart with DWL#13 — target Beta | DWL#3, DWL#4, DWL#5, DWL#7, DWL#9, DWL#11, DWL#12, DWL#13 |
| [DWL#25](DWL-25-vector-search.md) | Vector search in the DuckDB copy: VECTOR columns as FLOAT[n], exact nearest-neighbour search with filters and history, the plugin's own distance functions so it runs on Oracle MySQL as on Percona Server (no dependency on Percona's DISTANCE() or HNSW index) | Proposal (created 2026-12-11): four points for Marco (approximate vs exact, an index in DuckDB, function names, priority) | DWL#3, DWL#4, DWL#10, DWL#16 |
| [DWL#26](DWL-26-future-optimizations.md) | Future optimizations: ideas measured or designed and parked, each with the signal to revisit it (1: memory gate on the heavy lane, from DWL#12; 2: parallel apply, from DWL#11; 3: indexes in the copy, from DWL#24; 4: a checkpoint thread, from DWL#12; 5: LOAD DATA for the live import, from DWL#14; 6: top-N on strings, from DWL#24 S7; 7: row versions and AS OF, from DWL#17) | Collection (created 2026-12-19) | the worklog each item comes from |

Done 2026-11-15/16: replica test (test plan section 18, with the guard and
super_read_only fixes), `INFORMATION_SCHEMA.DUCKDB_TABLES` (the registry as a
table: copies with their state, history flag, primary key, weight columns,
load position; section 35), the types YEAR, BIT, TIME, ENUM and SET
(DWL-03, DWL-06; sections 36-38).

Done 2026-11-17: tutorial (`TUTORIAL.md`), foreign keys allowed, DECIMAL
beyond 38 digits (`duckdb_decimal_overflow`), LIKE on binary collations,
grouped CHAR in joins, function review (dates, numbers, strings; DWL-06),
TPC-H check 19/22 (sections 39-42, `tpch/README.md`). Next (design doc
plan): data check for grouped strings (Q16, Q22), Q21, HammerDB run on the
release build, the 9.7 / 8.4 decision, production hardening (crash and
consistency tests, compaction, lag, resource governance, backup), then
translations by real usage (design doc "Production readiness" and "SQL
gaps by priority").

Done 2026-11-18: review fixes (REVERSE by code points, FLOAT sent as FLOAT,
literals over 38 digits refused, DECIMAL overflow by error type),
`duckdb_offload_float_aggregates` (default APPROXIMATE),
`duckdb_offload_wait_timeout_ms`, offload counters (MTR `offload_counters`,
26 tests). **TODO from now**: design doc "TODO from 2026-11-18: limits that
stop a result set" (T1 prepared statements and variables, T2 DuckDB errors
during execution, T3 FULL scope survival, T4 loadability, T5 concurrency,
leftovers B1, D1, E1).

Done 2026-11-19 to 2026-11-24: T0 (the statement after a DDL waits for the
copy refresh, `duckdb_ddl_wait_refresh`, with progress), T1, T2, JSON and
spatial columns loadable, T3 translations (NOW() family, CAST / CONVERT,
DATE_FORMAT), TPC-H 22 of 22 (Q21 at scale factor 100: 5.2 s on the release
build). MTR suite: 37 tests; unit tests `duckdb_apply-t`: 41. Next: functions
on TIMESTAMP columns (design doc "TODO from 2026-11-18").

Done 2026-11-25: the lake storage moved from DuckLake to a native DuckDB
database file, `repository.duckdb` (DuckLake scans were 2-3x slower); a DuckLake
lake of an earlier version is migrated at the first start (DWL-02, design
document "Storage"; the migration was removed on 2026-12-17 with DuckLake). DuckLake compaction and snapshot expiry no longer apply.

Done 2026-11-25/26 (DWL-06, "Performance review against AliSQL and
MariaDB"): correlated subqueries as LATERAL, EXISTS / IN / NOT EXISTS inside
OR, fewer DECIMAL casts, CHAR without rtrim(), constant SUBSTRING; the file
renamed `repository.duckdb`. HammerDB TPROC-H SF100 (2026-11-28, AliSQL and MariaDB rerun): within 1.08x of AliSQL's total at 1-8 VUsers and ahead of MariaDB; at 16 VUsers 1.13x AliSQL's and 1.01x MariaDB's total (all three engines completed) (`.github/README.md`, Performance). MTR suite: 44 tests; unit tests: 42.

Done 2026-11-27: `duckdb_max_concurrent_queries` (query slots; a killed
query is never retried on InnoDB), `duckdb_tmp_path`, leftover spill files
removed at startup, `tpch/tpch_spill_check.sh`, PMM dashboard row
"Offloaded queries now"; DWL#8 design note (history maintenance). MTR
suite: 46 tests; unit tests: 42.

Done 2026-12-17: DuckLake and CRoaring removed from the build (branch
`duckdb-beta-ducklake`, merged into `duckdb-beta`), with
`duckdb_lake_relocate`; the tag `duckdb-ducklake-migration` marks the last
version that migrates a DuckLake lake, and a lake never migrated refuses
the start and names it (MTR `lake_ducklake_refused`). Parquet stays
readable and writable through DuckDB's own extension (DWL#14). The
documents reviewed against the beta code (design document v0.6, HOWTO,
TUTORIAL, test plan, READMEs). MTR suite: 86 tests; unit tests: 51.

Done 2026-12-21 (with DWL#12): the reference manual, https://tusamarco.github.io/percona-server-duckdb-se/
(source `manual/`, MkDocs, published from the `gh-pages` branch), replaces
`HOWTO.md`, which now maps its old sections to the manual's pages. The
variable and status reference is generated from the code and a running
server (`manual/tools/gen_reference.py`).

Done 2026-12-29: DWL#24 code steps merged into `duckdb-beta`
(b4eab97c00c); the full MTR suite (108 tests, 114 runs with the
clustered combinations) and the unit tests (54) passed on the branch
afterwards: IN list on the leftmost key column in the applier (24a),
`cluster_by` with sorted runs (24b), offload tests on clustered copies
(24c). Release measurements of 24a and 24b are Marco's plans in
`tests_to_run/`.

Done 2026-12-26: DWL#14 merged into `duckdb-beta` (130cfeb7d33) after the
full MTR suite (102 tests) and the unit tests (54) passed: backup and
restore with XtraBackup (14a, 14b), point-in-time recovery (14c), new
replica with CLONE (14d), restore of one table's history (14f), export,
history import and live import (14g). With it:
`duckdb_offload_ungrouped_columns` (REFUSE | ANY_VALUE, DWL#9 follow-up)
and the fix of the reader start race (the reader waits for the server to
be operating). MTR suite: 102 tests; unit tests: 54; 40 variables; 79
status variables.

Lessons from the comparison with other implementations (2026-12-21, the
manual's "Comparison with other implementations"), each an action in a
worklog:

| # | Learned from | What we do better | Where |
|---|---|---|---|
| 1 | DBTrail | CI on every supported server, sanitizers, race checks | DWL#15 req. 1-3, 6 |
| 2 | DBTrail | Randomized copy checker under random DML | DWL#15 req. 7 (queries: req. 4) |
| 3 | DBTrail | Point-in-time reads (`AS OF`) and every row change kept | parked 2027-01-02: DWL#26 item 7 |
| 4 | DBTrail | Managed clouds: DUCKDB_SE on a replica of RDS / Aurora | DWL#16 req. 5 |
| 5 | AliSQL | Replication crash tests | DWL#15 req. 8 |
| 6 | AliSQL, MariaDB | Early users on real workloads (beta program) | DWL#21 req. 7 |
| 7 | MariaDB | Joins of copied tables with InnoDB-only tables | DWL#9 item 15 |
| 8 | MariaDB | Packages for every supported server | DWL#21 req. 6, DWL#16 |
| 9 | Own limits | XtraBackup integration (quiesced backup 14a and online backup 14b, 2026-12-22; CLONE procedure 14d, 2026-12-23; logical backup 14h on hold) | DWL#14 req. 1-2 |
| 10 | Own limits | Giving file space back | DWL#13 req. 3 |
| 11 | Own limits | Upgrade path for the file format and DuckDB | DWL#22 req. 2 |
| 12 | Own limits | History tables with `sync_binlog` other than 1: refused at load, kept at 1 while history copies exist (DWL#17 17b, 2026-12-31) | done |
| 13 | Own limits | Freshness for every session, not only its own writes | DWL#9 item 14 |
| 14 | Own limits | Binary logs kept for a stuck applier: alert and policy | DWL#13 req. 6, DWL#20 req. 8 |
| 15 | Own limits | UPPER / LOWER, REGEXP, JSON functions, recursive CTEs | DWL#9 items 10, 11 |
| 16 | All | A reproducible benchmark against the others, DBTrail included | DWL#15 req. 9 |
| 17 | All | More than one developer: reviewers and contributors | Marco, in progress |

AliSQL's per-key collapse of changes was considered and is already done
(the applier collapses per primary key since DWL#4).

Development order follows the table. DWL#6 must not be enabled before DWL#4:
without the applier, DML on InnoDB does not reach DuckDB and offloaded queries
would return stale data. Its translation code can be developed earlier, with
offload kept off.

How to build, configure and use what is implemented: the reference manual,
https://tusamarco.github.io/percona-server-duckdb-se/ (source in `manual/`; `HOWTO.md` now maps
its old sections to the manual's pages), and `TUTORIAL.md` (step by step guide).

What offloaded queries can contain, against the SQL standard: the **SQL
coverage tracker** in `duckdb-secondary-engine-design.md` (update it with
every step that changes coverage). TPC-H / HammerDB readiness and its plan:
`tpch/README.md` (19 of 22 queries offloaded on 2026-11-17; 22 of 22 since
2026-11-23).

Manual test commands for what is implemented: `tests_to_run/manual-test-plan.md` (and the MTR suite
`storage/duckdb/mysql-test/duckdb`). Every plan Marco runs by hand or on his
benches (DWL-11, DWL-13, DWL-14, DWL-16, DWL-24) is in `tests_to_run/`,
with an index in its README (2026-12-29).

Outside the POC, now in their worklogs: encryption (DWL#19), DROP PARTITION
as purge and the `orders_history` name (DWL#17), backup integration
(DWL#14); compaction and snapshot expiry became obsolete with native
storage (2026-11-25).
(The freshness wait, `duckdb_offload_wait_applied`, and DDL on history
tables, by refresh with the archived rows kept, were added to the POC.)

Conventions for all worklogs:

- No core server code changes: all code lives in `storage/duckdb/`,
  `extra/duckdb/` and `cmake/duckdb.cmake`.
- Every behavior change gets a test in the MTR suite
  `storage/duckdb/mysql-test/duckdb` (since 2026-11-15), or in
  `tests_to_run/manual-test-plan.md` when it needs restarts, a replica or long runs.
- Items marked "to verify" must be confirmed in the 9.7 source or by a test
  before the code relies on them. Items marked "proposal" need Marco's decision.
