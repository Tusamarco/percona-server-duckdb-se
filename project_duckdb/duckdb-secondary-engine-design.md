# DuckDB as a MySQL Secondary Engine

**Design and Implementation Plan**

Status: v0.7, 2026-12-26: the POC and the beta worklogs DWL#9 (SQL coverage), DWL#10 (crash safety), DWL#11 (apply throughput), DWL#12 (resource governance) and DWL#14 (backup, restore and provisioning, Beta steps) are implemented, and the design below describes the code of the `duckdb-beta` branch (decisions taken during development are marked with their date). Owner: Marco. Target: Percona Server for MySQL; built on Percona Server 9.7.4-4 since 2026-12-12 (the POC on 9.7.2-2); target release 9.7, Percona Server and upstream MySQL, with the 8.4 port as the last step of GA (decided 2026-12-28, DWL#16). Step by step status: `worklog-index.md`; user guides: the reference manual (https://tusamarco.github.io/percona-server-duckdb-se/, source in `manual/`) and `TUTORIAL.md`.

Changes from v0.6 (2026-12-17 to 2026-12-26):

- Resource governance (DWL#12, merged 2026-12-21): lanes for short and heavy queries, out of memory refused with a reason or retried by the applier, `duckdb_checkpoint_threshold` (256 MiB), the batch byte cap `duckdb_apply_batch_max_bytes` (1 GiB), CPUs available from the CPU affinity and the cgroup CPU quota. Memory gate and checkpoint thread parked (DWL#26).
- Backup, restore and provisioning (DWL#14, merged 2026-12-26 as 130cfeb7d33): `duckdb_backup_begin` / `duckdb_backup_end` around XtraBackup, quiesced (14a) and online with the binary log segment (14b); point-in-time recovery with `mysqlbinlog` (14c); a new replica with CLONE as a procedure around the two functions (14d); `duckdb_history_restore` of one table's history from a backup, local or replicated, with undo (14f, `duckdb_restore_path`); `duckdb_export`, `duckdb_history_import` and `duckdb_import` of batches of Parquet, CSV or JSON files (14g, `duckdb_files_path`). Section Durability of the history.
- `duckdb_offload_ungrouped_columns` (REFUSE | ANY_VALUE, 2026-12-26): columns neither grouped nor aggregated without `ONLY_FULL_GROUP_BY`, offloaded on request (SQL coverage tracker).
- Bug fixes: the applier refuses a binary log the copies do not follow (2026-12-23, MTR `applier_foreign_binlog`); the reader starts only once the server is operating, so `gtid_executed` is complete after a crash (2026-12-26); a KILL during a loadable function's DuckDB task reports `interrupted` (2026-12-25).
- Data layout (DWL#24, merged 2026-12-29 as b4eab97c00c): the applier adds the leftmost primary key column's values as an IN list to its key joins (24a); the table attribute `cluster_by` stores a copy sorted by one column, in sorted runs of at most a quarter of `duckdb_memory_limit` (24b, `DUCKDB_TABLES.CLUSTER_BY` / `CLUSTER_RUNS`); the offload tests also run on clustered copies (24c). Section Initial load.
- MTR suite: 118 tests (123 runs with the clustered combinations); unit tests: 56; 42 variables; 86 status variables; four plugins in the library.

Changes from v0.5 (2026-11-27 to 2026-12-17):

- SQL coverage (DWL#9, merged 2026-12-11): window functions; LIKE, string expressions, DISTINCT, set operations and LOCATE on non-binary collations through MySQL's own code registered as DuckDB functions (`duckdb_mysql_functions.cc`); TIMESTAMPDIFF, intervals of any unit, STR_TO_DATE; named time zones; ROLLUP, CUBE, GROUPING SETS, GROUPING(); BIT_AND / OR / XOR, STD / VARIANCE, GROUP_CONCAT; unsigned subtraction checked in DuckDB. Detail in the SQL coverage tracker.
- Crash safety and consistency check (DWL#10, merged 2026-12-13): crash points at every step of a batch, a large transaction, a load, a refresh and a history request (`crash_*` MTR tests), `crash_loop.sh` (kill -9 under load), and `duckdb_check_copy()`, which compares a copy with InnoDB row by row.
- Apply throughput (DWL#11, merged 2026-12-17): a committer thread commits one batch while the reader reads the next (11h); batches grow up to 16 times while the applier is behind (11b); a rebuild after DDL runs on a refresh worker while the other tables go on (11c-2); column changes are applied in place (11d); the read path no longer copies rows (11g); time split and lag per table (11a, 11f: `APPLY_LAG_SECONDS`, `APPLIED_ROWS` in `DUCKDB_TABLES`). Bug fixes: the exact collapse key (VARBINARY, DOUBLE, composite keys), the binary log the applier still needs protected from PURGE and expiry, rows purged between a DDL and its refresh kept in history copies (11c-1).
- DuckLake and CRoaring removed from the build (2026-12-17), with `duckdb_lake_relocate`: a DuckLake lake never migrated refuses the start and names the tag `duckdb-ducklake-migration`.
- Diagrams and the sections Architecture, Paths through the code, Change propagation, Freshness, Durability and Operations reviewed against the code; the plan sections written up to the POC moved to Appendix C, and Production readiness points to the worklogs.
- MTR suite: 91 tests; unit tests: 54; 78 status variables; four plugins in the library.

Changes from v0.4 (2026-11-18 to 2026-11-26):

- TPC-H 22 of 22 offloaded with identical results (Q16, Q21, Q22); HammerDB TPROC-H at scale factor 100 runs offloaded on the release build (Q21 fixed at that scale 2026-11-24: NOT EXISTS sent as an anti join, join keys kept outside EXISTS).
- Grouped string values in joins and grouped string expressions checked per group in the query (2026-11-22).
- JSON and spatial columns loaded (DuckDB JSON, BLOB); selecting, IS NULL and COUNT offloaded (2026-11-23).
- T0: the session's next statement after a DDL waits for the copy refresh, with progress (SHOW PROCESSLIST, Performance Schema stages, `DUCKDB_TABLES`); stale copies can be discarded also when the table exists.
- T1: prepared statement parameters, stored program and user variables translated. T2: DuckDB errors at the start of execution (out of memory, temporary disk full) send the query to InnoDB.
- T3 (part): NOW() and the other clock functions, CAST / CONVERT of numbers and dates, DATE_FORMAT.
- Monitoring: lag, state, memory, spill and query time status variables, PMM / Grafana dashboard (`monitoring/`); plugin version and commit in `INFORMATION_SCHEMA.PLUGINS` and `duckdb_version`; binary log reset handled.
- Diagrams of the write and query paths ("Paths through the code"); data type mapping section; TODO list T0-T5 ("TODO from 2026-11-18"). MTR suite: 44 tests; 42 unit tests.
- Storage moved from DuckLake to a native DuckDB database file, `repository.duckdb` (2026-11-25, Storage; named `lake.duckdb` for one day, renamed at startup); a DuckLake lake of an earlier version is migrated at the first start.
- External review (2026-11-26): writes that the binary log would not carry in full (`sql_log_bin = 0`, `binlog_format` STATEMENT / MIXED, `binlog_row_image` MINIMAL / NOBLOB) are refused by the guard on tables with a copy; the applier marks a copy stale when a partial row image or a statement-logged change reaches it anyway; `binlog_order_commits` switched OFF after the load stops the applier (MTR `binlog_safety`).
- Performance review against AliSQL and MariaDB (HammerDB TPROC-H SF100, 2026-11-25/26, DWL-06): correlated scalar / ALL / ANY subqueries printed as LATERAL, EXISTS / IN / NOT EXISTS inside OR as [NOT] EXISTS, DECIMAL arithmetic without redundant casts, CHAR columns compared without rtrim(), SUBSTRING with constant positions. Result: HammerDB TPROC-H SF100 (2026-11-28, AliSQL and MariaDB rerun): within 1.08x of AliSQL's total at 1-8 VUsers and ahead of MariaDB; at 16 VUsers 1.13x AliSQL's and 1.01x MariaDB's total (all three engines completed) (`.github/README.md`, Performance).

Changes from v0.3 (what the implementation added or changed, 2026-11-07 to 2026-11-17):

- All five POC features work end to end (DWL#1 to DWL#7), with an MTR suite of 26 tests, unit tests and a release-build performance run (offloaded queries 54x to 584x faster than InnoDB).
- DDL no longer unloads a copy: the applier refreshes it (archived rows kept), follows RENAME TABLE, and marks it stale only when it cannot follow (DWL#4 step 4d).
- History copies survive DROP TABLE and can be reattached, resynced or adopted by another table (DWL#3 step 3b).
- The applier is one reader thread that decodes, collapses and commits batches; the parallel prepare workers of v0.3 were not needed and are deferred.
- Collations: hidden weight columns (`__w_<col>`) give MySQL's exact semantics for every collation in comparisons, grouping, ordering and joins (DWL#6 step A).
- Types added: YEAR, BIT, TIME, ENUM, SET (hidden `__n_<col>` index column); exact DECIMAL division as MySQL computes it.
- Offload also when a large table is scanned (`duckdb_offload_min_rows`), with read-your-own-writes and error mapping (1242, 1317, 3024).
- The guard also stops UPDATE / DELETE of history tables under FULL and lets the plugin's own refresh pass `super_read_only`.
- `INFORMATION_SCHEMA.DUCKDB_TABLES`, lake relocation (`duckdb_lake_relocate`), tables with foreign keys (2026-11-17), replicas tested.
- DECIMAL results beyond 38 digits (`duckdb_decimal_overflow`), LIKE on binary collations, grouped CHAR in joins, the reviewed date / number / string functions (DWL#6); TPC-H 19 of 22 offloaded.
- New sections: production readiness checklist and SQL gaps by priority (plan steps 5-10), SQL coverage tracker (what queries can contain, kept current) and an updated phased plan with the TPC-H / HammerDB proof.

Changes from v0.2:

- Storage is DuckLake (DuckDB catalog file plus Parquet data files) under `<datadir>/duckdb_data`, configurable with `duckdb_data_path`. (Changed 2026-11-25: one native DuckDB file, `repository.duckdb`, section "Storage: native DuckDB file"; Parquet stays as an import and export format, DWL#14.)
- No change to core server code: everything lives in the plugin. Change propagation therefore uses a binlog reader inside the plugin, not commit hooks.
- Purge deletes are identified by a tagged GTID (`duckdb_avoid_purge`, configurable), replacing `duckdb_purge_mode`.
- Applier model: one binlog reader, parallel prepare workers, one committer with one DuckLake commit per batch.
- Query offload uses the server's external executor hook; SQL text is generated from the query block; joins are offloaded when all tables are DuckDB tables.
- A guard plugin in the same library makes FULL scope never fall back to InnoDB.
- Full list of plugin variables, startup sequence and directory checks.
- Build integration verified: DuckDB v2.0.0, DuckLake and CRoaring built inside one CMake run (ExternalProject) with the server's C++ standard (C++23), verified with C++20 and a smoke test.
- New section: POC scope. The phased plan is updated accordingly.

## Summary

We propose to build a secondary engine plugin that embeds DuckDB inside mysqld. InnoDB stays the primary store for writes and keeps only live data; selected tables get a columnar copy in DuckDB, stored in a native DuckDB database file, that also retains the full history, and the optimizer offloads eligible analytical queries to it. Analysts keep using the MySQL protocol, accounts and SQL, while large scans, aggregations and joins run vectorized on columnar data instead of row by row in InnoDB.

Purge deletes on InnoDB (removing old rows to keep the table small) are not applied to DuckDB as deletes: they are recorded as archive marks, so DuckDB can answer both "live data" and "full history" queries. Which of the two a query on the base table name sees is driven by a parameter at global, session and statement level.

Everything is implemented as a plugin, without changes to core server code. The secondary engine framework provides load, unload and offload; changes reach DuckDB through a binlog reader inside the plugin. The effort and risk concentrate in change propagation, plan translation, semantic equivalence, and the durability of the history, because DuckDB becomes the only copy of archived rows.

## Goals

- Run analytical queries on MySQL data with DuckDB vectorized execution, through the normal MySQL protocol.
- Keep InnoDB tables small, holding live data only, while the complete dataset stays queryable for OLAP in DuckDB.
- Let each server and each session choose whether a base table name means live data or the full history.
- Never return a silently different answer: when a query cannot be answered correctly, it fails with an explicit error.
- No change to core server code: the whole feature ships as one plugin library.

## Background

### DuckDB in brief

DuckDB is an embedded analytical database. It has no server process: it runs as a library inside the program that uses it. Data is stored by column, compressed, and processed in vectorized batches using all available cores. This makes it very fast for scans, aggregations and joins over many rows, and weak at point lookups and frequent small writes. Only one process can write to a DuckDB database at a time.

### DuckLake in brief

(Kept for the history of the design: since 2026-11-25 the copy is stored in a native DuckDB file, and since 2026-12-17 DuckLake is no longer built. See "Storage: native DuckDB file".)

DuckLake is a DuckDB extension that splits storage into two parts: a catalog (metadata, snapshots, table definitions) kept in an SQL database, and the table data kept as Parquet files in a data path. Every commit creates a snapshot; small changes can be kept in the catalog (data inlining, on by default with a threshold of 10 rows) until they are flushed to Parquet. DuckLake supports DuckDB, SQLite and PostgreSQL as catalog backends; we used a DuckDB file. The plugin stored the lake in DuckLake until 2026-11-25; it now uses a native DuckDB file (Storage). DuckLake stayed in the build only to migrate a lake of an earlier version, until 2026-12-17.

### Three ways to put DuckDB inside MySQL

| Approach | How it works | Main strength | Main problem |
|---|---|---|---|
| Storage engine | DuckDB implements the handler API; tables are created with ENGINE=DuckDB | Deepest integration, data lives only in DuckDB | The MySQL executor pulls rows one at a time, which discards vectorized execution; two-phase commit with the binlog and atomic DDL are hard to support |
| Secondary engine | InnoDB keeps the data; DuckDB holds a loaded copy and receives whole offloaded queries | DuckDB runs the complete query, so we keep its execution model | We must build change propagation and plan translation ourselves |
| Component or UDF | A loadable function runs SQL in DuckDB and returns JSON | Fast to build, no engine integration needed | No table semantics, no optimizer awareness, long queries run unmanaged inside mysqld |

The secondary engine is the approach that best matches how DuckDB works and the only one that supports the hot and cold split we want (live rows in InnoDB, full history in DuckDB), which is why we choose it here. Appendix A summarizes how AliSQL solved the storage engine problems instead.

### State of the framework and prior work

- MySQL ships the secondary engine framework and a test stub, the MOCK engine in storage/secondary_engine_mock. Its header states that no secondary engine is yet mature enough to be merged into mysql-trunk, so the stub exists to test the server code paths. The stub implements load_table() and unload_table() without storing data, offers no index access, and lets the MySQL executor run the plan (its rnd_next() returns end of file, so offloaded queries return no rows). The MTR suite in mysql-test/suite/secondary_engine shows the expected behavior from the SQL side.
- The framework in this tree also has an external executor hook: with the `USE_EXTERNAL_EXECUTOR` secondary engine flag (sql/handler.h) the server builds no iterators and hands each query block to `JOIN::override_executor_func` (sql/sql_optimizer.h, called from sql/sql_union.cc). No open-source engine uses it yet; we would be the first.
- HeatWave is the only production secondary engine from Oracle and it is closed source. Its user-facing syntax (SECONDARY_ENGINE, SECONDARY_ENGINE_ATTRIBUTE, SECONDARY_LOAD, use_secondary_engine) is in community MySQL and we reuse it as is.
- ShannonBase is an open-source MySQL fork, compatible with MySQL 8.4 LTS, whose Rapid engine is an in-memory column store working as a secondary engine. It offloads queries whose cost exceeds secondary_engine_cost_threshold, loads tables with a full scan at SECONDARY_LOAD, and keeps InnoDB and Rapid in sync through DML notification, which required server changes. It also requires a primary key on secondary tables.
- AliSQL, Alibaba's open-source MySQL 8.0.44 branch, integrates DuckDB as a storage engine. They explicitly rejected the secondary engine approach because it needs load, refresh and consistency state for two copies. Their design is summarized in Appendix A.

## Architecture

```
                                   mysqld
 +-----------------------------------------------------------------------+
 |  client session                                                       |
 |     |                                                                 |
 |     v                                                                 |
 |  parser --> duckdb_guard (audit): FULL scope, unlogged writes,        |
 |     |       wait after a DDL                                          |
 |     v                                                                 |
 |  optimizer --(offload?)---------------+                               |
 |     | no                              | yes                           |
 |     v                                 v                               |
 |  InnoDB executor            query block -> DuckDB SQL                 |
 |     |                       (external executor, results row by row)   |
 |     v                                 |                               |
 |  InnoDB --commit--> binary log        |                               |
 |  (live rows)           |              |                               |
 |                        | after_commit |                               |
 |                        v              |                               |
 |  binlog applier:                      |                               |
 |    reader thread --batch--> committer thread                          |
 |      | DDL: in place, or queued to the refresh worker                 |
 |      | purge-tagged deletes become archive marks                      |
 |      v                 v              v                               |
 |  executor pool: every DuckDB call runs here (large stacks)            |
 |                        |                                              |
 |                        v                                              |
 |  DuckDB (in memory) -- ATTACH repository.duckdb AS lake               |
 |                        |                                              |
 |  <duckdb_data>: repository.duckdb (+ WAL): copies with full history,  |
 |                 registry, applied position; tmp/: spills              |
 +-----------------------------------------------------------------------+
```

One DuckDB instance lives inside mysqld, in memory, with one native DuckDB database file, `repository.duckdb`, attached as `lake`. Each operation (an offloaded query, a load, a history request, the applier's work) opens its own DuckDB connection through `Lake::connect()` and closes it when done; sessions keep no DuckDB connection between statements. No DuckDB call runs on a MySQL thread: DuckDB plans statements recursively and overflows the small stack of connection threads, so every DuckDB call runs on a plugin-owned executor pool (`duckdb_executor_threads`, `duckdb_executor_stack_size`) while MySQL work stays on the session thread (DWL#2, DuckDB executor threads). DuckDB and its extensions are linked statically into the plugin library (DuckLake and CRoaring until 2026-12-17); DuckDB is MIT licensed, compatible with GPL-2.0 (third-party licenses to be confirmed for the SBOM).

The library `ha_duckdb.so` contains four plugins:

- `duckdb`: the secondary engine (load, unload, offload, applier, variables).
- `duckdb_guard`: an audit (event tracking) plugin that enforces the FULL scope rules (see Query offload) and lets the plugin's internal refresh pass `read_only` / `super_read_only`.
- `DUCKDB_TABLES`: an INFORMATION_SCHEMA plugin, `INFORMATION_SCHEMA.DUCKDB_TABLES`, one row per copy in the lake (state, including `REFRESHING` with its progress, history flag, primary key, weight columns, load position, and since DWL#11 11f `APPLY_LAG_SECONDS` and `APPLIED_ROWS`).
- `DUCKDB_HISTORY_REQUESTS`: an INFORMATION_SCHEMA plugin, `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`, the history maintenance requests applied on this server (DWL#8).

The library also registers loadable functions when it is loaded: `duckdb_history_delete`, `duckdb_history_update`, `duckdb_history_count`, `duckdb_history_undo`, `duckdb_history_undo_purge` (DWL#8), `duckdb_history_redact` (DWL#17 17c), `duckdb_check_copy` (DWL#10), `duckdb_backup_begin` and `duckdb_backup_end` (DWL#14 14a, 14b), `duckdb_history_restore` (14f), `duckdb_export`, `duckdb_history_import` and `duckdb_import` (14g), `duckdb_rewrite_copy` and `duckdb_compact_lake` (DWL#13 step 4).

## Paths through the code

Two diagrams, with the functions involved (reviewed 2026-12-17 against the code): how a change
written to InnoDB reaches the DuckDB copy, and how a query reaches DuckDB
and comes back. File names are under `storage/duckdb/`.

### A write: from the binary log to the DuckDB copy

```mermaid
sequenceDiagram
    autonumber
    participant S as Client session
    participant G as duckdb_guard (audit)<br/>duckdb_guard.cc
    participant M as MySQL (InnoDB + binary log)
    participant O as after_commit()<br/>duckdb_offload.cc
    participant R as Reader thread<br/>BinlogReader::loop()<br/>duckdb_binlog_reader.cc
    participant D as Row decoder<br/>duckdb_row_decoder.cc
    participant B as Batch / TableChanges<br/>duckdb_applier.cc, duckdb_changes.cc
    participant C as Committer thread<br/>committer_loop()
    participant W as Refresh worker<br/>refresh_worker_main()
    participant X as Executor thread<br/>Lake::Connection::execute
    participant L as DuckDB lake<br/>repository.duckdb

    S->>G: INSERT / UPDATE / DELETE / TRUNCATE on a table with a copy:<br/>TABLE_ACCESS event, check_logged_write()
    G-->>S: error if the binary log would not carry it in full<br/>(sql_log_bin = 0, binlog_format not ROW, binlog_row_image not FULL)
    S->>M: COMMIT
    M->>M: ordered_commit: binary log write, InnoDB commit
    M->>O: Trans_observer after_commit(log file, position)
    O->>R: notify_committed(file, pos): m_committed, wake up
    Note over R: loop(): m_position behind m_committed
    R->>R: read_file(from, end): Binlog_file_reader (the server's)
    loop every event: handle_event()
        alt GTID event
            R->>R: new Trx: GTID, duckdb_avoid_purge tag,<br/>commit timestamps
        else TABLE_MAP event
            R->>R: table_info(): loaded tables only, names, charsets,<br/>ENUM / SET elements, primary key (full metadata)
        else WRITE / UPDATE / DELETE rows
            R->>R: handle_rows(): skip tables not loaded, stale or refreshing,<br/>and changes up to their load position
            opt partial row image or partial JSON update
                R->>R: ddl_failed(): the copy becomes STALE,<br/>the applier goes on with the other tables
            end
            R->>D: decode_row() / decode_value(), straight from the event buffer
            D-->>R: Values (text in UTF-8 + collation weight,<br/>ENUM index, JSON text via set_json_to_text)
            R->>B: TableChanges insert / update / remove<br/>(collapsed per exact primary key, a tagged purge<br/>becomes an archive mark)
        else transaction larger than duckdb_apply_batch_max_rows
            R->>R: drain(): the batch in flight is committed first
            R->>X: write_piece(): applied in pieces inside one<br/>DuckDB transaction (the reader's own connection)
        else QUERY event with DDL on a loaded table
            R->>R: parse_ddl(), handle_ddl(): wait_refreshes() of its tables,<br/>commit_pending() (hand over and drain)
            alt RENAME TABLE
                R->>X: rename_in_lake()
            else ADD / DROP / RENAME COLUMN, type kept (11d)
                R->>X: run_refresh() in place: ALTER of the lake table, registry
            else any other DDL: a rebuild
                R->>X: mark_refresh_pending_in_lake(): state REFRESHING (durable)
                R->>W: RefreshJob queued, the reader goes on with the other tables
            end
        else QUERY event with DML (statement format, from a source)
            R->>R: parse_dml_targets(): each loaded table it writes<br/>becomes STALE (ddl_failed()), the transaction goes on
        else TRANSACTION_PAYLOAD (compressed)
            R->>R: handle_payload(): decompress, handle_event() per event
        else XID / COMMIT
            R->>B: end_transaction(): Batch::add(), maybe_commit()
        end
    end
    Note over R,B: hand over when duckdb_apply_batch_max_trx / _max_rows / _max_delay_ms<br/>is reached, while behind, on size only, the limits doubling up to 16x (11b),<br/>at once when a session waits (wait_applied), a batch with only<br/>a new position within 60 s (kPositionCommitInterval)
    R->>C: hand_over(): drain() the previous batch, then this one is in flight<br/>(at most one), the reader reads the next batch meanwhile
    C->>X: commit_batch(con, batch) on the committer's own connection
    X->>L: apply_mutex, BEGIN TRANSACTION
    loop every table of the batch: apply_table()
        X->>L: keys appended to a temp table, then DELETE of the old rows<br/>(live rows only on history tables)
        X->>L: UPDATE __archived_at = commit time (history: purged rows)
        X->>L: Appender: new rows, with __w_ weights and __n_ indexes
    end
    X->>L: write_position(): lake.__mysql.applied_position (position, GTID)
    X->>L: COMMIT (one DuckDB transaction per batch)
    X-->>C: done
    C->>C: protect_binlog(): PURGE and expiry stop at the batch's binary log
    C->>R: m_applied = batch end, rows per table, wake the reader<br/>and the wait_applied() waiters
    W->>X: run_refresh(): internal SECONDARY_LOAD of the queued table<br/>(build table, swap under apply_mutex, history: archived rows kept,<br/>rows purged since the DDL archived again)
    X->>L: copy rebuilt, registry LOADED at its new load position
```

0. **Before the write.** The `duckdb_guard` audit plugin refuses a write
   to a table with a copy that the binary log would not carry in full
   (`sql_log_bin = 0`, `binlog_format` STATEMENT or MIXED,
   `binlog_row_image` MINIMAL or NOBLOB): the copy follows only the binary
   log and would silently differ from InnoDB. The replication applier and
   the plugin's own sessions are not checked.
1. **Wake-up.** The plugin registers a transaction observer. Its
   `after_commit` hook runs after the InnoDB commit of each transaction,
   in binary log order (`binlog_order_commits = ON`), and hands the
   position to the reader with `notify_committed()`. The reader never
   reads a transaction InnoDB has not committed.
2. **Reading.** One plugin thread, `BinlogReader::loop()`, reads the
   binary log files with the server's own `Binlog_file_reader`, from the
   applied position up to the last committed one. It needs no replication
   channel and no replica. It starts once the server is operating (since
   2026-12-26): after a crash `gtid_executed` is completed from the binary
   logs only late in the start, and the check that the copies follow this
   binary log reads it.
3. **Decoding.** `handle_event()` dispatches each event. `table_info()`
   keeps the Table_map of loaded tables only: column names, character
   sets, ENUM / SET elements and the primary key come from
   `binlog_row_metadata = FULL`. `handle_rows()` decodes each row
   (`decode_row()`) straight from the event buffer, without copying it
   (DWL#11 11g): text becomes UTF-8 and gets MySQL's collation weight
   when the collation needs one, ENUM / SET get their index, JSON its
   printed text, TIME microseconds, and so on. Rows of a table that is
   stale or being refreshed are skipped: the refresh reloads it. What
   cannot be applied exactly makes that copy stale (`ddl_failed()`) while
   the applier goes on: a partial row image or partial JSON update, and
   DML logged as a statement (from a source with another
   `binlog_format`, found by `parse_dml_targets()`).
4. **Collapsing.** `TableChanges` keeps one final state per primary key
   for the whole batch (insert then update = one insert; insert then
   delete = nothing). The key is the exact bytes of the primary key
   columns (fixed 2026-12-15: VARBINARY, DOUBLE and composite keys). In a
   transaction tagged `duckdb_avoid_purge`, a delete on a history table
   becomes an archive mark instead.
5. **DDL.** A DDL on a loaded table first waits for a refresh of the same
   table still queued, then commits the pending batch. RENAME TABLE
   renames the copy. A column change that keeps the stored rows valid
   (`ADD COLUMN` with a constant default, `DROP COLUMN`, `RENAME COLUMN`,
   `CHANGE` / `MODIFY` that keep the type) is applied in place on the
   reader, an ALTER of the lake table without reload (DWL#11 11d). Any other DDL is a rebuild: the
   table is marked `REFRESHING` in the registry (durable: a restart queues
   it again) and queued to the refresh worker, and the reader goes on with
   the other tables (11c-2). The worker reloads the copy from InnoDB with
   an internal `SECONDARY_LOAD`; history copies keep their archived rows,
   including those purged between the DDL and the reload (11c-1). Queries
   on a refreshing table run on InnoDB (refusal `table_refreshing`); under
   FULL scope they wait up to `duckdb_offload_wait_timeout_ms`. A copy that cannot follow is marked stale; the applier goes on.
6. **Hand-over and commit.** A batch closes at the configured limits; while
   the reader is behind, it closes on size only and the size limits double
   after each full batch, up to 16 times (11b). The reader hands the batch
   to the committer thread and reads the next one meanwhile (11h); at most
   one batch is in flight, so the next hand-over waits for it. The
   committer runs `commit_batch()` through the executor (DuckDB never runs
   on a MySQL session thread): in one DuckDB transaction it applies each
   table's deletes, archive marks and inserts (Appender), and writes the
   applied position and GTID in the same commit. After a crash the
   applier resumes from that position: nothing is applied twice or lost
   (DWL#10 crash points). When only the position moved (no change to a
   loaded table), it is committed within 60 s, or at once when a session
   waits for it.
7. **Binary log retention.** After each commit the applier registers the
   binary log file it still needs with the server, as a reader of that
   file: `PURGE BINARY LOGS` and expiry stop there (since 2026-12-15).
   While the applier is stopped (`duckdb_enable = OFF`), nothing is
   protected, and a purge can still leave a gap (`duckdb_apply_gap_action`).
8. **Freshness.** `wait_applied()` lets a session wait for its own last
   commit (read your own writes) and asks the reader to hand over at once;
   the wait ends when the committer has committed it.

### A query: from the client to DuckDB and back

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant P as MySQL parser / dispatch<br/>sql_parse.cc
    participant G as duckdb_guard (audit)<br/>duckdb_guard.cc
    participant Q as MySQL optimizer<br/>Sql_cmd_dml
    participant H as Offload hooks<br/>duckdb_offload.cc
    participant T as Generator (SQL translation)<br/>duckdb_offload_*.cc
    participant R as BinlogReader
    participant X as Executor thread
    participant F as MySQL functions in DuckDB<br/>duckdb_mysql_functions.cc
    participant L as DuckDB lake<br/>repository.duckdb

    C->>P: COM_QUERY / COM_STMT_EXECUTE
    P->>G: PARSE PREPARSE event
    G->>R: wait_for_ddl_refresh(): after a DDL on a copy,<br/>wait for its refresh (progress in PROCESSLIST)
    P->>Q: parse, mysql_execute_command, Sql_cmd_dml::execute
    Q->>G: TABLE_ACCESS READ event (open tables)
    G->>Q: history table under FULL scope:<br/>set_execute_only_in_secondary_engine,<br/>its copy REFRESHING: wait_for_refresh(), up to duckdb_offload_wait_timeout_ms
    Q->>Q: prepare and optimize for InnoDB (cost estimate)
    Q->>H: pre_prepare(): cost above secondary_engine_cost_threshold,<br/>or big_table_scan() (duckdb_offload_min_rows)
    alt not expensive enough
        H-->>Q: false: InnoDB runs it (not counted)
    else candidate
        Q->>H: prepare(): OffloadContext, no semi-join<br/>materialization, no constant tables
        Q->>Q: prepare and optimize again for the secondary engine
        Q->>H: optimize()
        H->>H: wrote_in_transaction()? (own uncommitted rows)
        H->>T: Generator::generate(): block_sql(), from_list(),<br/>conjuncts() / multi_eq(), expr(), function(),<br/>aggregate(), string_key() (collations), value_literal(),<br/>lateral_keys() (correlated subqueries as LATERAL),<br/>derived_marker() ([NOT] EXISTS for MySQL's derived tables)
        T-->>H: DuckDB SQL, or refuse("reason")<br/>(e.g. table_refreshing, not_loaded, unsupported_function)
        H->>R: wait_for_applier(): the session's last commit<br/>(duckdb_offload_wait_applied)
        H->>X: Lake::connect(), duckdb_prepare(): a bind error is a refusal
        H->>H: choose_lane(): duckdb_query_lane, else average time of the shape,<br/>else InnoDB cost (ON), else heavy (DWL#12)
        H->>H: QuerySlot::acquire(): at most duckdb_max_concurrent_queries at once,<br/>heavy ones outside duckdb_short_queries_reserved,<br/>else wait (stage "waiting to run in DuckDB (short lane / heavy lane)")
        opt KILL QUERY / max_execution_time while waiting
            H-->>Q: interrupted, stop_killed(): fatal error,<br/>never retried on InnoDB
        end
        H->>H: RunningStage (stage "running query in DuckDB")
        alt DECIMAL above 38 digits or grouped-string check
            H->>X: run_first(): duckdb_execute_prepared (materialized)
        else every other statement
            H->>X: duckdb_execute_prepared_streaming + first chunk
            X->>L: execute: joins, aggregates, sorts
            opt LIKE / LOCATE / weights on non-binary collations, STR_TO_DATE,<br/>named time zones, GROUP_CONCAT length, MySQL warnings
                X->>F: mysql_like(), mysql_locate(), mysql_weight(), mysql_str_to_date(),<br/>mysql_local_time(), mysql_group_concat_cut(), mysql_warning():<br/>MySQL's own code, one chunk at a time
            end
        end
        alt refused or error before the first chunk
            H-->>Q: note_refusal(), error 3877
            Q->>Q: check_secondary_engine_statement():<br/>ON: retry as PRIMARY_ONLY (InnoDB), FORCED: error with the reason
        else ready
            H->>Q: override_executor_func = execute_offloaded
            Q->>Q: set_exec_completed (no retry from here)
            Q->>H: execute_offloaded()
            H->>H: make_holder() per column, typed like the result metadata
            loop every chunk (first one already fetched)
                H->>X: duckdb_fetch_chunk()
                X->>L: next 2048 rows
                H->>H: store_cell() per value
                H->>C: Query_result::send_data() row by row
            end
            H->>H: duckdb_offload_queries, duckdb_offload_time_us
        end
        Note over H: end of statement: ~OffloadContext() records the time<br/>of the shape and frees the place
    end
```

1. **Before parsing.** The `duckdb_guard` audit plugin sees every
   statement. If the session's previous statement was a DDL on a table with
   a copy, it waits here for the copy's refresh (`duckdb_ddl_wait_refresh`).
2. **Opening tables.** A history table read under
   `duckdb_history_scope = FULL` is marked "secondary engine only": InnoDB
   has no archived rows, so that query must run in DuckDB or fail.
3. **Choosing.** MySQL first plans the query for InnoDB. Our
   `pre_prepare()` hook says whether DuckDB should be tried: the InnoDB cost
   is above `secondary_engine_cost_threshold`, or the plan scans a large
   loaded table (`duckdb_offload_min_rows`). Otherwise InnoDB runs it.
4. **Translating.** MySQL prepares and optimizes the query again for the
   secondary engine; our `optimize()` hook translates the resolved query
   (not its text) into DuckDB SQL. Every construct is translated exactly
   (collation weights, MySQL's NULL ordering, exact DECIMAL division,
   parameters and variables as their values ...) or refused with a reason.
   Where DuckDB has no exact equivalent, the SQL calls MySQL's own code,
   registered in DuckDB as scalar functions (`duckdb_mysql_functions.cc`,
   DWL#9): LIKE, LOCATE and weights of non-binary collations,
   STR_TO_DATE, local time in named time zones, the GROUP_CONCAT length
   limit, and MySQL's warnings. A table whose copy is being refreshed
   after a DDL is a refusal (`table_refreshing`).
5. **Freshness.** The query waits until the applier has committed the
   session's last commit in DuckDB, so it reads its own writes
   (`duckdb_offload_wait_applied`, at most `duckdb_offload_wait_timeout_ms`,
   then InnoDB answers; FULL scope waits without that limit).
6. **Starting in DuckDB.** DuckDB prepares the SQL (a bind error is a
   refusal). The query then waits for its turn in its lane (DWL#12): at
   most `duckdb_max_concurrent_queries` compute at once, of which
   `duckdb_short_queries_reserved` (default 1) are kept for short
   queries; the others wait (stage `waiting to run in DuckDB (short lane)`
   or `(heavy lane)`). The lane comes from `duckdb_query_lane`, else from
   the average time of earlier runs of the same statement shape (digest
   and database, `duckdb_short_query_time`), else from the cost of the
   InnoDB plan with `use_secondary_engine = ON`
   (`duckdb_short_query_cost`), else heavy. It starts in DuckDB and the first
   chunk is fetched here (stage `running query in DuckDB`), where DuckDB
   runs joins, aggregates and sorts. Any refusal or error up to this point
   lets MySQL run the query on InnoDB (`use_secondary_engine = ON`) or
   report the reason (`FORCED`). A query killed here (KILL QUERY,
   `max_execution_time`, while waiting or computing) ends with the
   interrupted error and is never retried on InnoDB. The slot is freed at
   the end of the statement.
7. **Execution.** Once MySQL marks the statement executed, our
   `execute_offloaded()` replaces MySQL's executor: it fetches the chunks
   on an executor thread and sends each row through MySQL's own result
   path, typed exactly like the result metadata the client already
   received. The client cannot tell which engine answered, except by the
   time it took.

## User interface

```
-- We declare DuckDB as the secondary engine and enable history retention
ALTER TABLE orders
  SECONDARY_ENGINE = duckdb,
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';

-- We load the current data into the secondary copy
ALTER TABLE orders SECONDARY_LOAD;

-- We let the optimizer offload eligible queries
-- (FORCED makes offload mandatory, useful in tests)
SET use_secondary_engine = ON;

-- We set the server default: base table names mean live data only
SET PERSIST duckdb_history_scope = 'LIVE';

-- We switch one session to the full history under the same table name
SET SESSION duckdb_history_scope = 'FULL';

-- We ask for the full history in a single statement only
SELECT /*+ SET_VAR(duckdb_history_scope = 'FULL') */
       YEAR(created_at), SUM(amount)
FROM orders GROUP BY 1;

-- We tag the purge job so its deletes become archive marks in DuckDB
-- (requires the TRANSACTION_GTID_TAG privilege)
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM orders WHERE created_at < NOW() - INTERVAL 90 DAY;
SET gtid_next = 'AUTOMATIC';

-- We remove obsolete history (archived rows only) from this server's copy
-- (requires DUCKDB_HISTORY_ADMIN; DWL#8)
SELECT duckdb_history_delete('DELETE FROM orders WHERE created_at < ''2020-01-01''', FALSE);
SELECT duckdb_history_update('UPDATE orders SET obsolete = 1 WHERE created_at < ''2021-01-01''', FALSE);
```

Configuration file:

```ini
[mysqld]
plugin-load-add            = ha_duckdb.so
loose-duckdb_memory_limit  = 8G
loose-duckdb_threads       = 8
# optional
# loose-duckdb_data_path   = /data/duckdb_data
```

The `loose-` prefix lets the server start when the plugin is not loaded; without it, mysqld refuses to start with "unknown variable".

## Configuration

All variables are plugin variables of the `duckdb` plugin, so the server adds the `duckdb_` prefix. If a variable ever has to live in the server, it is named with the same prefix.

| Variable | Type | Default | Scope | Dynamic | Notes |
|---|---|---|---|---|---|
| `duckdb_enable` | BOOL | TRUE | global | yes | FALSE: the server behaves as if the plugin were not loaded |
| `duckdb_data_path` | string | empty = `<datadir>/duckdb_data` | global | no | Relative values are resolved against the datadir |
| `duckdb_memory_limit` | size | none, mandatory | global | yes | Plugin init fails if not set; minimum 256 MiB |
| `duckdb_threads` | int | none, mandatory | global | yes | Plugin init fails if not set; range 1 to the CPUs available (the smaller of the CPU affinity and the cgroup CPU quota, counted at startup; DWL#12 step 7); a configured value above them is lowered at startup with five `LOWERED` warnings (what, why, why not an error, how to fix), refused by SET |
| `duckdb_encryption` | BOOL | OFF | global | no | Not implemented: ON makes the plugin init fail ("not supported in this version"); designed in Encryption, DWL#19 |
| `duckdb_executor_threads` | int | 0 = one per CPU available (since 2026-11-26; was 4) | global | yes | Threads that run DuckDB calls; 0, or 1 to the CPUs available; above them at startup it is lowered with five `LOWERED` warnings. An offloaded query holds one while DuckDB computes its first rows |
| `duckdb_max_concurrent_queries` | int | 0 = max(2, CPUs available / 4) | global | yes | Offloaded queries computing in DuckDB at once; the others wait (stages `waiting to run in DuckDB (short lane)` / `(heavy lane)`), KILL ends the wait (since 2026-11-27) |
| `duckdb_short_queries_reserved` | int | 1 | global | yes | Of `duckdb_max_concurrent_queries`, kept for short queries; heavy queries run in the others; at least 1, at most the limit - 1 (DWL#12, 2026-12-18) |
| `duckdb_short_query_time` | int (ms) | 500 | global | yes | A shape whose earlier runs averaged less is short; 0: earlier runs not used |
| `duckdb_short_query_cost` | int | 0 = not used | global | yes | First run with `use_secondary_engine = ON`: short when the InnoDB plan cost is below |
| `duckdb_lane_history_size` | bytes | 1M | global | yes | Memory for the statement shapes whose average time is kept (about 121 bytes each, least recently used dropped; status `duckdb_lane_history_bytes`); 0: none |
| `duckdb_query_lane` | enum | AUTO | global + session, SET_VAR hint | yes | AUTO, SHORT or HEAVY; no privilege needed |
| `duckdb_checkpoint_threshold` | size | 256 MiB (DuckDB's: 16 MiB) | global | yes | DuckDB `checkpoint_threshold`, applied at open and at once; 1 MiB to 64 GiB; why 256 MiB: DWL#12 step 5 (since 2026-12-19) |
| `duckdb_tmp_path` | string | empty = `<duckdb_data_path>/tmp` | global | no | DuckDB `temp_directory` (spills); same checks as `duckdb_data_path`; leftover spill files removed at startup (since 2026-11-27) |
| `duckdb_files_path` | string | empty = no imports or exports | global | no | Directory where `duckdb_export`, `duckdb_history_import` and `duckdb_import` write and read their files; relative values against the datadir; outside the repository directory; the functions also need `FILE` (DWL#14 14g, 2026-12-24) |
| `duckdb_restore_path` | string | empty = no restores | global | no | Directory `duckdb_history_restore` reads backup copies of the repository from, usually a backup volume mounted read-only; relative values against the datadir (DWL#14 14f, 2026-12-23) |
| `duckdb_executor_stack_size` | size | 8 MiB | global | no | Stack of the executor threads; 2 to 64 MiB |
| `duckdb_history_scope` | enum LIVE, FULL | LIVE | global, session, SET_VAR hint | yes | Affects only tables with retain_history |
| `duckdb_apply_batch_max_trx` | int | 1000 | global | yes | Batch closes at this many source transactions; while the applier is behind, up to 16 times this (DWL#11 11b) |
| `duckdb_apply_batch_max_rows` | int | 100000 | global | yes | Batch closes at this many row changes (behind: up to 16 times, 11b); larger transactions are applied in pieces inside one DuckDB transaction |
| `duckdb_apply_batch_max_bytes` | size | 1 GiB | global | yes | Estimated memory of a batch: it closes before a transaction would pass it, larger transactions are applied in pieces of about this size; does not scale while behind; 0 = no cap (DWL#12 step 6) |
| `duckdb_apply_batch_max_delay_ms` | int | 1000 | global | yes | Maximum wait before a batch closes; bounds lag under light load. While behind, batches close on size only, at most 16 times this delay (11b) |
| `duckdb_apply_gap_action` | enum STOP, FIRST_AVAILABLE | STOP | global | yes | Binary logs purged before the applier read them |
| `duckdb_apply_start_position` | string (command) | empty | global | yes | Restart the applier at a binary log (repair after a gap) |
| `duckdb_apply_debug_log` | BOOL | OFF | global | yes | One error log line per applied change (testing) |
| `duckdb_offload_min_rows` | int | 1000000 | global, session, SET_VAR hint | yes | Also offload when the plan scans a loaded table of at least this many rows |
| `duckdb_offload_wait_applied` | BOOL | ON | global, session, SET_VAR hint | yes | Read your own writes: wait until the session's last commit is applied |
| `duckdb_offload_wait_timeout_ms` | int | 5000 | global, session, SET_VAR hint | yes | Longest read-your-own-writes wait; then the query runs on InnoDB (FULL scope queries wait without this limit) |
| `duckdb_grouped_spelling` | enum STRICT, ANY | ANY | global, session, SET_VAR hint | yes | A grouped `_ci` / PAD SPACE string whose group holds equal values spelled differently: any spelling (ANY), or InnoDB's spelling or InnoDB (STRICT) (DWL#9, 2026-12-02) |
| `duckdb_offload_float_aggregates` | enum REFUSE, APPROXIMATE | APPROXIMATE | global, session, SET_VAR hint | yes | SUM / AVG of FLOAT and DOUBLE: allowed (the last digits can differ from InnoDB) or sent to InnoDB |
| `duckdb_offload_ungrouped_columns` | enum REFUSE, ANY_VALUE | REFUSE | global, session, SET_VAR hint | yes | A column neither grouped nor aggregated when `sql_mode` lacks `ONLY_FULL_GROUP_BY`: the query runs on InnoDB (REFUSE; FULL scope: error), or in DuckDB with the value of the group's row with the smallest primary key of the column's table (ANY_VALUE, maybe not InnoDB's row) (2026-12-26) |
| `duckdb_decimal_overflow` | enum FALLBACK, ROUND, ERROR | FALLBACK | global, session, SET_VAR hint | yes | DECIMAL results MySQL declares above 38 digits, when a value does not fit DuckDB's DECIMAL(38, s) |
| `duckdb_ddl_wait_refresh` | BOOL | ON | global, session, SET_VAR hint | yes | After a DDL on a table with a copy, the session's next statement waits for the copy refresh (T0) |
| `duckdb_ddl_wait_refresh_timeout` | int (seconds) | 0 = until done | global, session, SET_VAR hint | yes | Longest wait of `duckdb_ddl_wait_refresh` |
| `duckdb_history_check_only` | BOOL | OFF | session | yes | SECONDARY_LOAD of a history table only checks the structure |
| `duckdb_unload_history_confirm` | BOOL | OFF | session | yes | Required to unload or discard a history copy |
| `duckdb_discard_stale_copy` | string (command) | empty | global | yes | Drop a stale copy (table dropped, detached with SECONDARY_ENGINE = NULL, or a failed refresh; since 2026-11-19 also when the table still exists); history copies need `duckdb_unload_history_confirm` |
| `duckdb_history_undo` | BOOL | ON | global, session | yes | OFF: this session's history requests keep no undo (legal erasure; DWL#8), recorded in `DUCKDB_HISTORY_REQUESTS` |
| `duckdb_history_undo_max_retention_days` | int | 1 | global | yes | Upper limit (1 to 3650) of the `history_undo_days` table attribute (DWL#8) |
| `duckdb_history_request_wait_timeout` | int (seconds) | 300 | global, session | yes | How long `duckdb_history_delete` / `_update` wait for the applier; 0 = no limit (DWL#8) |

`duckdb_apply_workers` (parallel prepare workers) was not implemented and is closed (DWL#11 11e, 2026-12-16): since the committer thread (11h) and the copy-free read path (11g), reading is no longer the limit; the DuckDB commit (checkpoints) is.

### Mandatory variables

`duckdb_memory_limit` and `duckdb_threads` have no usable default: the internal default 0 means "not set". If either is missing (from my.cnf, the command line or mysqld-auto.cnf), plugin init fails with an error such as `DuckDB: duckdb_memory_limit is not set; add it to the configuration file. Plugin not loaded.` They are mandatory also when `duckdb_enable=FALSE`. With the default plugin load option the server still starts and only the plugin is not loaded; with `--duckdb=FORCE` or `FORCE_PLUS_PERMANENT` the server refuses to start, which is standard MySQL behavior. At runtime, setting either to 0 is rejected.

### Dynamic variables: where the work happens

The update callback of a plugin variable runs under `LOCK_global_system_variables` and cannot fail (sql/sql_plugin_var.cc); the check callback runs before, without the lock, and can return an error. We therefore do the real work in the check callback (open or close DuckDB, `SET memory_limit`, `SET threads`) and only store the value in the update callback. An internal plugin mutex serializes concurrent changes. Known edge case: in a multi-variable `SET` where a later variable fails its check, our change is already applied; our checks are idempotent and we document it.

- `duckdb_memory_limit`: lowering it below current usage makes DuckDB evict buffers; if that is not possible the SET fails with the DuckDB message and the old value stays.
- `duckdb_threads`: applies to the shared DuckDB instance; running queries pick it up at their next task scheduling.
- The purge tag is fixed, `duckdb_avoid_purge` (decided 2026-11-12, DWL#5): a configurable tag lived in two places, the server variable and the purge job's SQL, and any mismatch silently turned purges into deletes.

### duckdb_enable

- FALSE at startup: `Init()` still checks the mandatory variables, counts the CPUs, registers the handlertons, the offload hooks and the transaction observer; it opens no directory and no DuckDB and validates no path. Files on disk are untouched.
- Set to FALSE at runtime: new statements are not offloaded (they run on InnoDB); offloaded queries already running finish; `use_secondary_engine=FORCED` gives the same error as when no secondary engine is available; `ALTER TABLE ... SECONDARY_ENGINE=duckdb` is accepted as metadata only; `SECONDARY_LOAD` gives the "engine not available" warning; `SECONDARY_UNLOAD` clears the data dictionary flag but lake data is never deleted while disabled. The DuckDB instance is closed to release memory.
- Set to TRUE at runtime: the full startup sequence runs; if any step fails, the SET fails and the value stays FALSE.
- Every hook checks `duckdb_enable` itself and returns the same result as "engine absent", because the secondary engine paths check whether the plugin is loaded, not the handlerton state. An MTR test compares a script run without the plugin and with the plugin loaded and disabled.
- Requires `SYSTEM_VARIABLES_ADMIN`.
- Changes on InnoDB while disabled are caught up from the stored applied position when it is enabled again (the applier resumes there).

## Storage: native DuckDB file

```
DuckDB instance (in memory, one per mysqld)
  └─ ATTACH '<path>/repository.duckdb' AS lake     native DuckDB file, WAL in repository.duckdb.wal
       ├─ lake.<mysql_schema>.<table>       one per loaded table
       ├─ lake.__mysql.tables               registry: state, history flag, load position,
       │                                    primary key, weight columns
       └─ lake.__mysql.applied_position     applied GTID, same transaction as data
  temp_directory = <path>/tmp/              spills from large queries (duckdb_tmp_path;
                                            leftover duckdb_temp_* removed at startup)
```

Decided 2026-11-25 (Marco; replaces the DuckLake decision of 2026-11-04): the lake is one native DuckDB database file. Measured on 30M LINEITEM-like rows, DuckLake (Parquet) scans were 2-3x slower than native storage (TPC-H Q6 shape: 61 ms native, 157-174 ms DuckLake; Q1 shape: 214 ms against 408 ms); Parquet codecs and DuckDB's file caches made no difference. DuckLake's own features (snapshots and time travel, open Parquet files for other tools) were not used. AliSQL's and MariaDB's DuckDB engines also use native storage. The SQL inside the plugin still names the attached database `lake` (`lake.<schema>.<table>`), so load, applier and offload are unchanged.

- One file: mysqld is the only writer, so DuckDB's single-writer limit does not matter, and it adds no external dependency.
- Each MySQL database maps to a DuckDB schema with the same name, each table to a table with the same name, plus hidden columns: `__archived_at TIMESTAMP` on retain_history tables, `__w_<col>` (BLOB, MySQL's sort weight) for string columns of collations DuckDB cannot compare, `__n_<col>` (ENUM index / SET bitmask).
- The lake can be read by DuckDB itself while mysqld is stopped (`duckq`, manual, [Reading the lake while MySQL is down](https://tusamarco.github.io/percona-server-duckdb-se/operations/troubleshooting/#reading-the-lake)). A native file stores no path: a moved or restored lake directory opens as it is.
- Parquet as **storage** was dropped; Parquet (and CSV, JSON) as **import and export formats** came back as DWL#14 requirements 6 and 7 (2026-12-12, after reviewers' comments on adoption and migration from other systems) and are implemented (14g, 2026-12-24/25): `duckdb_export` writes a batch of copies with `COPY ... TO` at one applied position, `duckdb_history_import` puts archived rows straight into history copies (InnoDB never holds those rows), `duckdb_import` writes live rows through InnoDB (the copy must equal InnoDB), files under `duckdb_files_path`.
- Default location `<datadir>/duckdb_data`. The name `duckdb_data` is reserved in the datadir when the default is used; a MySQL database with that name would fail with "database directory exists".
- Hardening after attach: `autoload_known_extensions=false`, `autoinstall_known_extensions=false` (runtime settings in DuckDB 2.0), `enable_external_access=false` so DuckDB SQL cannot read arbitrary files or reach the network (implemented: set at open, before the attach the extension settings, after it `allowed_directories` = the lake directory and `enable_external_access`). `lock_configuration` is not used, because we change `memory_limit` and `threads` at runtime; users never send SQL to DuckDB directly and our translator never emits SET.
- Unload: `DROP TABLE` in the lake.
- Native storage updates and deletes rows in place, so DuckLake's delete file plus new data file per change, its small files and their compaction no longer apply. DuckDB reuses the space of deleted rows at checkpoints; the file does not shrink by itself. The applier still collapses changes per key before writing. History never depended on time travel.

### Migration from DuckLake (2026-11-25 to 2026-12-17)

From 2026-11-25 the plugin migrated a DuckLake lake of an earlier version once at its first start: a read-only ATTACH, `COPY FROM DATABASE` into `repository.duckdb.migrating`, every table's row count compared, then the rename to `repository.duckdb` and of `catalog.ducklake` to `catalog.ducklake.migrated`. Tested on a TPC-H lake (11 tables, 30M rows in about 3 s). For it the DuckLake extension stayed in the build at commit 55cc50cf, since DuckLake's release branch for DuckDB 2.0 cannot read our old catalogs (format 2.0-dev1).

Removed on 2026-12-17 (Marco): DuckLake was built only for this migration, at a pin no longer maintained. The versions up to the tag `duckdb-ducklake-migration` still migrate; this version refuses to start on a `catalog.ducklake` without `repository.duckdb` and names the tag (an empty repository would hide the old lake), leaving the files untouched. `duckdb_lake_relocate`, which served only the migration, was removed with it. Parquet files remain readable and writable through DuckDB's own `parquet` extension (import and export are DWL#14); DuckLake catalogs, if ever wanted, come back at the head of the DuckLake branch for our DuckDB version, never at an old pin.

### Startup sequence

1. Resolve the path: `duckdb_data_path` or `<datadir>/duckdb_data`; relative values against the datadir; then `realpath`, so checks apply to the real location.
2. Run the location checks (below).
3. Create what is missing: `duckdb_data/` and `tmp/` with mode 0750, and `repository.duckdb`, which the ATTACH creates when the file does not exist.
4. Refuse to start if `repository.duckdb` is missing and `catalog.ducklake` exists (a DuckLake lake never migrated: the versions up to the tag `duckdb-ducklake-migration` migrate it), or if both are missing but `data/` contains files (a DuckLake catalog was lost): creating an empty lake would hide the only copy of archived rows.
5. Register the static extensions, open DuckDB, attach the lake, set `temp_directory`, `memory_limit`, `threads` and the hardening settings. A lake file locked by another process gives a readable error.
6. No separate reconciliation with the data dictionary: a table the DD marks as loaded but that is missing from the repository (or stale) is treated as not loaded when it is opened (`ha_duckdb::open()`), so its queries run on InnoDB and `FORCED` gets "Table has not been loaded". No warning is written at startup.
7. Start the applier (Change propagation); its reader starts reading once the server is operating, since after a crash `gtid_executed` is complete only then (2026-12-26). Log `DuckDB repository: file=..., created=yes|no, executor threads=N`.

### Location and permission checks

Not too rigid: we refuse only clear mistakes and warn otherwise.

| Condition | Action |
|---|---|
| Path is the datadir itself, or inside a schema directory | Refuse to start |
| Directory is world-writable | Refuse to start |
| Path inside the `secure_file_priv` directory | Warning (users with FILE could read or overwrite lake files) |
| `secure_file_priv` is empty | Warning (FILE reaches every path, including the lake) |
| World-readable, group-writable, or owner is not the mysqld user | Warning |

### Encryption (designed, not implemented: DWL#19)

- DuckDB database encryption (`ENCRYPTION_KEY` on ATTACH) encrypts the lake file. Since 2026-11-25 (native storage) it replaces the earlier design, DuckLake encryption of the Parquet files plus an encrypted catalog.
- The master key comes from the server keyring component through the existing services (`include/mysql/components/services/keyring_generator.h`, `keyring_reader_with_status.h`, `keyring_writer.h`), acquired with `mysql_plugin_registry_acquire()`. It is generated when the lake file is created and never appears in a file or a variable.
- `duckdb_encryption` (default OFF) takes effect only when the lake file is created. A mismatch with an existing lake file, or ON without a keyring, makes startup fail; there is no fallback to unencrypted.
- To verify before implementing: encryption of the WAL and of spill files, exact ATTACH option names, key rotation, and the crypto library (mbedtls bundled in DuckDB; we do not patch DuckDB to use OpenSSL).

## Components

### Plugin skeleton

We start from a copy of storage/secondary_engine_mock into `storage/duckdb/`. We keep from the mock: handlerton registration, `FakePartitionHandler`, `info()` and `records_in_range()` from the primary, `index_flags()`, `store_lock()`, `HA_NO_INDEX_ACCESS`, the cost-threshold pre-prepare hook with its optimizer trace, and the `DBUG_EXECUTE_IF` error injection points. We replace the in-memory `LoadedTables` map with the lake's registry (`lake.__mysql.tables`), and set a per-THD marker in the handlerton THD slot so that `close_connection` drops the session's guard state and last commit position (sessions keep no DuckDB connection, see Architecture). Hook names and signatures are those of the 9.7 tree.

### Initial load

`load_table()` scans the InnoDB table through the primary handler and writes it into the lake through the DuckDB Appender (no staging table needed). The server holds `MDL_SHARED_NO_WRITE` during the load (sql/sql_table.cc), so writes on the table are blocked and the scan is consistent.

- Preconditions, checked at load; the load is refused otherwise: a primary key, supported column types, `log_bin=ON`, `binlog_format=ROW`, `binlog_row_image=FULL`, `gtid_mode=ON`, `binlog_row_metadata=FULL`, `binlog_order_commits=ON`, `sync_binlog=1` and `innodb_flush_log_at_trx_commit=1` for history tables (the second since DWL#17 17b, 2026-12-31: while history copies exist `duckdb_guard` refuses `SET GLOBAL` / `PERSIST` of either to anything but the constant 1, and a server started with other values stops writes as `duckdb_binlog_disk_action = STOP` does, whatever that variable says; we never undo the stop). Foreign keys (2026-11-17): allowed, cascading ones too, with `innodb_native_foreign_keys=OFF` (the 9.7 default: MySQL runs cascades in the SQL layer and writes the cascaded rows to the binary log, verified); with ON a child of a cascading key is refused, because InnoDB's own cascades are not logged.
- Types: signed and unsigned integers, DECIMAL up to 38 digits, FLOAT and DOUBLE, CHAR, VARCHAR, TEXT, BINARY, VARBINARY, BLOB in any character set (text stored as UTF-8), DATE, DATETIME, TIMESTAMP (UTC), YEAR, BIT, TIME (signed microseconds), ENUM and SET (value plus `__n_<col>`), JSON (DuckDB JSON type, MySQL's text) and spatial types (BLOB, SRID + WKB) since 2026-11-23 (Data type mapping). VECTOR and DECIMAL above 38 digits fail the load with an error naming the column.
- The load runs in two DuckDB transactions: the data under a build name, then the rename and the registry row under the apply mutex (a long transaction writing the registry would conflict with the applier). DuckDB work runs on the executor pool. The lake schema of the table's database is created in a statement of its own before the load transaction, so loads running at once into a new database do not conflict (fixed 2026-12-14, MTR `parallel_load`). The registry row keeps the copy's column definitions (`column_defs`), which DDL in place compares against (DWL#11 11d).
- `NOT SECONDARY` columns are honored through the table read set.
- The load records the binlog position and GTID set it represents; the applier skips events for that table up to that point.
- For a retain_history table that already has a copy, SECONDARY_LOAD never discards it: it reattaches a stale copy, resyncs a current one (live rows replaced from InnoDB, archived rows kept) or adopts another table's stale copy (`adopt_history_from`), after a strict structure check (DWL#3 step 3b).
- Row order (DWL#24 24b, 2026-12-28): with the attribute `"cluster_by": "<column>"` the load sorts by the column (its weight column for collations compared by weights), then the primary key, NULLs last, in runs of at most a quarter of `duckdb_memory_limit` (whole row groups), so no sort spills and the temporary directory never holds the table (Marco: terabyte tables must not fill the volume). Each live run is appended to a temporary table, written sorted to the build table and committed: DuckDB keeps a temporary table dropped inside a transaction until the commit, so T1 of a clustered load is one transaction per run (the build table is private until T2, and a leftover is dropped when the lake opens). Archived rows copied in T2 follow, sorted in runs over rowid ranges of the old copy. `DUCKDB_TABLES.CLUSTER_RUNS` counts the runs. Every load sorts: SECONDARY_LOAD, reload, resync, the rebuild after DDL. The registry keeps the column (`cluster_by`, shown in `DUCKDB_TABLES.CLUSTER_BY`); a rename in place follows, a drop clears it. An explicit load refuses a missing, JSON, spatial or VECTOR column; a rebuild after DDL loads in key order with a warning instead.

### Change propagation: binlog reader in the plugin

Because core code must not change, the plugin reads the binary log. It uses only public interfaces:

- Notification: a `Trans_observer` registered with `register_trans_observer()` (sql/replication.h), the API semisync uses. `after_commit` gives the binlog file and position of each transaction after its InnoDB commit, in binary log order with `binlog_order_commits=ON`, so we never poll and DuckDB never shows a transaction before InnoDB does (`after_sync`, used before, runs before the InnoDB commit; with semi-sync AFTER_SYNC that gap lasts until the replica acknowledges).
- Parsing: the in-tree event library (`libs/mysql/binlog/event`): `Gtid` events (transaction id and tag), `Table_map`, `Write_rows`, `Update_rows`, `Delete_rows`. Compressed transaction payloads are decoded by the same library. Events for tables that are not loaded are ignored.

```
binlog files ──► [reader thread] ──batch──► [committer thread] ──► repository.duckdb
                 read, decode, filter        apply the batch in one DuckDB
                 loaded tables, purge tag,   transaction with the applied
                 row image checks, collapse  position; protect the binary
                 per primary key             log still needed
                      │
                      └─ DDL: rename or change in place on the reader;
                         rebuild queued ──► [refresh worker] ──► repository.duckdb
                                            internal SECONDARY_LOAD
```

- As implemented (DWL#4, DWL#11): one reader thread reads and decodes the binary log, filters loaded tables, detects the purge tag, converts values and collapses changes per primary key into a batch. A committer thread (11h, 2026-12-16) commits the batch in one DuckDB transaction while the reader reads the next one; at most one batch is in flight, in GTID order. Cross-table source transactions stay atomic in DuckDB, there is a single applied position, and DuckDB parallelizes the commit work with its own `duckdb_threads`. The committer has its own DuckDB connection; the reader keeps one for DDL, large transactions and sampling, and drains the committer before writing anything itself.
- Parallel prepare workers (`duckdb_apply_workers`, designed in v0.3): closed (11e, 2026-12-16). Measured on thebeast with sysbench-tpcc: after 11g (decoding from the event buffer, no row copies) and 11h, reading is no longer the limit; the DuckDB commit is, mostly its checkpoints (DWL-11, "As implemented", 11e and 11h; since DWL#12 step 5 the checkpoint threshold is 256 MiB, which nearly halved the commit time per transaction).
- Collapse rules within a batch: insert then updates becomes one insert of the final row; insert then a real delete becomes nothing; insert then a purge-tagged delete becomes an insert with `__archived_at` set; several updates become one update with the final image. The key is the exact bytes of the primary key columns (fixed 2026-12-15).
- Batch boundaries are always at transaction boundaries; a batch closes at the first of `duckdb_apply_batch_max_trx`, `duckdb_apply_batch_max_rows`, `duckdb_apply_batch_max_delay_ms`. While the reader is behind the committed end of the binary log, a batch closes on size only and the size limits double after each full batch, up to 16 times (`duckdb_apply_batch_scale`); caught up, the configured limits apply again (11b). A batch is held in memory twice at most (one filling, one in flight): `duckdb_apply_batch_memory_max` shows the largest (about 1.0 GB in the 11h runs on thebeast, so about 2 GB with two batches; since DWL#12 step 6 `duckdb_apply_batch_max_bytes`, default 1 GiB, bounds a batch: the reader adds an estimate per decoded change, counts exactly when it reaches the cap and closes the batch before the next transaction would pass it; `duckdb_apply_batches_closed_by_bytes` counts those closes).
- Crash safety: each batch stores its last GTID in `lake.__mysql.applied_position` in the same DuckDB transaction as the data; on restart the reader resumes from there. Tested with crash points at every step of a batch, a large transaction, a load, a refresh and a history request (`crash_*` MTR tests, DWL#10), and with `crash_loop.sh` (kill -9 under load, then `duckdb_check_copy()` on every table).
- DDL on a loaded table never blocks replication (DWL#4 step 4d, `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`): RENAME TABLE renames the copy; a column change that keeps the stored rows valid is applied in place (11d); any other column change, TRUNCATE or partition DDL rebuilds the copy from InnoDB with an internal `SECONDARY_LOAD` on the refresh worker, while the reader goes on with the other tables (11c-2; the table is `REFRESHING` meanwhile, durable across a restart). History copies keep their archived rows, converted, including the rows purged between the DDL and the reload (11c-1). A refresh waiting for a later rename is deferred; a copy that cannot follow is marked stale. The internal session passes `super_read_only` through the guard (replicas).
- Replicas (tested 2026-11-15): the reader reads the replica's own binary log (`log_replica_updates=ON`); the source does not need the plugin. Loads and the history privilege on a replica need `sql_log_bin=0` (manual, [Replicas](https://tusamarco.github.io/percona-server-duckdb-se/config/replicas/)).
- Transactions larger than `duckdb_apply_batch_max_rows` or `duckdb_apply_batch_max_bytes` are applied in pieces inside one DuckDB transaction; if DuckDB runs out of memory before it commits, the transaction is rolled back and read again from its start after a wait (DWL#12 step 6b). Binary log retention: the applier registers the file it still needs with the server, so PURGE and expiry stop there (2026-12-15); binary logs purged while the applier is stopped leave a gap, handled by `duckdb_apply_gap_action` (STOP or FIRST_AVAILABLE, the tables that miss changes are named).

Why not the replica model (`replica_parallel_workers`): its gain comes from many small commits in parallel, which suits InnoDB, where a commit is cheap and row operations dominate. In DuckDB a commit writes the WAL and from time to time a checkpoint, and it is the most expensive step of the applier, so parallel small commits would multiply it. We keep the principle that fits (independent work beside the ordered commit) in the reader / committer overlap. The dependency information (`last_committed`, `sequence_number`) in the Gtid events stays available if a future per-table commit mode is ever needed.

Lag is visible through status variables (in seconds and bytes, the time split read / write / commit / refresh, DWL#11 11a) and per table in `DUCKDB_TABLES` (`APPLY_LAG_SECONDS`, `APPLIED_ROWS`, 11f); queries see data up to the last applied transaction (Freshness and consistency).

### Delete classification

For tables with history retention, the applier distinguishes two kinds of delete:

- Purge delete: a delete in a transaction whose GTID carries the fixed tag `duckdb_avoid_purge`. The tag belongs to that transaction only: `gtid_next` is a session variable. The row is kept in DuckDB and `__archived_at` is set to the commit time. The tag is written in the same transaction, it replicates to replicas, and setting it requires the server's existing `TRANSACTION_GTID_TAG` privilege, because a mistaken purge keeps data that was meant to disappear. `TRUNCATE TABLE` and `ALTER TABLE ... DROP PARTITION` / `TRUNCATE PARTITION` in a tagged transaction keep the rows they remove as archived rows (DWL#17 17a, 2026-12-31): the refresh after the statement replays the binary log between the statement and its load per primary key and compares the old copy with InnoDB for the other keys; tagged and untagged statements before one refresh keep every removed row (`duckdb_history_ddl_mixed_windows`). Untagged, the rows are gone from the copy too. `EXCHANGE PARTITION` is refused by the server for tables with a secondary engine.
- Business delete: any other delete, including cancellations and legal erasure requests. The live row is removed from DuckDB (`WHERE pk = ? AND __archived_at IS NULL`).

A primary key purged and inserted again gives one archived row and one live row with the same key; the key is unique only among live rows.

### Query offload and plan translation

The server decides whether to try offload: `use_secondary_engine` is ON or FORCED, the statement is not part of a multi-statement transaction (MySQL never uses a secondary engine there: `BEGIN`, `autocommit=0`), every table in the query has `SECONDARY_ENGINE=duckdb` and is loaded, and our pre-prepare hook finds the estimated cost above `secondary_engine_cost_threshold` or a scan of a loaded table of at least `duckdb_offload_min_rows` rows (InnoDB's estimates can be far too low). Then:

1. Prepare hook: creates our per-statement context.
2. Optimize hook: we walk the query block (select list, FROM and joins, WHERE, GROUP BY, HAVING, ORDER BY, LIMIT, subqueries, set operations). Every item must be on the allow list (the SQL coverage tracker lists what is covered). If all is supported, we generate DuckDB SQL text, prepare it in DuckDB (a bind error is a refusal, before anything is sent), and set `join->override_executor_func`, with the `USE_EXTERNAL_EXECUTOR` flag so the server builds no iterators. Otherwise we reject with a reason (optimizer trace, status counter, the error with FORCED), and in LIVE scope the query runs on InnoDB. Since 2026-11-23 (T2) the statement also starts in DuckDB here and its first chunk is fetched: DuckDB runs the blocking parts of the plan (hash join builds, aggregates, sorts) before it, so out of memory or a full temporary disk become a refusal and InnoDB answers.
3. Executor function: sends the first chunk, then reads the rest of the result chunk by chunk (streamed, never materialized), converts each value to the MySQL type of its select-list item, and sends rows to the client.

- Joins are offloaded when all tables in the query are DuckDB tables and loaded; generating SQL from the query block lets DuckDB apply its own optimizer, including join order.
- LIVE scope adds `__archived_at IS NULL` for each history table; FULL omits it.
- Limits: only top-level SELECT results sent to the client are offloaded; INSERT ... SELECT, CREATE ... SELECT, SELECT ... INTO and subqueries inside DML run on InnoDB. No offload inside a transaction that has already written (and MySQL itself does not offload in multi-statement transactions).
- EXPLAIN shows the generated DuckDB SQL and DuckDB's plan as notes; DuckDB errors with a MySQL equivalent return MySQL's code with both messages (1242, 1317 for KILL, 3024 for max_execution_time).
- The framework provides the hooks; the translation is entirely our work.

### FULL scope guard (duckdb_guard)

Under FULL scope a query that ends up on InnoDB would return only live rows, silently. When `use_secondary_engine=OFF`, or when the server decides not to try offload, our engine hooks are never called, so the engine alone cannot prevent it. The guard closes the gap without core changes:

- The server raises table access READ events in `open_tables()` (sql/sql_base.cc), before `open_secondary_engine_tables()` decides between primary and secondary, and before any row is read.
- The server already supports statements that can execute only in the secondary engine (`lex->set_execute_only_in_secondary_engine()`, used for CUBE, TABLESAMPLE, GROUPING SETS). With `use_secondary_engine=OFF` such a statement fails; otherwise it is treated as FORCED, so failing to offload is an error and never a fallback.

On each table access event (READ, and since 2026-11-16 UPDATE and DELETE, so UPDATE / DELETE / TRUNCATE of a history table under FULL are stopped: they read only live rows) the guard:

1. Ignores tables that are not history tables (registry of loaded retain_history tables kept by the plugin).
2. Ignores the statement if the effective `duckdb_history_scope` (including SET_VAR) is not FULL.
3. With `use_secondary_engine=OFF`, raises our own error: `duckdb_history_scope=FULL requires DuckDB execution, but use_secondary_engine=OFF`.
4. With the table not loaded or `duckdb_enable=FALSE`, raises our own error saying so.
5. Otherwise marks the statement secondary-only. If our optimizer hook then rejects it, the error text comes from our `find_secondary_engine_offload_fail_reason` hook.

- Statements that write and also read a history table under FULL are rejected (decided 2026-11-16, Open questions).
- The reason value passed to `set_execute_only_in_secondary_engine()` comes from a fixed server list with no DuckDB entry; its text is shown only if the server raises its own error, which steps 3 and 4 precede. We still verify it has no side effect beyond the message.
- Replica applier threads do not raise these events; FULL scope concerns user reads only.
- The engine refuses `duckdb_history_scope=FULL` unless the guard plugin is active; both come from the same plugin-load-add.

### Semantic equivalence

The same query must return the same result on both engines. Areas to cover:

- Type mapping: DECIMAL precision and scale, unsigned integers, DATETIME and TIMESTAMP with time zones, BIT, ENUM, SET, JSON.
- Collations. GROUP BY, DISTINCT, ORDER BY and comparisons on strings must follow the column collation. Under utf8mb4_0900_ai_ci, "José" and "jose" are equal; under the DuckDB default comparison they are not. This is the largest source of silent wrong results. Implemented (DWL#6 step A, 2026-11-14): for each string column whose collation DuckDB cannot compare, a hidden weight column computed with the server's own `strnxfrm` at load and apply time; comparisons, joins, GROUP BY, ORDER BY, MIN/MAX and COUNT(DISTINCT) use it, which gives exactly MySQL's semantics; PAD SPACE binary collations use rtrim keys (CHAR columns of base tables their own value, 2026-11-26: CHAR is stored without trailing spaces). Since DWL#9 item 2 (2026-12-01 to 12-04) also LIKE, string expressions, SELECT DISTINCT, IN subqueries, DISTINCT set operations and LOCATE / INSTR / POSITION under non-binary collations, through MySQL's own code registered in DuckDB (`mysql_like`, `mysql_weight`, `mysql_locate`); still refused: UPPER / LOWER and an IN subquery whose two sides have different collations. A grouped string value shown in a join: exact with the table's primary key in GROUP BY; otherwise each result group is checked in the query to hold one stored value (2026-11-22), and an ambiguous group sends the query to InnoDB (whose value depends on its join order).
- Numbers: exact DECIMAL division and AVG as MySQL computes them (9-digit words, truncation, `div_precision_increment`); unsigned `+` / `*` only when they cannot leave 0..2^64-1 (MySQL raises error 1690); unsigned subtraction checked in DuckDB, a row out of range sends the statement to InnoDB (FULL: error 1690; DWL#9 7a, 2026-12-09). Columns with a special lake value (TIME, ENUM, SET, YEAR, BIT) are translated only by the functions that know them.
- NULL handling and MySQL implicit type conversions.
- Function mapping, one function at a time, with an allow list. Anything not on the list causes rejection.

### Freshness and consistency

Propagation is asynchronous, so a query on DuckDB sees data up to the last applied transaction. The lag is exposed through status variables and, since DWL#11 11f, per table in `INFORMATION_SCHEMA.DUCKDB_TABLES` (`APPLY_LAG_SECONDS`: the age of the oldest transaction committed in MySQL that changed the table and is not in DuckDB yet; `APPLIED_ROWS`). Later we need a policy, configurable per session: accept a bounded lag, wait until DuckDB has applied the GTID the session needs (similar to WAIT_FOR_EXECUTED_GTID_SET), or, in LIVE scope only, fall back to InnoDB when the lag is above a threshold. Implemented in the POC (DWL#6): read your own writes, `duckdb_offload_wait_applied` (session, default ON) waits until the applier has applied the connection's last commit, at most `duckdb_offload_wait_timeout_ms` (default 5000), then the query runs on InnoDB; FULL scope queries wait without that limit (no InnoDB answer exists; KILL QUERY and `max_execution_time` stop them). After a DDL the session's next statement waits for the copy refresh (`duckdb_ddl_wait_refresh`, T0). While a copy is rebuilt on the refresh worker (state `REFRESHING`), queries on it run on InnoDB (refusal `table_refreshing`), and FULL scope queries wait up to `duckdb_offload_wait_timeout_ms`. The applier counts as caught up only when the batch in flight is committed too (11h), and the read-your-own-writes wait ends at that commit. Fixed in DWL#10 10b: a connection's first offloaded query registered it with an empty position, so a later query did not wait for the writes made before it; the first registration now keeps the end of the binary log at that moment. Snapshot isolation across statements is not an issue: MySQL never offloads inside a multi-statement transaction.

## History retention and query scope

### The duckdb_history_scope parameter

The variable exists at global and session level and can be set per statement with the SET_VAR optimizer hint (plugin variables support `PLUGIN_VAR_HINTUPDATEABLE`, so no server change is needed). It affects only tables with retain_history enabled; all other tables behave as a classic secondary engine.

|  | LIVE | FULL |
|---|---|---|
| orders means | Live rows only | Live and archived rows |
| Where it can run | InnoDB or DuckDB, same result | DuckDB only |
| If offload is not possible | Silent fallback to InnoDB | Error, never fallback (duckdb_guard) |
| Separate history name | a history view (`duckdb_history_view`, DWL#17 17d-2) gives the full history | Not needed |

With this, both models coexist: LIVE gives the separate-name model and FULL gives the same-name model. A separate table name is not possible from a plugin alone, because MySQL resolves table names against the data dictionary; since DWL#17 17d-2 (2027-01-01) the separate name is a view, `CREATE VIEW orders_history AS SELECT * FROM orders WHERE duckdb_history() = 1 WITH CHECK OPTION` (created by `duckdb_history_view()`): the marker function tells the offload translator to read the view's one table reference without the archived filter (the instance is the view's table, not the marker's argument, which MySQL's equality propagation may move; fixed 2027-01-01), the guard forces DuckDB execution and stops writes through it, and the view's definer needs DUCKDB_HISTORY_READER. A `SET_VAR` hint inside a view is dropped by MySQL (measured), and an empty alias table would answer silently empty without the guard, so both were rejected.

### Rules for FULL scope

- No silent fallback. If a query touching a history table cannot be offloaded, it fails with a clear error. Returning 90 days when the user asked for five years is the worst possible outcome.
- Mixed read and write statements. Writes always go to InnoDB. INSERT ... SELECT, UPDATE or DELETE with a subquery, and CREATE TABLE ... AS SELECT that read a history table are rejected (decided 2026-11-16, see Open questions). An UPDATE that targets an archived row affects 0 rows.
- Read-your-writes. DuckDB sees only committed and applied changes, so a session that writes to a history table and then reads it under FULL in the same transaction does not see its own changes. Such reads are refused.
- Resolution time. The scope is resolved at execution, not when a statement is prepared or a view or routine is created.
- Privilege. Switching to FULL requires a dynamic privilege, for example DUCKDB_HISTORY_READER, because archived data was removed from InnoDB on purpose.
- Same global value everywhere. Different global values on different servers make the same query return different answers depending on routing, so the global setting belongs in the configuration.
- Observability. EXPLAIN shows the scope used, and status counters report FULL scope rejections.

### Durability of the history

With history retention, DuckDB is no longer a disposable copy: it holds the only copy of archived rows, so it must be treated as primary storage for that data.

- Backup: the copy must be at exactly the InnoDB backup's point (the cut): a restored server starts with a new binary log, so a copy behind would miss transactions and a copy ahead would get them twice. Since DWL#14 step 14a (2026-12-22): on a server where nothing commits, `duckdb_backup_begin('<dir>')` waits for the applier, records the cut (`gtid_executed` and applied position) in `lake.__mysql.backup_cut`, checkpoints and copies `repository.duckdb`; XtraBackup takes InnoDB right after. At the first start after a restore, the applier starts at the binary log file whose `Previous_gtids` plus `gtid_purged` equal the cut's GTID set, or refuses to start. A copy with `duckdb_enable = OFF` or mysqld stopped still works for the same server with its binary logs. Since 14b (2026-12-22): online backup while writes go on: `duckdb_backup_begin` copies the repository at the applied position P and holds the binary logs from P, XtraBackup takes InnoDB at X, `duckdb_backup_end` copies the binary log segment from P past X; at restore the applier replays the segment up to X (found by GTID sets; marker state `replaying`, resumed after a crash) and goes on in the new binary log; DDL during the backup refused. Since 14d (2026-12-23): the same two functions around `CLONE INSTANCE`; the recipient keeps `duckdb_enable = OFF` (persisted) until its lake is replaced by the donor's copy and segment. The clone plugin cannot carry the copy: it calls the engines in no defined order (a hash of the storage engine plugins) and called DuckDB before InnoDB in the spike. Since 14c (2026-12-23): point-in-time recovery with `mysqlbinlog | mysql` after a restore, tagged purges keep their tag. The applier refuses a binary log the copies do not follow (last applied GTID not in `gtid_executed`, or applied position past the end of its file); since 2026-12-26 that check runs only once the server is operating, because after a crash `gtid_executed` is completed late in the start. Since 14f (2026-12-23): `duckdb_history_restore` brings one table's archived rows back from a backup copy of the repository under `duckdb_restore_path` (missing rows added, different ones reported or replaced), local or replicated, with undo. Since 14g (2026-12-24/25): `duckdb_export` writes a batch of copies (Parquet, CSV or JSON, LIVE or FULL scope) with a manifest at one applied position, `duckdb_history_import` puts its archived rows into history copies, `duckdb_import` its live rows into InnoDB; files under `duckdb_files_path`. Manual: Operations, Backup and restore; Import and export.
- Replicas: a new replica needs the DuckDB history too; it cannot be rebuilt from binlogs that have been purged. It gets it from a backup (14b), from CLONE with the backup functions around it (14d), or from a FULL export imported on an empty server that then replicates from the manifest's position (14g-3, hand test 58). The avoid-purge tag replicates, so a replica's applier archives the same rows.
- DDL (since DWL#4 step 4d, `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`): ALTER, TRUNCATE, partition DDL and RENAME TABLE are allowed; the applier refreshes the copy keeping the archived rows (converted to new column types; ENUM / SET indexes recomputed with the new definition) and follows renames. DROP TABLE and `SECONDARY_ENGINE = NULL` keep the history in the lake and mark it stale. SECONDARY_LOAD reattaches a stale copy (strict structure check, every difference reported); `adopt_history_from` gives it to a table with another name (DWL#3).
- Unload: discarding history (SECONDARY_UNLOAD of a history table, or removing a stale copy) requires `SET SESSION duckdb_unload_history_confirm = ON`, because it destroys data that exists nowhere else. Lake data is never deleted implicitly; archived rows are deleted or changed only on request, with `duckdb_history_delete` / `duckdb_history_update` (DWL#8: `DUCKDB_HISTORY_ADMIN`, WHERE required, one server at a time, recorded in `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`).
- Binlog retention: since 2026-12-15 the applier registers the binary log file it still needs with the server (`register_log_info`, as a reader of that file), so `PURGE BINARY LOGS` and `binlog_expire_logs_seconds` stop there, with the server's warning 1867. While the applier is stopped nothing is protected: if files are purged before it has read them, the copy has a gap; the applier detects it, names the affected tables and stops (`duckdb_apply_gap_action=STOP`) or continues at the first available binary log; the tables are reloaded and `duckdb_apply_start_position` restarts the applier.
- Consistency check (DWL#10 10c): `SELECT duckdb_check_copy('db.table')` compares a copy with InnoDB row by row at one position (it waits for the applier, blocks writes on the table while it reads it, and compares both ways with `EXCEPT ALL`); a history copy compares its live rows. A `DIFFERENT` answer names the first differing keys; the repair is a reload (history: the resync keeps the archived rows).

### History maintenance (DWL#8, done, part of the POC)

Archived rows can be changed only by the plugin: InnoDB does not have them.
Design agreed 2026-11-28 (DWL-08). Phase 1 done 2026-11-28:
`duckdb_history_delete` and `duckdb_history_count` in local mode, force and
the `DIVERGED` state, the request log. Phase 2 done 2026-11-29:
`duckdb_history_update` with constant values stored as a load stores
them. Phase 3 done 2026-11-29: undo per table (attribute, row marks,
measured cost +3% to +14% on FULL queries during the window for a
clustered delete). Phase 4 done 2026-11-29: the replicated mode.

- Two loadable functions registered by the plugin, available as soon as
  it is loaded, in every database: `SELECT duckdb_history_delete('DELETE
  FROM db.t WHERE ...', force [, replicate])` and `duckdb_history_update`.
- WHERE required (a constant WHERE counts as none); one table with a copy;
  translated with MySQL's semantics by the offload translator.
- `force = FALSE`: archived rows only, the copy stays identical to InnoDB;
  `TRUE`: live rows too, the copy is marked `DIVERGED` (no offload) until
  a reload.
- Local by default: this server's copy only, not in the binary log, so the
  DBA runs it server by server and can stop after the first.
  `replicate = TRUE`: a plugin session writes the request to
  `__duckdb.history_requests` (own GTID), and every server's applier, the
  source's included, applies it at that position with the source's
  translation (rows and SET values as DuckDB SQL), in one DuckDB
  transaction with its applied position; a server without the copy
  records it as failed and goes on.
- Undo (revised 2026-11-29): only on tables with the attribute
  `"history_undo_days": N` (N up to `duckdb_history_undo_max_retention_days`,
  default 1), never for live rows. A delete marks the archived rows
  (`__deleted_by`, invisible to queries) instead of copying them; an update
  keeps only the changed columns' old values. `duckdb_history_undo(<id>)`
  restores on the server where the request ran; each server's binlog
  applier makes requests final when their window ends, when idle;
  `duckdb_history_undo_purge(<id>)` does it at once; `SET SESSION
  duckdb_history_undo = OFF` skips undo (legal erasure).
- Erasure (DWL#17 17c, 2027-01-01): a documented procedure (manual,
  operations/erasure.md): plain DELETE of the live rows, replicated
  `duckdb_history_delete` with undo OFF, pending requests made final,
  `duckdb_history_redact(id [, TRUE])` for request statements that hold
  the subject's data (the log keeps statements and UPDATE values; the
  redaction keeps the audit fields and records a `REDACT` request;
  replicated, it also empties the request's row in
  `__duckdb.history_requests`; refused while the request is undoable),
  then `duckdb_compact_lake` on every server (a deleted row keeps its bytes
  in the file until then). Binary logs, backups and exports keep the data
  until they expire; a restore or import from them needs the erasure
  again.
- Privilege `DUCKDB_HISTORY_ADMIN` plus DELETE / UPDATE on the table.

## Operations

- Resource limits: `duckdb_memory_limit` and `duckdb_threads` are mandatory and dynamic; `duckdb_max_concurrent_queries` caps the offloaded queries computing at once, in two lanes so that short queries do not wait behind heavy ones (DWL#12, 2026-12-18). Out of memory (DWL#12, 2026-12-19): a query is refused with the reason `out_of_memory` before its first rows (InnoDB answers with ON), an error after them; a batch commit, or a large transaction applied in pieces (2026-12-20), that runs out of memory is retried by the applier (state `waiting for DuckDB memory`) instead of stopping it; `duckdb_apply_batch_max_bytes` bounds the memory of a batch. CPUs available (DWL#12 step 7, 2026-12-20): the smaller of the CPU affinity (the server's `my_num_vcpus()`, from our own copy of `library_mysys`) and the cgroup CPU quota (v2 `cpu.max`, v1 cfs, the smallest up the cgroup tree, which `my_num_vcpus()` does not read), applied whatever `container_aware` says; it bounds `duckdb_threads` and `duckdb_executor_threads` and sizes their automatic values, logged at startup. Memory admission was measured and parked (DWL#26).
- DDL on a loaded table: renamed, changed in place or rebuilt on the refresh worker without stopping the other tables (Change propagation); history copies keep their archived rows (Durability of the history).
- Observability (implemented): 79 status variables (applier state and position, applied position and GTID, batches, changes, pieces, purges and archived rows, DDL in place / refreshes / renames / failures, the refresh queue, the batch scale and largest batch, the time split read / write / commit / refresh and the wait for the committer, offloaded and refused queries with the last reason, guard counters, executor pool, DuckDB memory, spill and WAL size, a backup begun and not ended), `INFORMATION_SCHEMA.DUCKDB_TABLES` (state, refresh progress, lag and rows applied per table) and `DUCKDB_HISTORY_REQUESTS`; Performance Schema stages with progress; the optimizer trace and EXPLAIN notes for offload; a PMM / Grafana dashboard with custom queries (`monitoring/`). Still to do (DWL#20): refusal reasons aggregated (not only the last), lake size on disk.
- Consistency and crashes: `duckdb_check_copy()` after any incident (Durability of the history); a restart needs nothing (the applier resumes from its position, an interrupted load leaves no copy, an interrupted refresh runs again).
- Testing (implemented): MTR suite `duckdb` (114 tests on 2026-12-30, some with a source and a replica: plugin, startup and repository checks, load, applier, DDL in place and refresh worker, history and history requests, backup and restore, history restore, export and import, guard, super_read_only, foreign keys, transactions, crash points, binlog safety and gaps, apply overlap and lag, DECIMAL overflow, collations, window functions, ROLLUP / CUBE, functions, time zones, INFORMATION_SCHEMA, offload rules, the offload query and refusal lists, types); every query runs with use_secondary_engine OFF and FORCED and results are compared; unit tests (54, `duckdb_apply-t`); manual tests for restarts, replicas, semi-sync and performance (`tests_to_run/manual-test-plan.md`); `crash_loop.sh` for kill -9 under load.

## Build and source integration

The whole feature builds in one CMake run together with the server, with the same compiler and C++ standard as the server (C++23, top-level CMakeLists.txt). DuckDB accepts 17, 20, 23 and 26. The setup was verified with C++20 on 2026-11-05 with GCC 15.3 on Fedora 43: all 480 C++ files of DuckDB, its extensions and DuckLake (built until 2026-12-17) compiled with `-std=c++20` and no errors, and a statically linked C++20 smoke test passed (Appendix B). On 2026-11-07 the first in-tree build compiled all 480 C++ files with clang++-21 and `-std=c++23`, and the build smoke test passed.

### Upstream sources (git submodules)

| Path | Repository | Pin |
|---|---|---|
| `extra/duckdb/duckdb` | https://github.com/duckdb/duckdb.git | tag v2.0.1 since 2026-12-13 (v2.0.0, d54cbbe3df17, released 2026-10-21, before) |

- Code comes from the original upstream repositories. We do not patch DuckDB unless a bug is a hard stopper; then the preferred path is an upstream fix and a pin move, with a patch file applied at build time only as a last resort.
- From DuckDB we build `src/`, `third_party/` and the extensions `core_functions`, `parquet`, `json`, `icu`; we do not build `tools/` (shell), tests or benchmarks.
- The DuckDB submodule is marked `shallow = true`; because of the shallow clone we pass `OVERRIDE_GIT_DESCRIBE` (`DUCKDB_GIT_DESCRIBE` in `cmake/duckdb.cmake`, v2.0.1) to get the right version string; it must follow the submodule pin.
- DuckLake was a submodule until 2026-12-17, only to migrate old lakes (see Migration from DuckLake); CRoaring (v5.6.1), which only DuckLake used, was removed the same day.
- Release tarballs must include the submodules, as for rocksdb, and the SBOM lists them with their pins and licenses.

### Files we write (not from upstream)

- `extra/duckdb/extension_config.cmake`: loads the four extensions, links them statically, forces the server's C++ standard on every target (DuckDB's bundled re2 adds `-std=c++17`; at the end of configuration we set the standard on all targets and drop those flags, without touching upstream files), and keeps DuckDB's `clangd_cache` helper out of the build.
- `cmake/duckdb.cmake`: one ExternalProject, `duckdb_ext` (`croaring_ext` before it until 2026-12-17), and imported static targets.
- `storage/duckdb/`: the plugin.

### ExternalProject wiring

- At configure time nothing is built; at build time the plugin target depends on `duckdb_ext`, so everything builds in the same `make` or `ninja` run. DuckDB is not rebuilt on every build: it is reconfigured and rebuilt incrementally when the submodule pin moves, when our extension config changes, or when the forwarded CMake arguments change. Hand edits inside the DuckDB sources are not tracked (we do not patch DuckDB); deleting the `duckdb_ext-build` stamp forces a rebuild.
- Forwarded from the MySQL build: C and C++ compilers, `CMAKE_CXX_STANDARD` of the server (23), build type (cache variable `DUCKDB_BUILD_TYPE`, default the MySQL build type, overridable because DuckDB debug assertions are slow), sanitizer flags (DuckDB's `ENABLE_SANITIZER` and `ENABLE_UBSAN` follow `WITH_ASAN` and `WITH_UBSAN`; they default to ON upstream), PIC, the compiler launcher (ccache).
- DuckDB options: `BUILD_SHELL=OFF`, `BUILD_UNITTESTS=OFF`, `ENABLE_UNITTEST_CPP_TESTS=OFF`, `BUILD_BENCHMARKS=OFF`, `ENABLE_JEMALLOC=OFF` (no second allocator in mysqld), `ENABLE_EXTENSION_LOAD=OFF`, `ENABLE_BUILTIN_HTTPLIB=OFF`, `DUCKDB_EXTENSION_CONFIGS=<our config>` (the CMake name in DuckDB 2.0; `EXTENSION_CONFIGS` is the Makefile name and is ignored by CMake).
- DuckDB warnings stay DuckDB's own: the server's `-Werror` maintainer flags do not apply to DuckDB sources. C++20 and later give deprecation warnings in DuckDB headers (for example `std::atomic_load` on `shared_ptr`), warnings only.
- The installed DuckDB CMake package exists only after the build, so we declare imported targets ourselves. Link set: `libparquet_extension.a`, `libjson_extension.a`, `libicu_extension.a`, `libcore_functions_extension.a`, `libduckdb_static.a` (contains fmt, re2, zstd, mbedtls, utf8proc and the other bundled libraries), `-ldl`, `-lpthread` (until 2026-12-17 also `libducklake_extension.a` and CRoaring's `libroaring.a`). Headers: `duckdb.h`, `duckdb_static_extension.h`.
- The plugin is `MYSQL_ADD_PLUGIN(duckdb ... STORAGE_ENGINE MODULE_ONLY LINK_LIBRARIES ...)`, built with `-fvisibility=hidden` and a version script that exports only the plugin entry points, so DuckDB's bundled libraries do not clash with the server's.
- The plugin uses the DuckDB C API (`duckdb.h`) only: a small stable header, and DuckDB exceptions never cross into server code.
- In `Init()`, before opening the database, the plugin registers each extension with `duckdb_register_static_extension(duckdb_extension_<name>_describe)`.

### Debugging

- DuckDB is linked into `ha_duckdb.so`, not into mysqld; DWARF info points to `extra/duckdb/duckdb/src/...`, so one gdb or IDE session covers server, plugin and DuckDB (`set breakpoint pending on`, because the plugin is loaded after mysqld starts). `./mtr --gdb` and `--manual-gdb` work as for any plugin. Hidden visibility does not remove debug symbols.
- DuckDB writes its own `compile_commands.json` in its build directory; a post-build step merges it into the top-level one for clangd and IDE navigation.
- With sanitizers enabled, DuckDB is built with the same flags, so errors inside DuckDB give full stack traces back into the server.

### Build facts

- Full DuckDB build from scratch: about 65 minutes with 6 jobs on the test machine; then incremental. The DuckDB build directory takes about 6 GB.
- The RelWithDebInfo smoke binary is 1.5 GB, almost all debug info; `ha_duckdb.so` will be similar, so packaging needs stripping or separate debuginfo.
- Packaging is decided later; everything must ship in one tarball.

## POC scope

Features:

1. Create a table with a secondary engine: `SECONDARY_ENGINE=duckdb`, `retain_history` attribute, preconditions checked at load.
2. Load from the primary: SECONDARY_LOAD through the Appender into the lake, binlog position recorded.
3. DML on InnoDB applied to DuckDB: binlog observer, reader, batch commit, crash-safe applied position (the prepare workers designed in v0.3 were not needed; a separate committer thread came with DWL#11 11h).
4. Purge on InnoDB without affecting DuckDB: tagged GTID `duckdb_avoid_purge` becomes archive marks.
5. Reporting reads from DuckDB: offload through the external executor, SQL generated from the query block, single-table and join queries, LIVE and FULL scope, FULL guarded by `duckdb_guard`.

Also in the POC: build integration (Build and source integration), all variables except encryption, startup sequence and location checks, `duckdb_enable`, status variables for lag and offload.

6. History maintenance (done, DWL#8): `duckdb_history_delete` /
   `duckdb_history_update`, local by default or replicated, with undo.

Out of the POC: encryption, `binlog_encryption`, DROP PARTITION as purge, the separate `orders_history` name, XtraBackup integration, compaction scheduling, write-and-read statements under FULL (rejected). Added to the POC during development: the freshness wait (`duckdb_offload_wait_applied`), DDL on loaded and history tables (refresh with archived rows kept), weight columns for every collation, the types YEAR / BIT / TIME / ENUM / SET, exact decimal division, `duckdb_offload_min_rows`, lake relocation (removed with DuckLake on 2026-12-17), `INFORMATION_SCHEMA.DUCKDB_TABLES`, foreign keys.

**Status (2026-11-17): the five features work end to end** in MTR and on Marco's reference instance; the exit criterion is met: on the release build with 10.5 million rows, offloaded queries ran 54x to 584x faster than InnoDB (`perf/results-2026-11-1*-release*.txt`), with identical results.

No core code changes: everything lives in `storage/duckdb/`, `extra/duckdb/` and `cmake/duckdb.cmake`.

POC tests (MTR suite `duckdb`):

- Startup: default and custom `duckdb_data_path`, creation of directory and lake file, refusal when DuckLake data files exist without catalog or a DuckLake lake was never migrated (MTR `lake_ducklake_refused`), permission refusals and warnings, missing mandatory variables, `loose-` options without the plugin.
- `duckdb_enable`: same output as without the plugin; runtime OFF and ON.
- Load: preconditions (PK, FK, types, binlog settings), retain_history load once.
- Propagation: INSERT, UPDATE, DELETE, REPLACE, INSERT ... ON DUPLICATE KEY UPDATE, LOAD DATA; collapse cases; restart and crash recovery from the applied position.
- Purge: tagged and untagged deletes; purge then reinsert of the same key (a tag change at runtime was tested until the configurable tag was removed, 2026-11-12).
- Offload: OFF versus FORCED result comparison in LIVE; joins; rejections and fallback; FULL errors from the guard.

Exit criterion: the five features work end to end in MTR, and a reference analytical workload shows a measured speedup versus InnoDB.

## Data type mapping

Recorded 2026-11-23 (the same tables are in the manual, [Tables with a DuckDB copy](https://tusamarco.github.io/percona-server-duckdb-se/using/tables/#data-types);
keep both current with the coverage tracker below).

How each MySQL column is stored in the DuckDB copy (the lake), and what that
means for queries. The rule behind every row: a query that runs in DuckDB
returns exactly what InnoDB returns; what cannot be translated exactly is
refused and runs on InnoDB (with `use_secondary_engine = FORCED`: an error
with the reason).

| MySQL type | DuckDB type in the lake | Notes |
|---|---|---|
| `TINYINT`, `SMALLINT`, `MEDIUMINT`, `INT`, `BIGINT` | `TINYINT`, `SMALLINT`, `INTEGER`, `INTEGER`, `BIGINT`; `UTINYINT` ... `UBIGINT` when `UNSIGNED` | Unsigned `+` and `*` run in DuckDB only when they cannot leave 0..2^64-1; unsigned `-` is checked in DuckDB, a row out of range sends the statement to InnoDB (FULL: error 1690; DWL#9 7a, 2026-12-09). |
| `DECIMAL(p,s)`, p ≤ 38 | `DECIMAL(p,s)` | Exact. Results MySQL declares above 38 digits: `duckdb_decimal_overflow` (manual, [Queries in DuckDB](https://tusamarco.github.io/percona-server-duckdb-se/using/queries/)). |
| `DECIMAL(p,s)`, p > 38 | not supported | The table cannot be loaded. |
| `FLOAT`, `DOUBLE` | `FLOAT`, `DOUBLE` | FLOAT values are sent as FLOAT (MySQL's shortest digits). SUM / AVG: last digits can differ (`duckdb_offload_float_aggregates`). |
| `DATE` | `DATE` | Zero dates (`0000-00-00`, month or day 0) cannot be loaded. |
| `DATETIME(n)` | `TIMESTAMP` (microseconds) | Zero dates cannot be loaded. |
| `TIMESTAMP(n)` | `TIMESTAMP`, in UTC | MySQL stores UTC too; constants are converted in the session time zone as MySQL does. Functions on TIMESTAMP columns run in the session time zone (row "Functions on TIMESTAMP columns" of the SQL coverage tracker). Zero timestamps cannot be loaded. |
| `TIME(n)` | `BIGINT`, signed microseconds | Keeps MySQL's full range, -838:59:59 to 838:59:59 (DuckDB's TIME covers only one day). Compared, grouped and ordered as MySQL; most functions refused (manual, [Queries in DuckDB](https://tusamarco.github.io/percona-server-duckdb-se/using/queries/)). |
| `YEAR` | `USMALLINT` (the year number) | A YEAR column is shown `0000` as MySQL does. |
| `BIT(n)` | `UBIGINT` (the value) | Sent to the client as bytes, as MySQL. |
| `ENUM` | `VARCHAR` (the value) + hidden `__n_<col>` `USMALLINT` (the element position) | `ORDER BY e` and `e = 2` / `e + 0` use the position, comparisons and MIN/MAX the string, as MySQL. |
| `SET` | `VARCHAR` (the value) + hidden `__n_<col>` `UBIGINT` (the bitmask) | As ENUM, with the bitmask. |
| `CHAR`, `VARCHAR`, `TINYTEXT` ... `LONGTEXT` | `VARCHAR` (UTF-8) + hidden `__w_<col>` `BLOB` for some collations (below) | Any character set is converted to UTF-8 at load. |
| `BINARY`, `VARBINARY`, `TINYBLOB` ... `LONGBLOB` | `BLOB` | The bytes as they are. |
| `JSON` | `JSON` (DuckDB's JSON type: text, validated) | The text MySQL prints for the value, the same from the load and from the binary log (the applier turns MySQL's binary JSON into it with the server's code). Selecting the column, `IS [NOT] NULL` and `COUNT(j)` run in DuckDB; comparisons, `->` / `->>`, JSON functions, GROUP BY, ORDER BY, DISTINCT, other aggregates and set operations on it are refused. Partial JSON updates (`binlog_row_value_options = PARTIAL_JSON`) make the copy stale: keep that variable empty. |
| Spatial types (`GEOMETRY`, `POINT`, `POLYGON` ...) | `BLOB` (SRID + WKB, MySQL's bytes) | Selecting the column, `IS [NOT] NULL` and `COUNT(g)` run in DuckDB; spatial functions and comparisons are refused. |
| Generated columns (VIRTUAL, STORED), expression defaults | the column's own type | The values InnoDB computed (load and binary log row images carry them, virtual ones too); queries on them run in DuckDB (2026-11-26). |
| `VECTOR` | not supported | The table cannot be loaded. |

Hidden columns (`__w_`, `__n_`, and `__archived_at` in history copies) are
in the lake only: MySQL users see the table's own columns; they are visible
when reading the lake directly (manual, [Troubleshooting](https://tusamarco.github.io/percona-server-duckdb-se/operations/troubleshooting/#reading-the-lake)).

How string comparisons follow the MySQL collation in DuckDB:

| MySQL collation | In DuckDB | Behaviour |
|---|---|---|
| binary strings (`BINARY`, `VARBINARY`, `BLOB`), NO PAD binary (`utf8mb4_0900_bin`) | the bytes | Exact. |
| PAD SPACE binary (`utf8mb4_bin`, `utf8mb3_bin`) | CHAR columns: the value itself (stored without trailing spaces, 2026-11-26); VARCHAR and expressions: the value without trailing spaces (`rtrim`); a padded key to sort | `'a' = 'a '` as MySQL. |
| `latin1_bin`, `ascii_bin` | the hidden weight column; for expressions (no weight column) the value, as the bytes and their order match | Exact. |
| every other collation: `_ci`, `_ai_ci`, `_as_cs`, `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci` and other non-UTF-8 ones | the hidden weight column `__w_<col>`: MySQL's own sort weight of each value, computed at load and by the applier | Comparisons, GROUP BY, ORDER BY, joins and DISTINCT counts exactly as InnoDB, including accents and non-ASCII text. An expression has no weight column: `mysql_weight()` computes MySQL's weight in DuckDB (DWL#9 2b); LIKE through `mysql_like()` (2a); SELECT DISTINCT and UNION / INTERSECT / EXCEPT on the collation keys (2c). Not supported yet: UPPER / LOWER (not translated). |

A value shown from a group (`GROUP BY name` under `_ci`) can be any of the
values the collation calls equal (`'José'`, `'jose'`): MySQL shows the
first row it meets, which depends on its plan. `duckdb_grouped_spelling`
(2026-12-02): ANY (default) shows one of the spellings, the same value
for the collation; STRICT checks each group of the result and the query
runs on InnoDB when a group holds more than one stored spelling (manual,
[SQL support](https://tusamarco.github.io/percona-server-duckdb-se/using/sql-support/)).

Compared with MariaDB's DuckDB storage engine (reviewed 2026-11-23,
mariadb.com/docs/server/server-usage/storage-engines/duckdb-storage-engine):
there the table lives only in DuckDB, so the mapping aims at storing the
data; here a query in DuckDB must give InnoDB's result, so several choices
differ:

| Type / collation | MariaDB DuckDB engine | Here | Why |
|---|---|---|---|
| `DECIMAL(p > 38)` | `DOUBLE` (or `DECIMAL(38,s)` with an option) | not loadable; results above 38 digits handled exactly (`duckdb_decimal_overflow`) | DOUBLE loses precision silently |
| `TIMESTAMP` | `TIMESTAMPTZ` (server and DuckDB time zones must match) | `TIMESTAMP` in UTC; constants converted in the session time zone | no shifted values |
| `TIME` | DuckDB `TIME` | `BIGINT` microseconds | DuckDB TIME covers one day, MySQL TIME ±838 hours |
| `ENUM`, `SET` | `VARCHAR` | `VARCHAR` + hidden position / bitmask | ORDER BY and numeric use follow the position |
| `BIT` | `BLOB` | `UBIGINT` | numeric comparisons and `b + 0` |
| `YEAR` | `INTEGER` | `USMALLINT` | same; shown `0000` as MySQL |
| `_ci`, `_ai_ci`, `general_ci`, `unicode_ci` | DuckDB `NOCASE[.NOACCENT]` ("results can differ from InnoDB") | MySQL's weights in a hidden column | identical results, also for non-ASCII text |
| `_bin` | byte comparison | PAD SPACE as MySQL (rtrim) | `'a' = 'a '` in MySQL |
| non-UTF-8 character sets | rejected | converted to UTF-8, weights where needed | latin1 schemas (HammerDB) |
| `JSON` | `VARCHAR` | DuckDB `JSON` type (stored as text, validated); MySQL's printed text, from the load and from the binary log; only selecting, IS NULL and COUNT translated (2026-11-23) | the text InnoDB returns; JSON comparison rules differ |
| spatial types | `BLOB` | `BLOB` (SRID + WKB); only selecting, IS NULL and COUNT translated (2026-11-23) | the bytes InnoDB returns |

## SQL coverage tracker

What an offloaded query can contain, against the SQL standard (SQL:2016
core and the common optional features) and the MySQL dialect that
applications use. Only reads are offloaded: writes, DDL and transactions
stay on InnoDB by design. Anything not covered is not an error: with
`use_secondary_engine = ON` the query runs on InnoDB (with FORCED it fails
with the reason). The rule for every item is the same: offload only when
the result is exactly InnoDB's.

**Keep this table current**: every step that adds or removes coverage
updates it, with the step and its test list. Status: **done**, **partial**
(what is missing in the notes), **missing**, **n/a** (not part of MySQL, or
not a read). Last update: 2027-01-01 (history views, DWL#17 17d-2 and 17d-3; 2026-12-27 ungrouped columns beside aggregates
without GROUP BY; 2026-12-26 `duckdb_offload_ungrouped_columns`;
rows checked against DWL#9 as merged on 2026-12-11 on 2026-12-17; earlier
entries carry their own dates).

### Query structure

| Feature | Status | Notes / tests |
|---|---|---|
| SELECT, FROM, WHERE, GROUP BY, HAVING, ORDER BY, LIMIT / OFFSET | done | 6a, 6b |
| DISTINCT, COUNT(DISTINCT) | done | SELECT DISTINCT on non-binary and PAD binary strings: `DISTINCT ON` the collation keys, also after GROUP BY and aggregates (DWL#9 2c, 2026-12-04, MTR `offload_distinct_ci`); DATE_FORMAT results as they are (2026-11-24) |
| Inner, CROSS, LEFT, RIGHT joins | done | 6c-1 |
| FULL OUTER JOIN | n/a | not in MySQL |
| NATURAL / USING joins | done | resolved by MySQL into equalities |
| LATERAL derived tables | missing | |
| Derived tables, views, non-recursive CTEs | done | 6c-1 |
| History views (live and archived rows of a history table under LIVE, next to the table) | done | `duckdb_history() = 1` marker in the view (in a query `duckdb_history(t.col) = 1`, refused when an equality links the column to another table), `duckdb_history_view()` creates the view; guard forces DuckDB, writes refused; statements reading archived rows run without semi-joins (DWL#17 17d-2, 2027-01-01, MTR `history_view`, `history_view_rpl`, `history_duplicate_key`); the view's column `archived_at` (`CAST(duckdb_archived_at() AS DATETIME(6))`) is `__archived_at` in the session time zone, NULL for live rows (17d-3, 2027-01-01) |
| Recursive CTEs | missing | |
| EXISTS / IN / NOT EXISTS inside OR | done | 2026-11-26: printed in place as [NOT] EXISTS when each outer row matches at most one row of MySQL's DISTINCT derived table (`offload_char_or`) |
| UNION / INTERSECT / EXCEPT, DISTINCT and ALL, nested | done | on `_ci` / PAD SPACE strings the rows compare on the collation keys, the operands combined left to right (UNION ALL + DISTINCT ON; EXISTS / NOT EXISTS with IS NOT DISTINCT FROM; row_number against the right count for the ALL forms) (DWL#9 2c, 2026-12-04); a YEAR result column zero-filled as MySQL (DWL#9 7a, 2026-12-09) |
| Subqueries: scalar, IN, NOT IN, EXISTS, NOT EXISTS, ANY / ALL, correlated | partial | 6c-3. Still refused: an IN subquery whose two sides have different collations (same collation, `_bin` or `_ci`, offloaded since DWL#9 item 2, 2026-12-01), a correlated scalar subquery without an aggregate. Equalities propagated between EXISTS and NOT EXISTS nests (TPC-H Q21): done 2026-11-23; NOT EXISTS / NOT IN sent as NOT EXISTS (DuckDB anti join) instead of MySQL's DISTINCT derived table, and the join key MySQL anchors on an EXISTS table kept outside it (2026-11-24, Q21 at SF100, MTR `offload_exists_pair` checks the plan); correlated scalar, ALL and ANY subqueries (planned by MySQL as grouped derived tables) printed as LATERAL with the correlation (2026-11-25, Q17 / Q2 / Q20, MTR `offload_lateral`) |
| Row value constructors `(a, b) IN (...)`, `(a, b) = (...)` | missing | |
| Prepared statement parameters (`?`), stored program variables and parameters, user variables (`@x`) | done | their value as a constant at every execution (2026-11-23, T1, MTR `offload_params`); `@x := ...` in the statement refused |
| GROUP BY ROLLUP, CUBE, GROUPING SETS, GROUPING() | done | WITH ROLLUP / ROLLUP() and GROUPING() done, MySQL's order reproduced (DWL#9 item 5, 2026-12-08; an ENUM key over a join whose rows MySQL copies refused unless ORDER BY names it: its order depends on the plan); CUBE and GROUPING SETS (MySQL 9.7 runs them only in a secondary engine) since 5b (2026-12-11), compared with their UNION ALL definition on InnoDB |
| Window functions (ROW_NUMBER, RANK, DENSE_RANK, NTILE, LAG, LEAD, FIRST_VALUE, aggregates OVER, frames) | done (DWL#9 item 1, 2026-12-05) | ranking functions done (ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE; PARTITION BY / ORDER BY on the collation keys, MySQL's NULL placement, ENUM by index, named windows, after GROUP BY, in ORDER BY) (DWL#9 1a, 2026-12-04); COUNT / SUM / AVG (exact) / MIN / MAX over a window with ROWS / RANGE frames, also over a GROUP BY result (`SUM(SUM(x)) OVER`) (1b, 2026-12-04); LEAD / LAG with MySQL's typing of the default, FIRST / LAST / NTH_VALUE, RANGE with an INTERVAL of one unit, windows over derived tables' columns (1c, 2026-12-05). INTERVAL of two units since 3b (2026-12-06). Window arguments that are expressions over a join, and a window function used twice in one expression (columns of MySQL's temporary tables traced to their expressions) since 7c (2026-12-10). Refused: a default printed as the text of a DOUBLE or fractional seconds, JSON_ARRAYAGG / JSON_OBJECTAGG over a window (item 11) |
| TABLESAMPLE | missing | |
| VALUES / TABLE statements, JSON_TABLE | missing | |
| A column dependent on the GROUP BY columns, without aggregate (`GROUP BY w_id` showing `w_ytd`) | done | `any_value()` under `ONLY_FULL_GROUP_BY` (MySQL proved one value per group); `_ci` / PAD SPACE strings by the grouped string rule; without the mode refused `ungrouped_column` (DWL#9 item 13, 2026-12-02, MTR `offload_group_dependent`), or offloaded with `duckdb_offload_ungrouped_columns = ANY_VALUE` (2026-12-26, Marco: a WooCommerce report): the row with the smallest primary key of the column's table, `arg_min_null()` for the value and its weight, a column of a derived table `first()` (NULL included); queries with aggregates and no GROUP BY (one group) follow the same rules since 2026-12-27 (bug: such a column reached DuckDB's binder) (MTR `offload_ungrouped`); a history table read with its archived rows (FULL, history view) has no unique key: the dependent column is refused `history_key_not_unique`, and every choice by key breaks ties on `__archived_at` (bug fix 2027-01-01, MTR `history_duplicate_key`) |
| A grouped string shown in a join | done | `duckdb_grouped_spelling = ANY` (default since 2026-12-02): any spelling of the group (`any_value`), MIN / MAX in a join likewise (MTR `offload_grouped_spelling`); exact in both modes: the table's primary key in GROUP BY, CHAR under a binary collation (2026-11-17); STRICT: each result group is checked in the query to hold one stored value, the statement runs first and an ambiguous group is a refusal (2026-11-22, MTR `offload_join_distinct`) |
| GROUP BY a string expression | done | under PAD SPACE (binary or `utf8mb4_bin`, latin1 / ascii binary): grouped on rtrim(), shown value checked per group (2026-11-22, TPC-H Q22, MTR `offload_group_expr`); under `_ci` / weight collations grouped on `mysql_weight()`, MySQL's weight computed in DuckDB (DWL#9 2b, 2026-12-01, MTR `offload_string_expr_ci`); the value shown: any spelling of the group (`duckdb_grouped_spelling = ANY`, default) or checked per group (STRICT) |

### Predicates

| Feature | Status | Notes / tests |
|---|---|---|
| =, <>, <, <=, >, >= ; BETWEEN ; IN (list) ; IS [NOT] NULL ; AND, OR, NOT | done | every collation through weight columns (step A) |
| IS [NOT] TRUE / FALSE / UNKNOWN | done | |
| NULL-safe equality `<=>` (IS NOT DISTINCT FROM) | missing | |
| LIKE, ESCAPE | yes | every binary collation, PAD or not (2026-11-17), MySQL's default escape `\`; every other collation through `mysql_like()`, MySQL's wildcmp run in DuckDB (DWL#9 2a, 2026-12-01); more than 256 `%` refused |
| REGEXP / RLIKE (SIMILAR TO is not in MySQL) | missing | |
| String compared with a number | missing | MySQL converts to DOUBLE |

### Expressions and functions

| Feature | Status | Notes / tests |
|---|---|---|
| + - * on signed numbers, exact DECIMAL division, DIV, MOD, unary minus | done | 6b, B (exact division) |
| Unsigned arithmetic | done | + and * that cannot overflow; subtraction checked in DuckDB, out of range to InnoDB (FULL: error 1690) (DWL#9 7a, 2026-12-09) |
| DECIMAL results declared above 38 digits | done | 2026-11-17: computed as DECIMAL(38, scale), run first; `duckdb_decimal_overflow` FALLBACK / ROUND / ERROR (TPC-H Q11) |
| CASE, IF, IFNULL, COALESCE, NULLIF | done | simple CASE on an ENUM / SET column (text under the collation, or the index with integer WHEN values) since DWL#9 7b (2026-12-09); mixed WHEN types and an ENUM / SET result refused |
| CAST / CONVERT | partial | 2026-11-24 (T3): from integers, DECIMAL, DATE, DATETIME to SIGNED, UNSIGNED, DECIMAL(M,D), DOUBLE / FLOAT, CHAR[(N)], DATETIME(n), DATE; rounding half away from zero as MySQL. TIMESTAMP sources since 2026-11-26 (row "Functions on TIMESTAMP columns"). Refused: string, DOUBLE, TIME sources; casts MySQL clips with a warning (integer part that may not fit); BIGINT UNSIGNED to SIGNED; fewer fractional digits; DATETIME(n>0) to CHAR; BINARY, TIME, YEAR, JSON targets; CONVERT ... USING. YEAR sources (a column, YEAR()) since DWL#9 7a (2026-12-09): a number, as text a column zero-filled. MTR `offload_cast`, `offload_year` |
| Numeric functions | partial | ABS, ROUND (of DOUBLE since 2026-12-11, MySQL's my_double_round()), FLOOR, CEIL, SIGN, TRUNCATE (exact), SQRT, LN, LOG, LOG2, LOG10, GREATEST / LEAST of numbers (2026-11-17 review, DWL-06); refused: EXP, POW (overflow errors), RAND |
| String functions | partial | CHAR_LENGTH, LENGTH (UTF-8 charsets), SUBSTRING, LEFT, RIGHT, CONCAT, CONCAT_WS, TRIM (spaces / one character), REPLACE, REVERSE, LPAD, RPAD, INSTR, LOCATE, POSITION (binary collations 2026-11-17; every collation and LOCATE's start position through `mysql_locate()`, MySQL's strstr in DuckDB, DWL#9 2d, 2026-12-04); `x COLLATE c` (the text of x, the collation c for what compares it, DWL#9 2026-12-04); refused: UPPER, LOWER (case mapping differs), ASCII; not reviewed: REGEXP, SOUNDEX, FORMAT, ... |
| Date parts: YEAR, MONTH, DAYOFMONTH, DAYOFYEAR, QUARTER, DAYOFWEEK, WEEKDAY, HOUR, MINUTE, SECOND, DATE of DATE / DATETIME | done | 6b |
| EXTRACT(unit FROM ...) | done | 2026-11-17, every unit but WEEK (default_week_format) |
| Date arithmetic on columns | partial | `d +/- INTERVAL n unit`, DATE_ADD / SUB, ADDDATE / SUBDATE, DATEDIFF, TO_DAYS, LAST_DAY, DAYNAME / MONTHNAME (en_US) (2026-11-17); TIMESTAMPDIFF with MySQL's calendar rule, and MySQL's warnings raised from DuckDB (DATE_ADD overflow 1441) (DWL#9 3a, 2026-12-05); constant intervals of any unit (two-unit, non-integer) through MySQL's get_interval_value(), also in window frames (3b, 2026-12-06); STR_TO_DATE (3c, 2026-12-07) |
| NOW() / CURRENT_TIMESTAMP, CURDATE() / CURRENT_DATE, CURTIME(), UTC_TIMESTAMP / UTC_DATE / UTC_TIME, UNIX_TIMESTAMP() | done | 2026-11-24 (T3): the value MySQL fixed at the start of the statement, sent as a typed literal (so `SET TIMESTAMP` and the session time zone apply); a DATE column compared with NOW() compares as DATETIME as in MySQL; SYSDATE() refused (it changes during the statement); MTR `offload_now` |
| DATE_FORMAT | partial | 2026-11-24 (T3): built code by code from DuckDB date parts (English names, `lc_time_names = en_US`); week codes `%U %u %V %v %X %x` refused; DATE, DATETIME and TIMESTAMP arguments (TIMESTAMP since 2026-11-26, row "Functions on TIMESTAMP columns"). GROUP BY and DISTINCT on any translated format, ORDER BY on fixed-width numeric formats (`%Y-%m-%d`), on the text directly: one format gives one spelling of each value, so the collation compares them as their bytes. Comparisons with constants still refused (collation). MTR `offload_date_format` |
| STR_TO_DATE | done | MySQL's parser run in DuckDB (port of extract_date_time()), every format code, MySQL's warnings; zero dates (sql_mode without NO_ZERO_DATE / NO_ZERO_IN_DATE) refused (DWL#9 3c, 2026-12-07) |
| Functions on TIMESTAMP columns (session time zone) | done | 2026-11-26: date functions, DATE_FORMAT, date arithmetic and CAST on a TIMESTAMP column, in the session time zone when it is UTC, a fixed offset (`'+05:30'`) or SYSTEM with a UTC system zone; zones with daylight saving since DWL#9 item 4 (2026-12-10) through MySQL's own conversion run in DuckDB (`mysql_local_time()`). MTR `offload_timestamp_fn`, `offload_time_zone` |
| Bit operators (& | ^ ~ << >>) | missing | |
| JSON functions | missing | |

### Aggregates

| Feature | Status | Notes / tests |
|---|---|---|
| COUNT, SUM, AVG, MIN, MAX, with DISTINCT | done | exact SUM and AVG (6a, B); SUM / AVG of FLOAT and DOUBLE: the last digits can differ (DuckDB's parallel order); allowed by default, `duckdb_offload_float_aggregates = REFUSE` sends them to InnoDB (2026-11-18) |
| STDDEV, VARIANCE (POP / SAMP) | done | DOUBLE in both engines, under `duckdb_offload_float_aggregates` like SUM / AVG of DOUBLE; grouped and over a window (DWL#9 6a, 2026-12-07) |
| BIT_AND, BIT_OR, BIT_XOR | done | 64 bits as MySQL (two's complement, DECIMAL rounded, empty group all bits / 0), grouped and over a window; DOUBLE and string arguments refused (DWL#9 6a, 2026-12-07) |
| GROUP_CONCAT (LISTAGG), JSON_ARRAYAGG / JSON_OBJECTAGG | partial | GROUP_CONCAT done (DISTINCT and ORDER BY by collation, separator, cut at group_concat_max_len with warning 1260; DISTINCT with ORDER BY on other expressions refused) (DWL#9 6b, 2026-12-07); self-joins reading both copies since 7c (2026-12-10); JSON_ARRAYAGG / JSON_OBJECTAGG with item 11 |
| FILTER (WHERE ...) on aggregates, ordered-set aggregates | n/a | not in MySQL |

### Data types

| Feature | Status | Notes / tests |
|---|---|---|
| Integers (signed / unsigned), DECIMAL up to 38 digits, FLOAT, DOUBLE | done | |
| CHAR, VARCHAR, TEXT, BINARY, VARBINARY, BLOB, every character set and collation | done | weights for non-binary collations |
| DATE, DATETIME, TIMESTAMP, YEAR, TIME | done | YEAR, TIME 2026-11-16 |
| BIT, ENUM, SET | done | 2026-11-16 |
| DECIMAL above 38 digits | missing | table not loadable |
| JSON, spatial | partial | loadable (2026-11-23): selecting, IS NULL, COUNT; JSON / spatial functions and comparisons refused (MTR `json_geometry`) |
| VECTOR | missing | table not loadable |

### Tables and consistency

| Feature | Status | Notes / tests |
|---|---|---|
| Tables with a primary key | done | |
| Tables without a primary key | missing | |
| Tables with foreign keys | done | 2026-11-17, also cascading keys (binlogged with `innodb_native_foreign_keys = OFF`, the default); with ON a cascading child is refused |
| Partitioned tables | done | DROP / TRUNCATE PARTITION as archiving when tagged: done (DWL#17 17a, 2026-12-31) |
| Read your own writes | done | `duckdb_offload_wait_applied` |
| Queries in multi-statement transactions (BEGIN, autocommit = 0) | n/a | MySQL never uses a secondary engine there (InnoDB answers) |
| Isolation | done | each offloaded statement reads the last applied state, which includes every commit of the session |

## Status and plan

The status of every step is in `worklog-index.md`, the order of the work in
`ROADMAP.md`. The plan as written up to the POC (phased plan, next steps,
the TODO list of 2026-11-18, the first production-readiness checklist and
the SQL gaps by priority) is kept as it was in Appendix C, for the record;
its status columns are as last written and are superseded by the
worklogs.

### Production readiness (2026-12-26)

What is needed besides SQL coverage before customers use the feature. An
untranslated query still gives InnoDB's result (slower); the items below
can lose data, disk or availability. Each has its worklog; the status
here is a summary of `worklog-index.md`, which wins.

| Item | Worklog | Status |
|---|---|---|
| SQL coverage | DWL#9 | Beta items done, merged 2026-12-11; GA items open (SQL coverage tracker) |
| Crash safety and consistency check | DWL#10 | done, merged 2026-12-13 (`crash_*` tests, `duckdb_check_copy()`, `crash_loop.sh`); hours of the crash loop on a release build still to run |
| Apply throughput and refresh after DDL | DWL#11 | done, merged 2026-12-17 (committer thread, growing batches, refresh worker, DDL in place, lag per table); lag targets left to the beta users' workloads |
| Resource governance | DWL#12 | done 2026-12-21 (merged into `duckdb-beta`): design 2026-12-17; lanes for short and heavy queries done 2026-12-18; out of memory (queries refused with a reason, applier retries) done 2026-12-19; memory gate measured and parked (DWL#26); `duckdb_checkpoint_threshold` (default 256 MiB, measured) and `duckdb_wal_bytes` done 2026-12-19, a checkpoint thread measured and parked (DWL#26); batch byte cap `duckdb_apply_batch_max_bytes` (default 1 GiB, measured) and the retry of large transactions out of memory done 2026-12-20; CPUs available from the CPU affinity and the cgroup CPU quota done 2026-12-20; full suite 91 of 91 and library check (DuckDB v2.0.1, the latest) 2026-12-21 |
| Storage space | DWL#13 | in progress (Beta): test A (2026-12-22 to 12-25, 3 days of updates and plain deletes) kept the file at the same size, blocks reused, 40.5% of it free at the end; test B (2026-12-27): unload and reload reuse free blocks (`perf/results-2026-12-25-dwl13-space.txt`); tests C-E (history, compaction) next |
| Backup, restore, provisioning; Parquet import and export | DWL#14 | Beta steps done, merged into `duckdb-beta` 2026-12-26 (130cfeb7d33): quiesced and online backup with XtraBackup, point-in-time recovery, CLONE procedure, restore of one table's history, export, history import, live import; 14e waits for the XtraBackup team, 14h (mydumper) on hold, manual test 53 step 15 (sysbench) not run; `gtid_set` in the export manifest done 2026-12-26 (branch `duckdb-beta-dwl14X`): a server provisioned from an export replicates with `SOURCE_AUTO_POSITION = 1` (MTR `export`, `export_gtid_debug`, hand test 58g) |
| CI and quality gates | DWL#15 | planned (GA; moved from Beta 2026-12-24) |
| Target release | DWL#16 | in progress: upstream MySQL 9.7.4 built and tested, SET_VAR difference handled (2026-12-27); 9.7 is the target, the 8.4 port is the last step of GA (decided 2026-12-28) |
| History retention completion | DWL#17 | done 2027-01-02, merge into `duckdb-beta` left: tagged TRUNCATE / DROP / TRUNCATE PARTITION archive, durability enforced, erasure procedure and `duckdb_history_redact`, history views; row versions and AS OF parked (DWL#26) |
| Table and type coverage | DWL#18 | planned (GA) |
| Security, encryption | DWL#19 | planned (GA) |
| Observability completion | DWL#20 | planned (GA); lag per table and the time split already done in DWL#11 |
| Packaging | DWL#21 | planned (GA) |
| Upgrade policy | DWL#22 | planned (GA) |
| Operations guide | DWL#23 | planned (GA) |
| Data layout and indexes | DWL#24 | measured 2026-12-05, indexes deferred |
| Vector search | DWL#25 | proposal |
| Future optimizations (parked) | DWL#26 | collection: memory gate on the heavy lane, parallel apply, indexes in the copy, checkpoint thread, LOAD DATA for the live import |
| Performance proof | DWL#6 | done: HammerDB TPROC-H at scale factor 100, 1-16 VUsers, against AliSQL and MariaDB (2026-11-26/28; `.github/README.md`, Performance) |

## Risks

- The secondary engine API, the external executor hook and the LEX methods used by the guard have no open-source production user in upstream MySQL and may change between releases without notice. Not changing core code means we depend on these internal interfaces from the plugin.
- Silent wrong results from semantic gaps, mainly collations, are worse than slow results. Rejection must be the default. Mitigated: weight columns, the exactness rule for every translated construct, OFF / FORCED comparison of every test query (no wrong result found in the TPC-H check, 2026-11-17).
- A DuckDB fault or memory blowup inside mysqld affects the whole server, not only analytical sessions.
- Change propagation under heavy write load may not keep up. Since DWL#11 the limit of a catch-up is the DuckDB commit, mostly its checkpoints, not reading (measured with sysbench-tpcc on thebeast, 2026-12-16); since DWL#12 step 5 (2026-12-19) the checkpoint threshold is 256 MiB instead of DuckDB's 16 MiB: commit time per transaction nearly halved; a checkpoint still pauses the applier for seconds. Updates and deletes are in place since 2026-11-25 (native storage); DuckDB reuses freed space at checkpoints but the file does not shrink (DWL#13).
- A rebuild after DDL reloads the whole table on the refresh worker: the other tables go on (DWL#11 11c-2), but the table itself runs its queries on InnoDB until it is done, minutes on a large table. Column changes in place avoid it for the common cases (11d).
- The applier holds up to two batches in memory (one filling, one committing), about 2 GB at the batch sizes measured under a large backlog, outside `duckdb_memory_limit`; since DWL#12 step 6 (2026-12-20) `duckdb_apply_batch_max_bytes` (default 1 GiB) bounds each batch.
- Benchmarks and tools that run with `autocommit=0` (HammerDB does for MySQL) get no offload: MySQL never uses a secondary engine inside a multi-statement transaction.
- Binlog dependency: propagation needs binlog with ROW format, FULL image and GTIDs; binlog files purged before the applier reads them leave a gap.
- History loss: a lake directory lost without backup, or an accidental SECONDARY_UNLOAD, destroys archived data permanently.
- Compliance: an erasure request executed in a purge-tagged transaction keeps personal data in DuckDB.
- DuckDB v2.0.1 (pinned 2026-12-13; v2.0.0, 2026-10-21, before). DuckLake was removed on 2026-12-17 (it only migrated earlier lakes), and CRoaring with it (only DuckLake used it).
- Plugin size (about 1.5 GB with debug info) and duplicated libraries: ICU is bundled by both the server (ICU 77) and DuckDB's icu extension; hidden visibility must keep them apart (to test).

## Open questions

Decided during development (kept for the record):

- Write-and-read statements under FULL scope: rejected by the guard, including every UPDATE / DELETE / TRUNCATE of a history table (2026-11-16).
- `__archived_at` is visible in the lake (readable offline); through MySQL, the table shows only its own columns, and a history view shows the archived time as its column `archived_at`, in the session time zone (DWL#17 17d-3, 2027-01-01).
- The separate history name (`orders_history`): a history view with the `duckdb_history()` marker, created by `duckdb_history_view()`; its definer needs DUCKDB_HISTORY_READER (Marco, 2027-01-01, DWL#17 17d-2).
- After `duckdb_enable=FALSE` and back, the applier resumes from the applied position; after a binary log gap, `duckdb_apply_gap_action` decides.
- Batch defaults: 1000 transactions, 100,000 rows, 1000 ms, scaled up to 16 times while behind (DWL#11 11b); `duckdb_apply_workers` closed as not needed (11e, 2026-12-16).
- Tables with foreign keys: allowed when cascades are binlogged (`innodb_native_foreign_keys=OFF`, 2026-11-17).
- A grouped string value shown in a join without the table's primary key: CHAR under binary collations is exact (2026-11-17); VARCHAR and non-binary collations are checked per group in the query, which runs first; an ambiguous group is a refusal (2026-11-22).
- DECIMAL results declared above 38 digits (2026-11-17): computed as DECIMAL(38, scale); statements that could overflow run first; `duckdb_decimal_overflow` = FALLBACK (default, InnoDB answers), ROUND (fewer decimals with a warning), ERROR.

Open:

- Which release we target in the end: decided 2026-12-28, 9.7 (Percona Server and upstream MySQL); the 8.4 port is the last step of GA (DWL#16 16c: the interfaces are there, the query generator and the temporal conversion need a compatibility layer, 8.4 has no SQL-layer foreign keys).
- How to handle tables without a primary key (excluded for now).
- DuckDB database encryption of the lake file (WAL, spill files, key rotation) and the crypto library before implementing encryption.
- Packaging: separate package or part of the server packages (everything in one tarball either way).

## Appendix A: How AliSQL solved the storage engine problems

AliSQL integrates DuckDB as a storage engine (ENGINE=DUCKDB) with data stored only in DuckDB. They did not solve the problems inside a loadable plugin: they changed the MySQL SQL layer and maintain a downstream DuckDB fork.

- Row-at-a-time execution: reads bypass the handler. After MySQL parses, checks privileges, opens tables, acquires MDL and resolves types, a statement that references only DuckDB tables is sent whole to DuckDB, re-expressed from the parse tree when needed, with session settings (schema, time zone, collation, sql_mode) synchronized and results converted using MySQL type metadata. Mixed DuckDB and InnoDB statements are rejected, except one-way ingestion into DuckDB. Writes use whole-statement execution for single-table UPDATE and DELETE, and an appender or a private delta table, collapsed per logical key before commit, for row writes.
- Two-phase commit: XA is rejected. An internal DuckDB table stores the confirmed binlog position in the same DuckDB transaction as the data, and DuckDB commits first. On recovery, the binlog is truncated back to the position DuckDB confirmed, and other engines follow standard recovery. The cost is a custom binlog commit path coupled to ordinary binlog code.
- Data dictionary and DDL: the MySQL dictionary stays authoritative. The SQL layer selects a logical primary key, drops secondary indexes, foreign keys and CHECK constraints with warnings, and uses native DuckDB ALTER for simple changes or MySQL COPY ALTER otherwise. The logical primary key has no physical uniqueness in DuckDB.

## Appendix B: Verified standalone build commands

(Kept as verified in November 2026: DuckLake and CRoaring were removed from the build on 2026-12-17, so their lines below no longer apply.)

These are the commands of the verification run (scripts in /opt/duckdb_tmp: `build.sh`, `extension_config.cmake`, `smoke/`). Inside the MySQL build the same options are passed by the ExternalProjects, with the MySQL compiler, C++ standard (23), build type and sanitizer settings instead of the fixed values below, and `<bld>`, `<inst>` under `${CMAKE_BINARY_DIR}/extra/duckdb`.

Add the submodules:

```bash
git submodule add https://github.com/duckdb/duckdb.git          extra/duckdb/duckdb
git -C extra/duckdb/duckdb   checkout v2.0.0   # v2.0.1 since 2026-12-13
git submodule add https://github.com/duckdb/ducklake.git        extra/duckdb/ducklake
git -C extra/duckdb/ducklake checkout 55cc50cf080fa5d04e76099620b84b330d4a2ba1
git submodule add https://github.com/RoaringBitmap/CRoaring.git extra/duckdb/croaring
git -C extra/duckdb/croaring checkout v5.5.5   # v5.6.1 since 2026-12-13
git config -f .gitmodules submodule.extra/duckdb/duckdb.shallow true
```

CRoaring:

```bash
cmake -S extra/duckdb/croaring -B <bld>/croaring -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_SHARED_LIBS=OFF \
  -DENABLE_ROARING_TESTS=OFF -DROARING_USE_CPM=OFF \
  -DCMAKE_INSTALL_PREFIX=<inst>/croaring
cmake --build <bld>/croaring && cmake --install <bld>/croaring
```

DuckDB with extensions and DuckLake:

```bash
cmake -S extra/duckdb/duckdb -B <bld>/duckdb -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
  -DCMAKE_CXX_STANDARD=20 -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF -DENABLE_UNITTEST_CPP_TESTS=OFF -DBUILD_BENCHMARKS=OFF \
  -DENABLE_SANITIZER=OFF -DENABLE_UBSAN=OFF \
  -DENABLE_JEMALLOC=OFF \
  -DENABLE_EXTENSION_LOAD=OFF -DENABLE_BUILTIN_HTTPLIB=OFF \
  -DOVERRIDE_GIT_DESCRIBE=v2.0.0 \
  -DDUCKDB_EXTENSION_CONFIGS=extra/duckdb/extension_config.cmake \
  -DDUCKLAKE_SOURCE_DIR=extra/duckdb/ducklake \
  -DCMAKE_PREFIX_PATH=<inst>/croaring \
  -DCMAKE_INSTALL_PREFIX=<inst>/duckdb
cmake --build <bld>/duckdb && cmake --install <bld>/duckdb
```

Note: the verification run did not yet pass `OVERRIDE_GIT_DESCRIBE`, and the smoke test reported `v2.0.0-dev1`; the option is added to fix the version string.

Extension config (`extra/duckdb/extension_config.cmake`):

```cmake
duckdb_extension_load(core_functions)
duckdb_extension_load(parquet)
duckdb_extension_load(json)
duckdb_extension_load(icu)
duckdb_extension_load(ducklake SOURCE_DIR ${DUCKLAKE_SOURCE_DIR})
duckdb_extension_statically_link(core_functions parquet json icu ducklake)

set(PS_DUCKDB_CXX_STANDARD 20 CACHE STRING "C++ standard forced on all DuckDB components")

function(ps_duckdb_force_std dir)
  get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(t IN LISTS targets)
    get_target_property(type ${t} TYPE)
    if(type STREQUAL "INTERFACE_LIBRARY" OR type STREQUAL "UTILITY")
      continue()
    endif()
    set_target_properties(${t} PROPERTIES CXX_STANDARD ${PS_DUCKDB_CXX_STANDARD}
                                          CXX_STANDARD_REQUIRED ON)
    get_target_property(opts ${t} COMPILE_OPTIONS)
    if(opts)
      list(FILTER opts EXCLUDE REGEX "^-std=(c|gnu)\\+\\+[0-9]+$")
      set_target_properties(${t} PROPERTIES COMPILE_OPTIONS "${opts}")
    endif()
  endforeach()
  get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(sd IN LISTS subdirs)
    ps_duckdb_force_std("${sd}")
  endforeach()
endfunction()

function(ps_duckdb_force_std_all)
  ps_duckdb_force_std("${CMAKE_SOURCE_DIR}")
  if(TARGET clangd_cache)
    set_target_properties(clangd_cache PROPERTIES EXCLUDE_FROM_ALL ON)
  endif()
endfunction()

cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL ps_duckdb_force_std_all)
```

Smoke test results (C++20 program, C API only, static link): the five extensions registered and loaded with autoload off; ATTACH of `ducklake:<dir>/catalog.ducklake` with a local DATA_PATH (the directory must exist); 100,000 rows appended through the Appender into `lake.test.orders`; 50,000 rows archived with `UPDATE ... SET __archived_at = now()`; LIVE returned 50,000 rows, FULL returned 100,000 with 50,000 archived; on disk one `catalog.ducklake` and Parquet data and delete files under `data/test/orders/`.

## Appendix C: The plan up to the POC (kept as written)

Moved here from the body on 2026-12-17 (v0.6), unchanged: its statuses are as last written. Current status: `worklog-index.md`, `ROADMAP.md`, and "Status and plan" above.

### Phased plan

Status on 2026-11-17. Done items keep their phase for the record; the
open items are in the proposed working order (each step: design note for
Marco's review, implementation, MTR test, throwaway instance, then Marco's
reference instance; the SQL coverage tracker is updated).

| Phase | Scope | Status | Exit criterion |
|---|---|---|---|
| 1. POC | See POC scope | **done** (2026-11-15) | Features work end to end in MTR; measured speedup versus InnoDB: met (54x-584x) |
| 2. Correctness | Type mapping, collation weight columns, function allow list, rejection and fallback, MTR result comparison, Clang build | **mostly done**: weights, every type but VECTOR and DECIMAL above 38 digits (JSON and spatial loaded 2026-11-23), exact decimal division, rejection rules, MTR suite. Open: the translation items of phase 2b | Identical results with use_secondary_engine OFF and FORCED across the test suite: met for everything that is offloaded |
| 2b. Translation coverage and the TPC-H proof | See "Next steps" 1-3 | **in progress** (TPC-H check: 22 of 22 since 2026-11-23; HammerDB TPROC-H at scale factor 100 runs offloaded on the release build, 2026-11-24) | HammerDB TPROC-H runs with all 22 queries giving InnoDB's results, offloaded where translated; measured speedup at scale factor 1 and 10 |
| 3. Propagation hardening | Crash tests (DWL#10: crash points at every stage, `crash_*` MTR, kill -9 loop), binlog gap detection (done), catch-up after duckdb_enable=FALSE (done: the applier resumes from the applied position), space reuse under continuous changes (2026-11-25: native storage, no DuckLake compaction or snapshot expiry), incremental refresh after DDL, batch tuning, freshness policy (read your own writes done), apply lag metrics | partly done | Copy stays consistent through crash tests; measured apply lag under write load; disk space stable under continuous changes |
| 4. History retention complete | DROP PARTITION as archiving (tagged, done 2026-12-31), DUCKDB_HISTORY_READER privilege (done), DDL on history tables (done), confirmed SECONDARY_UNLOAD (done), backup integration, encryption | partly done | Purged rows remain queryable in FULL scope; LIVE results identical to InnoDB; backup and restore preserve history |
| 5. Production readiness (DWL#9 to DWL#23) | Target release (9.7 or 8.4), consistency check (DWL#10: `duckdb_check_copy()`), resource governance, backup, observability, packaging, CI, upgrade policy, wider translation by real usage (see "Production readiness" and "SQL gaps by priority" below) | not started | Agreed workload runs on a staging environment within lag and memory targets; crash and consistency tests pass; lake size stable under continuous changes |

#### Next steps (proposed order, 2026-11-17, for Marco's review)

1. **TPC-H enablers, small** (`tpch/README.md`): done 2026-11-17 (LIKE
   on binary collations, grouped CHAR values in joins, EXTRACT and the
   function review: DWL-06 "Function review against DuckDB"). TPC-H 19 of
   22.
2. **Grouped string values in joins, exact by a data check**: done
   2026-11-22 (since 2026-12-02 only with `duckdb_grouped_spelling =
   STRICT`; the default ANY shows any spelling of the group, decided by
   Marco: equal meaning, more queries served), as a check inside the query instead of the table check
   below: each group is verified to hold one stored value
   (`CASE WHEN count(DISTINCT col) > 1 THEN error(marker) ELSE
   any_value(col) END`), the statement runs first during optimization (as
   the DECIMAL path) and the marker is a refusal. Same snapshot as the
   result, no cache, and only the result's groups count. TPC-H Q16 / Q22
   to check again. Original plan (decided
   2026-11-17): before offloading a query that shows a grouped string of a
   PAD SPACE or non-binary collation in a join without the table's primary
   key, ask DuckDB whether the column has two different values that compare
   equal (`GROUP BY <weight or rtrim key> HAVING count(DISTINCT col) > 1
   LIMIT 1`); if none, every group is unambiguous and the query is exact;
   cache the answer per column until the applier next changes the table.
   VARCHAR and `_ci` columns with consistent data (TPC-H Q16, names stored
   in one case), and string expressions grouped under PAD SPACE (TPC-H
   Q22, `GROUP BY substr(...)`). About 1-2 days. An opt-in "any value" mode
   (`duckdb_grouped_value = EXACT | ANY`) stays a possible later option.
3. **TPC-H Q21**: done 2026-11-23 (22 of 22). Equalities propagated between EXISTS and NOT EXISTS
   nests. 2026-11-24: at SF100 it filled DuckDB's memory (a cross product
   ORDERS x LINEITEM and a DISTINCT derived table from MySQL's NOT EXISTS
   plan); fixed (DWL-06, "Q21 at SF100"). SUBSTR is done (review). Expected with 1-3: 22 of 22.
4. **HammerDB TPROC-H on the release build**, scale factor 1 then 10: build
   with HammerDB (`autocommit = 1` in its MySQL OLAP script, otherwise MySQL
   offloads nothing), load the copies, power run with InnoDB and with the
   plugin, identical results, timings in `perf/`.
5. **Target release decision: 9.7 or 8.4 LTS**, before more code depends
   on 9.7 interfaces. Decided 2026-12-28: 9.7 (Percona Server and MySQL),
   the 8.4 port as the last step of GA (DWL#16 16c). For 8.4, confirm the external executor hook,
   `HTON_SECONDARY_ENGINE_SUPPORTS_DDL`, the SQL-layer foreign keys (and
   that cascades are binlogged) and the secondary-only statement mechanism
   used by the guard.
6. **Production hardening, must-have** (phases 3 and 5; detail in
   "Production readiness" below): crash tests and a built-in consistency
   check, snapshot expiry and compaction (2026-11-25: obsolete with native
   storage; disk space under updates stays to check), apply lag under write load,
   resource governance, backup and restore, refresh after DDL that does not
   block the other tables.
7. **Translation by real usage** (phase 5; order in "SQL gaps by priority"
   below): first counters of refusal reasons, so a workload shows which
   gaps matter; then CAST / CONVERT, DATE_FORMAT and NOW() / CURRENT_DATE
   (done 2026-11-24, T3), functions on TIMESTAMP columns, window functions,
   GROUP_CONCAT, ROLLUP.
8. **Structural gaps**: tables without a primary key (needs a design: no
   row identity in the binary log; match on the full before-image or a
   hidden identity), JSON columns loaded as text (functions on them
   refused, the other columns offloaded): done 2026-11-23 (T4).
9. **History**: tagged DROP PARTITION as archiving (done 2026-12-31,
   DWL#17 17a: replay of the binary log per key, no partition bounds
   needed), backup integration (XtraBackup, DWL#14), encryption.
10. **General availability**: observability, packaging, security and
    compliance, upgrade policy, CI (detail below).

#### TODO from 2026-11-18: limits that stop a result set

Agreed 2026-11-18, before the next steps above: what makes a query fail or
never reach DuckDB (not only run slower). Order of work: T1 to T5, then the
leftovers. Each item: design note for Marco, implementation, MTR test,
coverage tracker updated.

**T0. No more `wait_applier()`: DDL waits for its refresh, with progress**
(agreed 2026-11-19)
- [x] After a DDL on a table with a copy, the session's **next statement**
      waits until the applier has refreshed the copy (`duckdb_guard`:
      the DDL is recorded at its end, the wait is at the next statement's
      pre-parse). The DDL itself cannot wait: it holds the table's metadata
      lock until the server sends its OK, and the refresh (internal
      SECONDARY_LOAD) needs that lock; the first version deadlocked there
      (found by MTR, 2026-11-20). `duckdb_ddl_wait_refresh` (ON default) and
      `duckdb_ddl_wait_refresh_timeout` (seconds, 0 = until done); KILL
      QUERY or the timeout stop only the wait (error log line). MTR
      `ddl_wait`.
- [x] Progress while waiting: SHOW PROCESSLIST state ("Waiting for DuckDB
      copy refresh of db.t: N of M rows (P%), S s"), Performance Schema
      stages `stage/duckdb/waiting for copy refresh`, `waiting for applier`,
      `copy load` with WORK_COMPLETED / WORK_ESTIMATED,
      error log progress at info level every 10 s for long loads, and a
      line when a wait ends or stops (a note would be cleared by the
      statement that waited).
- [x] `INFORMATION_SCHEMA.DUCKDB_TABLES`: STATE 'REFRESHING',
      REFRESH_ROWS_DONE, REFRESH_ROWS_TOTAL, applied position;
      APPLY_LAG_SECONDS and APPLIED_ROWS per copy (DWL#11 11f).
- [x] FULL scope queries wait without the `duckdb_offload_wait_timeout_ms`
      limit (KILL / max_execution_time stop them): no InnoDB answer exists.
- [x] `wait_applier()` removed from the tutorial (section 5.1 explains the
      automatic waits); HOWTO section 9 documents the DDL wait, its
      variables and where the progress shows (2026-11-23).

**T1. Prepared statements and variables** (check 1/2 day, then 1-2 days)
- [x] Checked 2026-11-23: a numeric `?` refused (`unsupported_item:20`;
      a date `?` was already folded into a literal by MySQL), stored program
      variables and parameters refused (`unsupported_item:21`), user
      variables refused (`unsupported_function:get_user_var`).
- [x] Translated 2026-11-23: their value printed as a constant at every
      EXECUTE / CALL (`value_literal()`: integers, exact DECIMAL up to 38
      digits, DOUBLE, strings in UTF-8 with the item's collation, NULL;
      temporal context as for literals), and accepted wherever the
      translator wants a constant (`is_constant()`: comparisons with weight
      columns, IN lists, LIKE patterns, LIMIT / OFFSET ...). Assigning a
      user variable in the statement (`@x := ...`) stays refused. MTR
      `offload_params`.

**T2. DuckDB errors during execution** (1 day or a redesign: to find out)
- [x] Found 2026-11-23: MySQL retries a statement on InnoDB after an error
      in the secondary engine (sql_parse.cc,
      `check_secondary_engine_statement`, not with FORCED), but not once
      execution started: `Sql_cmd_dml::execute_inner` marks it executed
      (`set_exec_completed`) before our executor runs.
- [x] Done 2026-11-23: the statement starts in DuckDB during optimization
      and its first chunk is fetched there (streaming): DuckDB runs the
      blocking parts of a plan (hash join builds, aggregates, sorts) before
      a first chunk, where out of memory or a full temporary disk happen.
      An error there is a refusal (`duckdb_execution: ...`): InnoDB answers
      with ON. KILL / timeout and a scalar subquery with several rows keep
      MySQL's error. The rest is streamed, never materialized. An error
      after the first chunk (rare) still reaches the client. MTR
      `offload_exec_errors` (debug injection point
      `duckdb_offload_fail_first_chunk`).

**T3. FULL scope survival** (a refusal under FULL is an error: InnoDB has no
archived rows)
- [ ] A stale history copy (DDL not followed, applier stopped): read it as
      of its last applied state with a warning instead of refusing.
- [x] Translate first what history reports use: CAST / CONVERT, NOW() /
      CURRENT_DATE, DATE_FORMAT, functions on TIMESTAMP columns.
      Done: the NOW() family (2026-11-24, MTR `offload_now`: NOW,
      CURRENT_TIMESTAMP(n), CURDATE, CURTIME, UTC_*, UNIX_TIMESTAMP(), as
      the statement's fixed value; SYSDATE refused); CAST / CONVERT from
      numbers and dates (2026-11-24, MTR `offload_cast`); DATE_FORMAT
      (2026-11-24, MTR `offload_date_format`); functions on TIMESTAMP
      columns (2026-11-26, MTR `offload_timestamp_fn`): the column shifted
      to the session time zone when it is UTC, a fixed offset, or SYSTEM
      with a UTC system zone; zones with daylight saving since DWL#9 item
      4 (2026-12-10, `mysql_local_time()`).
- [ ] Applier: XA transactions on loaded tables, `binlog_encryption=ON`.

**T4. Loadability** (a table that cannot be loaded has no offload and no
history)
- [x] JSON columns loaded (DuckDB JSON type, MySQL's text; binary JSON of
      the binary log turned into text by the server's code), spatial as
      BLOB; functions and comparisons refused (2026-11-23, MTR
      `json_geometry`). Still open: VECTOR (exact distance first),
      translating `->>` / `JSON_EXTRACT` with simple paths.
- [ ] Zero dates (`0000-00-00`): design note 2027-01-02 in DWL#18
      (requirement 5), agreed, not built yet: stored as `-infinity` (was: NULL plus a
      hidden flag).
- [ ] Tables without a primary key: design first (no row identity in the
      binary log).
- [ ] From MariaDB's DuckDB engine mapping (reviewed 2026-11-23, HOWTO
      "Data types and collations"): spatial columns as `BLOB` (WKB), spatial
      functions refused (done 2026-11-23); `DECIMAL(p > 38)` as `DECIMAL(38, s)` with a value
      check at load and in the applier (a value that does not fit: load
      refused / copy stale), not MariaDB's `DOUBLE` default (precision
      lost). Not taken: their collation mapping (`NOCASE`), TIME as DuckDB
      `TIME`, ENUM / SET as plain `VARCHAR`, BIT as `BLOB` (results would
      differ from InnoDB).
- [x] Generated columns: checked 2026-11-26. The copy holds the values InnoDB
      computed (the load reads them, the binary log row image carries them,
      virtual ones too); the engine now declares `HA_GENERATED_COLUMNS` and
      `HA_SUPPORTS_DEFAULT_EXPRESSION`, without which the server could not
      open the secondary table (every query failed with 3106). MTR
      `generated_columns`.

**T5. Concurrency** (with the HammerDB run, next step 4)
- [x] More concurrent offloaded statements than `duckdb_executor_threads`
      (2026-11-26): an offloaded query holds an executor thread while DuckDB
      computes its first rows; the default is now one per core
      (`duckdb_executor_threads = 0`), waits are counted
      (`duckdb_executor_queue_waits`, `duckdb_executor_queue_wait_us`), and
      the session shows `stage/duckdb/running query in DuckDB` while DuckDB
      runs it.
- [x] Cap on concurrent offloaded queries (2026-11-27): TPC-H at 16
      streams spilled 94 GB (none with the queries alone) because the
      memory-heavy queries (Q21, Q16, Q3) overlapped above
      `duckdb_memory_limit`. `duckdb_max_concurrent_queries` (default
      max(2, cores / 4)) admits that many; the others wait, visibly
      (processlist, stage `waiting for query slot`, status
      `duckdb_queries_running`, `duckdb_query_slot_waits`, `_wait_us`;
      since DWL#12 the stages `waiting to run in DuckDB (short lane)` /
      `(heavy lane)` and `duckdb_query_waits`, `_wait_us`).
      KILL QUERY / `max_execution_time` end the wait; a killed statement
      is made fatal so that with `use_secondary_engine = ON` the server
      does not retry it on InnoDB (the statement cleanup clears KILL QUERY
      before the retry check; same for a kill while DuckDB computes the
      first rows). `duckdb_tmp_path` moves spills to another disk; leftover
      spill files are removed at startup. `tpch_spill_check.sh` measures
      memory and spill per query, alone or with N streams. MTR
      `query_slots`.
- [x] Lanes (DWL#12, 2026-12-18): at 16 streams short queries (Q2, Q11,
      Q22) were 2-3x slower waiting behind heavy ones.
      `duckdb_short_queries_reserved` (default 1) of the running
      queries are kept for short ones; the lane comes from
      `duckdb_query_lane`, the average time of earlier runs of the same
      statement digest, the InnoDB plan cost (ON only: with FORCED and in
      FULL scope MySQL makes no InnoDB plan, and the plan it makes for
      DuckDB is costed as if the tables had no indexes), else heavy.
      Measured: `perf/results-2026-12-17-dwl12-cost-vs-time.txt`. MTR
      `query_lanes`.
- [x] Client character sets other than utf8mb4 (2026-11-26): latin1,
      utf8mb3, cp1251 and `character_set_results = NULL` get InnoDB's bytes
      (MySQL converts both on the way out). MTR `client_charsets`.

**T6. History maintenance** (added to the POC 2026-11-28)
- [x] Phase 1 (2026-11-28): `duckdb_history_delete` and `duckdb_history_count`
      in local mode, force and the `DIVERGED` state, the request log and
      `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`; the WHERE translated as
      the caller (MTR `history_request_local`).
- [x] Phase 2 (2026-11-29): `duckdb_history_update` with constant SET
      values stored exactly as a load stores them (MTR
      `history_request_update`).
- [x] Phase 3 (2026-11-29): undo, opt-in per table (`history_undo_days`,
      at most 1 day by default), row marks for deletes, the changed columns
      for updates, never live rows, end of the window by the applier, an
      undo-only attribute change without refresh (MTR
      `history_request_undo`; cost measured in DWL-08).
- [x] Phase 4 (2026-11-29): replicated mode (third argument), the
      request written to `__duckdb.history_requests` by a plugin session
      and applied by every server's applier at its binary log position,
      with the applied position in the same DuckDB transaction (MTR
      `history_request_replicated`, `history_request_rpl` with a source
      and a replica).

**Leftovers of the 2026-11-18 review**
- [x] B1: the DECIMAL first run materializes the whole result. Decided
      2026-11-27 (Marco): kept as is. The query runs once (the materialized
      result is the one sent); DuckDB keeps it in buffer-managed memory
      inside `duckdb_memory_limit` and spills to `tmp/` above it, so the
      costs are a later first row and temp-disk use on large non-aggregated
      results, never out of memory. Running first only grouped / LIMIT
      statements would send the others to InnoDB (much slower, an error
      under FULL).
- [x] D1 (2026-11-26, MTR `offload_edge_strings`: 8 collations, equality,
      ordering, grouping, distinct counts, MIN / MAX, joins; all identical to
      InnoDB): more edge data in the shared test tables (combining marks, emoji
      modifiers, 'ß', Turkish 'İ' / 'ı', trailing spaces vs tabs,
      `_ai_ci`-equal strings, 39-digit literals); a difference is a bug or a
      refusal, never a re-recorded result.
- [x] E1 (2026-11-27, pure refactor, code moved verbatim; generated DuckDB
      SQL of the 22 TPC-H queries and 41 other queries byte-identical before
      and after; unit tests and the MTR suite pass unchanged): `duckdb_offload.cc`
      (5036 lines) split into
      `duckdb_offload_internal.h` (namespace `duckdb_se::offload`: `Kind`,
      `SpecialColumn`, `StrMode`, the shared error constants, the helpers used
      by more than one file, class `Generator`),
      `duckdb_offload_literals.cc` (`is_constant`, `literal`, `typed_literal`,
      `value_literal`, `time_literal`),
      `duckdb_offload_strings.cc` (`StrMode` of a collation, PAD SPACE keys,
      `weight_expr`, `string_key`, `order_key`, `enum_index`,
      `grouped_value`, `blob_literal`),
      `duckdb_offload_functions.cc` (comparison operands, DECIMAL and
      unsigned arithmetic, DATE_FORMAT, session time zone and temporal
      arguments, `special_args`, `aggregate`, `function`, `cast`),
      `duckdb_offload_blocks.cc` (`expr`, `output_kind`, `table_ref`,
      `from_list`, semi / anti joins, `derived_marker`, `unique_match`,
      `lateral_keys`, `conjuncts`, `multi_eq`, `block_sql`, subqueries, set
      operations, `generate`) and `duckdb_offload.cc` (read-your-writes
      observer, `OffloadContext`, status counters, result conversion,
      `execute_offloaded`, the prepare / optimize hooks, the public API).
- [x] Document `autocommit=0` / `BEGIN` (MySQL never offloads there) in the
      HOWTO limits, with the HammerDB note.

#### Production readiness

What is needed besides SQL coverage before the feature can be used by
customers. An untranslated query still gives InnoDB's result (slower); the
items below are the ones that can lose data, disk or availability.

Each item has its worklog since 2026-11-28 (worklog index): crash safety
and consistency check DWL#10, apply lag and refresh after DDL DWL#11,
resource governance DWL#12, disk space DWL#13, backup DWL#14, CI DWL#15,
target release DWL#16, history completion DWL#17, table and type coverage
DWL#18, security DWL#19, observability DWL#20, packaging DWL#21, upgrade
policy DWL#22, operations guide DWL#23.

Must-have before any customer use:

| Item | What | Why | Status |
|---|---|---|---|
| Crash safety | Kill mysqld at every applier stage (mid batch, mid DuckDB commit, during a refresh after DDL, during SECONDARY_LOAD); compare the copy with InnoDB row by row after restart | The copy must never silently diverge | missing (DWL#10) |
| Consistency check | An operator command (checksum per table or per range, InnoDB vs DuckDB, at the applied position) | Proof for operators and support; detects divergence after incidents | missing (DWL#10) |
| Disk space | Lake file size under continuous updates and after dropped copies (since 2026-11-25 native storage: DuckDB reuses freed space at checkpoints, the file does not shrink; DuckLake snapshot expiry and compaction no longer apply) | A lake that keeps growing is the risk most likely to hit a user within weeks | measuring (DWL#13): under updates and plain deletes the file stays the same size once the data is level (test A, 2026-12-25), 40.5% free at the end; an unload and a load reuse free blocks (test B, 2026-12-27); after a large history delete and compaction: tests C-E |
| Apply lag under write load | Sustained OLTP load (sysbench or HammerDB TPROC-C) next to the analytics; batch tuning; decide on the deferred parallel prepare workers | Freshness target and capacity planning | missing (DWL#11) |
| Resource governance | Memory and thread limit per offloaded query, a cap on concurrent offloaded queries, DuckDB out-of-memory becomes an error or an InnoDB fallback, never a crash | DuckDB runs inside mysqld: a runaway query affects OLTP | partial (`duckdb_memory_limit`, `duckdb_threads`, `duckdb_max_concurrent_queries` with lanes for short and heavy queries, out of memory: reason `out_of_memory` and InnoDB fallback, applier retries (MTR `query_out_of_memory`), `duckdb_tmp_path`, KILL, `max_execution_time`); per-query memory limit impossible in DuckDB; a memory gate was measured and parked (DWL#26) |
| Backup and restore | XtraBackup integration, or a documented procedure that keeps the lake, its applied position and the InnoDB backup consistent | For history tables the lake is the only copy of purged rows | partial: online backup with XtraBackup and the binary log segment, restore replayed to InnoDB's point (DWL#14 14a, 14b, MTR `backup_restore`, `backup_restore_debug`); CLONE with the same functions and the copy moved by hand (14d); point-in-time recovery with mysqlbinlog (14c); logical backup of history tables missing (14h, proposal to the mydumper maintainers) |
| Refresh after DDL | Incremental refresh (ALTER ADD / DROP COLUMN applied in place) or a refresh that does not stop the applier for other tables | Today DDL on a large table means minutes of lag for every table | missing (DWL#11) |
| Performance proof | HammerDB TPROC-H at scale factor 1 and 10 on the release build (next step 4) | The business case | done: HammerDB TPROC-H at scale factor 100, 1-16 VUsers, against AliSQL and MariaDB (2026-11-26/28; README, Performance) |

Needed for general availability:

| Item | What | Status |
|---|---|---|
| Observability | Apply lag per table, refusal reasons aggregated (not only the last), lake size | partial: lag in seconds and bytes, state code, memory and spill, offloaded query time (status variables), Performance Schema stages with progress, PMM / Grafana dashboard and custom queries (`monitoring/`, 2026-11-20) (DWL#20) |
| Packaging | One tarball; plugin size (about 1.5 GB with debug info, stripped release); ICU symbol clash between the server (ICU 77) and DuckDB's icu extension (hidden visibility, to test) | missing (DWL#21) |
| Security and compliance | Encryption (designed, keyring component), erasure requests against history copies (a purge keeps the personal data), privileges reviewed | designed (DWL#19, DWL#17) |
| Upgrade policy | DuckDB version upgrades and the storage format of the lake file (the one-time DuckLake migration existed from 2026-11-25 to 2026-12-17; since then an upgrade path through the tag `duckdb-ducklake-migration`) | missing (DWL#22) |
| CI | MTR suite in CI, Clang build, ASAN / UBSAN runs of the applier and the offload | missing (MTR suite exists, 99 tests; 54 unit tests; run by hand) (DWL#15, GA) |
| Documentation | Operations guide (sizing, monitoring, failure scenarios), beyond the reference manual and TUTORIAL | partial (DWL#23) |

#### SQL gaps by priority

From the SQL coverage tracker; "common" means the gap appears in typical
reporting and BI queries. Each one today sends the query to InnoDB.
The work on them is DWL#9, SQL coverage extension (2026-11-28).

| Priority | Gap | Why | Effort |
|---|---|---|---|
| Done | Grouped strings in joins, VARCHAR and non-binary collations | 2026-11-22: checked per group in the query | done |
| Done | Window functions | In most modern analytic queries | done 2026-12-04 / 05 (DWL#9 1a to 1c): ranking, aggregates over a window, LEAD / LAG, FIRST / LAST / NTH_VALUE, ROWS / RANGE frames with INTERVAL |
| Done / partial | CAST / CONVERT | 2026-11-24: numbers and dates; TIMESTAMP sources 2026-11-26; string and DOUBLE sources still refused | medium (MySQL conversion rules, truncation) |
| Done / partial | DATE_FORMAT, NOW() / CURRENT_DATE in expressions | 2026-11-24: done (week codes refused; TIMESTAMP arguments since 2026-11-26) | medium |
| High / partial | TIMESTAMPDIFF, STR_TO_DATE | Reports compute intervals and parse dates | done: TIMESTAMPDIFF 2026-12-05 (DWL#9 3a), intervals of any unit 2026-12-06 (3b), STR_TO_DATE 2026-12-07 (3c) |
| Done | Functions on TIMESTAMP columns | 2026-11-26: UTC and fixed-offset session zones; named zones and DST since 2026-12-10 (DWL#9 item 4) | medium (session time zone, as for constants) |
| Medium | LIKE and string functions on `_ci` / non-binary collations | Most schemas use `utf8mb4_0900_ai_ci` | in progress (DWL#9 item 2): LIKE and string expressions (comparisons, IN, GROUP BY, ORDER BY, MIN / MAX, simple CASE, IN subqueries) done 2026-12-01, DISTINCT and set operations, INSTR / LOCATE / POSITION done 2026-12-04: item 2 complete; UPPER / LOWER are item 10 |
| Done | ROLLUP / GROUPING SETS / GROUPING() | Report subtotals | ROLLUP and GROUPING() done 2026-12-08 (DWL#9 item 5); CUBE / GROUPING SETS 2026-12-11 (5b) |
| Done | STDDEV / VARIANCE, BIT_AND / OR / XOR, GROUP_CONCAT | Statistics; GROUP_CONCAT is very common in MySQL | done 2026-12-07 (DWL#9 6a, 6b) | small; medium for GROUP_CONCAT (separator, ORDER BY, `group_concat_max_len`) |
| Medium | `<=>`, row constructors, string compared with a number | Generated SQL | small to medium |
| Done | TPC-H Q21 (equalities between EXISTS and NOT EXISTS) | 2026-11-23; at SF100 2026-11-24 | done |
| Low | UPPER / LOWER, REGEXP, WEEK, recursive CTEs, LATERAL, JSON_TABLE, JSON functions | Rarer in analytics or semantics hard to match | medium to large each |
| Low | Unsigned subtraction, EXP / POW overflow errors | Edge cases | small |

## References

- [MySQL source documentation: ha_mock.h (MOCK secondary engine)](https://dev.mysql.com/doc/dev/mysql-server/8.4.10/ha__mock_8h_source.html)
- [MySQL source documentation: ha_mock.cc (MOCK secondary engine)](https://dev.mysql.com/doc/dev/mysql-server/8.4.11/ha__mock_8cc.html)
- [ShannonBase repository (open-source Rapid secondary engine)](https://github.com/shannon-data/shannonbase)
- [Internals of ShannonBase (wiki)](https://github.com/Shannon-Data/ShannonBase/wiki/Internals-of-ShannonBase)
- [AliSQL repository (DuckDB storage engine)](https://github.com/alibaba/AliSQL)
- [Discussion and AliSQL design document: DuckDB as a columnar storage engine for MySQL](https://github.com/mysql/mysql-community/discussions/79)
- [DuckDB mysql extension](https://duckdb.org/docs/extensions/mysql.html)
- [DuckLake v1.0 announcement](https://ducklake.select/2026/04/13/ducklake-10/)
- [DuckDB repository and releases](https://github.com/duckdb/duckdb/releases)
- [DuckLake repository](https://github.com/duckdb/ducklake)
- [CRoaring repository](https://github.com/RoaringBitmap/CRoaring)
- [DuckDB 2.0 build documentation](https://duckdb.org/docs/2.0/dev/building/overview.html)
