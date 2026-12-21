# DuckDB secondary engine: how-to

How to build, configure and use the DuckDB secondary engine of Percona Server
9.7 (beta, branch `duckdb-beta`, based on Percona Server 9.7.4-4). It
describes the code as it is on 2026-12-17: the POC (DWL#1 to DWL#8: load,
binlog applier, history retention, query offload, the FULL scope guard,
history maintenance), the SQL coverage of DWL#9 (section 6), crash safety
and the consistency check of DWL#10 (section 10) and the apply throughput
of DWL#11 (committer thread, refresh after DDL on a worker, column changes
in place, lag per table; sections 9 and 10). DuckLake and CRoaring were
removed on 2026-12-17. A step by step guide for new users: `TUTORIAL.md`.
Design and details: `duckdb-secondary-engine-design.md` and the worklogs
`DWL-*.md` (status: `worklog-index.md`); manual tests:
`manual-test-plan.md`.

The library `ha_duckdb.so` holds four plugins: `duckdb` (the secondary
engine), `duckdb_guard` (an audit plugin, FULL scope), and the
INFORMATION_SCHEMA tables `DUCKDB_TABLES` and `DUCKDB_HISTORY_REQUESTS`;
one `plugin-load-add` loads all of them.

Contents:

1. Build
2. Server configuration (**on a replica, read "Replicas" first**)
3. Create tables with a DuckDB copy
4. Load, unload and drop
5. Detach and reattach
6. SELECT on a table with a DuckDB copy
7. Check the plan (EXPLAIN)
8. Delete rows: plain and with purge
9. Rename tables and columns, other DDL
10. Monitoring and troubleshooting
11. Parameters reference
12. Limitations of this version

---

## 1. Build

### Requirements

- A compiler with C++23 (the reference build uses clang 21) and CMake 3.x/4.x.
- The DuckDB submodule under `extra/duckdb/` (DuckLake and CRoaring were
  removed on 2026-12-17; Parquet files are read and written by DuckDB's own
  `parquet` extension).
- About 10 GB of disk for the build directory; the first build compiles DuckDB
  and takes a long time (later builds reuse it).

### Steps

```bash
cd /opt/mysql_source/percona-server
git submodule update --init extra/duckdb/duckdb

mkdir -p ../percona-server-9.7-build && cd ../percona-server-9.7-build
cmake ../percona-server \
  -DCMAKE_C_COMPILER=clang-21 -DCMAKE_CXX_COMPILER=clang++-21 \
  -DCMAKE_BUILD_TYPE=Debug \
  -DWITH_DUCKDB=ON \
  -DWITH_UNIT_TESTS=ON
  # optional: -DDUCKDB_BUILD_TYPE=RelWithDebInfo  (DuckDB debug builds are slow)

cmake --build . -j 8                       # server, client and the plugin
# or only the plugin and its tests after a change in storage/duckdb:
cmake --build . --target duckdb duckdb_apply-t -j 8
```

| CMake option | Default | Meaning |
|---|---|---|
| `WITH_DUCKDB` | OFF | Build DuckDB and the plugin. Without it nothing DuckDB-related is built. |
| `DUCKDB_BUILD_TYPE` | the server's `CMAKE_BUILD_TYPE` | Build type of DuckDB only. |
| `WITH_UNIT_TESTS` | server default | Also builds `duckdb_apply-t` (row decoder, collapse, DDL parser). |

### MTR suite

```bash
cd ../percona-server-9.7-build/mysql-test
MTR_SHUTDOWN_TIMEOUT=120 ./mtr --suite=/opt/mysql_source/percona-server/storage/duckdb/mysql-test/duckdb --parallel=2
```

91 tests (about 55 minutes with a debug build and `--parallel=2`); see
`storage/duckdb/mysql-test/duckdb/README.md`.

### Results and checks

```bash
ls -l plugin_output_directory/ha_duckdb.so          # the plugin
./runtime_output_directory/duckdb_apply-t | tail -1  # [  PASSED  ] 54 tests.
ctest -R duckdb_build_smoke --output-on-failure      # DuckDB libraries alone
```

DuckDB is rebuilt only when a submodule pin or
`extra/duckdb/extension_config.cmake` changes. To force it, delete
`storage/duckdb/duckdb_ext-prefix/src/duckdb_ext-stamp/duckdb_ext-build` in the
build directory.

---

## 2. Server configuration

### my.cnf

```ini
[mysqld]
# the plugin
plugin-load-add                 = ha_duckdb.so
loose-duckdb_memory_limit       = 1G     # mandatory, at least 256M
loose-duckdb_threads            = 2      # mandatory, 1 .. CPUs available
# optional (defaults shown)
# loose-duckdb_data_path          =        # empty: <datadir>/duckdb_data
# loose-duckdb_executor_threads   = 0      # 0: one per CPU available
# loose-duckdb_max_concurrent_queries = 0  # 0: max(2, CPUs available / 4)
# loose-duckdb_short_queries_reserved = 1  # of them kept for short queries
# loose-duckdb_short_query_time  = 500    # ms: shapes faster than this are short
# loose-duckdb_short_query_cost  = 0      # 0: InnoDB cost not used for first runs
# loose-duckdb_lane_history_size = 1M     # bytes for the shapes' times (about 8,600)
# loose-duckdb_tmp_path           =        # empty: <duckdb_data_path>/tmp
# loose-duckdb_checkpoint_threshold = 256M # WAL size that triggers a checkpoint
# loose-duckdb_apply_batch_max_bytes = 1G  # memory cap of an applier batch (0: none)
# loose-duckdb_executor_stack_size = 8M

# required by SECONDARY_LOAD (the copies are kept current from the binary log)
log_bin                   = binlog
binlog_format             = ROW
binlog_row_image          = FULL
binlog_row_metadata       = FULL
gtid_mode                 = ON
enforce_gtid_consistency  = ON
binlog_order_commits      = ON       # required (the default)
sync_binlog               = 1        # required for tables with retain_history,
innodb_flush_log_at_trx_commit = 1   # and recommended for all tables: see below
binlog_encryption         = OFF      # encrypted binary logs are not supported
# binlog_transaction_compression = ON  is supported

# recommended
binlog_expire_logs_seconds = 604800  # at least one day: the applier must be able
                                     # to read every binary log it has not applied
                                     # (while it runs the server keeps them anyway;
                                     # this covers the applier off, the server down)
log_error_verbosity        = 3       # the plugin's progress messages are notes
```

Use the `loose-` prefix for every `duckdb_*` option: without it the server
refuses to start when the plugin is not loaded.

**CPUs available (since 2026-12-20, DWL#12).** The upper limit of
`duckdb_threads` and `duckdb_executor_threads`, and the automatic values
of `duckdb_executor_threads` and `duckdb_max_concurrent_queries`, come from
the CPUs the server may use, counted once at startup: the smaller of the
CPU affinity (the server's own count, as InnoDB uses it: cpusets, `taskset`,
`docker --cpuset-cpus`, the Kubernetes static CPU manager) and the cgroup
CPU quota rounded up (`docker --cpus`, Kubernetes CPU limits, systemd
`CPUQuota`; cgroup v2 `cpu.max` or v1 `cpu.cfs_quota_us`, the smallest of
the server's cgroup and its parents). The server's count reads only the
affinity, so in a container limited with `--cpus=4` on a 64-CPU host the
plugin sizes itself for 4 CPUs where the server's count says 64. The
quota applies whatever `container_aware` says (DuckDB reads it for its own
defaults too). The error log shows the result at startup, for example
`4 CPUs available (CPU affinity 64, cgroup CPU quota 4): 4 executor
threads, 2 offloaded queries at once`. A quota changed while the server
runs is seen at the next start.

**A configured thread count above the CPUs available is lowered at
startup, not refused.** When `duckdb_threads` or `duckdb_executor_threads`
in the configuration file is above the CPUs available (typically after a
move to a smaller machine or a container with `--cpus`, keeping the old
configuration file), the plugin loads with the value lowered to the CPUs
available, and **the value in use no longer matches the configuration
file**: `SELECT @@GLOBAL.duckdb_threads` shows the lowered value. The error
log says so in five warnings that start with `<variable> LOWERED`: the
configured value and the value in use, why (the CPUs available and where
the count comes from; more threads than CPUs only wait for a CPU, and under
a cgroup quota the kernel pauses the whole server each time the quota is
used up), why not an error (refusing would start the server without the
plugin: no offloaded queries, copies no longer kept current from the binary
log), and how to remove the warning (set the variable to at most the CPUs
available, or give the server more CPUs). For example:

```
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED from 8 to 3 at startup: the value in use does not match the configured value.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: configured 8 (configuration file or command line), in use now 3 (SELECT @@GLOBAL.duckdb_threads shows 3).'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why: only 3 CPUs are available to this server (CPU affinity 8 CPUs, cgroup CPU quota 3 CPUs). More DuckDB worker threads than CPUs do not make the work faster: ...'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why not an error: refusing would start the server without the DuckDB plugin (...). SET GLOBAL duckdb_threads above 3 is still refused.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: to remove this warning, set duckdb_threads to at most 3 in the configuration file, or give the server more CPUs (...).'
```

`SET GLOBAL` above the CPUs available is still refused (ERROR 1231): there
the user sees the error at once. Before 2026-12-20 a too-high
`duckdb_threads` stopped the plugin from loading.

**Durability.** The copy follows the binary log, so after an operating
system crash or power loss it matches InnoDB only if both are durable:
`sync_binlog=1` (else the copy can keep transactions InnoDB rolled back) and
`innodb_flush_log_at_trx_commit=1` (else InnoDB can lose transactions the
copy has). A crash of mysqld alone loses nothing either way. With other
settings, after an operating system crash, reload classic tables
(SECONDARY_UNLOAD + SECONDARY_LOAD); history tables require `sync_binlog=1`
because their archived rows exist only in DuckDB.

DuckDB never shows a transaction before InnoDB does: the applier reads a
transaction only after its InnoDB commit. With semi-sync replication
(AFTER_SYNC) that is after the replica's acknowledgement.

`duckdb_memory_limit` and `duckdb_threads` have no default on purpose: if one
is missing the plugin logs `... is not set ... Plugin not loaded` and the
server starts without it.

### Replicas: read this before loading anything on a replica

> [!WARNING]
> **On a replica, run `SECONDARY_LOAD`, `SECONDARY_UNLOAD`,
> `ALTER TABLE ... SECONDARY_ENGINE=...` and `GRANT DUCKDB_HISTORY_READER`
> with `SET sql_log_bin = 0`.** Otherwise each of them creates an **errant
> GTID** on the replica, which can break a later failover.
>
> ```sql
> -- on the replica
> SET sql_log_bin = 0;
> ALTER TABLE orders SECONDARY_LOAD;
> GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
> SET sql_log_bin = 1;
> ```

**How a replica works with the plugin.** The plugin reads the replica's own
binary log, so set the same options there as on a source (section 2), plus
`log_replica_updates = ON` (the default). The source does not need the
plugin. Create the tables on the source with `SECONDARY_ENGINE = duckdb` (and
`retain_history` if needed): the server accepts the clause without the
plugin, and the definition reaches the replica through replication. Then
load the copy on the replica. Replicated DML, DDL, large transactions, the
multi-threaded applier, restarts and tagged purges all work (test plan
section 18).

**Why `sql_log_bin = 0` is needed for loads.** This is server behaviour, not
a choice of the plugin: MySQL writes `ALTER TABLE ... SECONDARY_LOAD`,
`SECONDARY_UNLOAD` and `SECONDARY_ENGINE=...` to the binary log so that its
replicas stay consistent with it (sql/sql_table.cc). On a replica the
statement is written to the replica's binary log with a GTID that carries the
replica's own `server_uuid`: a transaction the source never had, an *errant
GTID*. The plugin cannot suppress it without a change to the server. Its own
internal statements (the refresh after DDL) already run with
`sql_log_bin = 0`.

**Why the GRANT is needed on every replica.** `DUCKDB_HISTORY_READER` is a
privilege registered by the plugin. A source without the plugin does not
know it and refuses the GRANT, so it cannot arrive through replication. It
must be granted on each replica that serves `duckdb_history_scope=FULL`
queries, and for the same reason as above with `sql_log_bin = 0`. The
accounts themselves can still be created on the source.

**What an errant GTID breaks.** Nothing at first: replication continues.
The problem comes when the topology changes. If this replica is promoted or
another replica is pointed to it, the other servers ask for the errant
transaction: it is replayed there (a `SECONDARY_LOAD` or a GRANT of an
unknown privilege fails on a server without the plugin and stops
replication), or, if its binary log has been purged, replication fails with
error 1236 (the source has purged binary logs containing GTIDs the replica
requires). Failover tools (Orchestrator and others) report errant GTIDs and
may refuse to promote the replica.

**Check and repair.** Compare the replica with the source:

```sql
-- on the replica: should be empty
SELECT GTID_SUBTRACT(@@gtid_executed, '<gtid_executed of the source>');
```

If it is not empty, commit an empty transaction with each errant GTID on the
source, which then replicates to all servers:

```sql
-- on the source, for each errant GTID
SET gtid_next = '<replica server_uuid>:<n>';
BEGIN; COMMIT;
SET gtid_next = 'AUTOMATIC';
```

**Replicas with `super_read_only = ON`** (recommended, it prevents local
writes and so errant GTIDs): `SECONDARY_LOAD`, `SECONDARY_UNLOAD` and the
GRANT are refused with error 1290, even with `sql_log_bin = 0` (verified).
Switch it off only for the operation:

```sql
SET GLOBAL super_read_only = OFF;
SET sql_log_bin = 0;
ALTER TABLE orders SECONDARY_LOAD;
SET sql_log_bin = 1;
SET GLOBAL super_read_only = ON;
```

The plugin itself is not blocked by `super_read_only`: the applier writes
only to DuckDB, and its refresh after a replicated DDL (an internal
`ALTER TABLE ... SECONDARY_LOAD`, run with `sql_log_bin = 0`) passes the
read-only check as the replication applier does. Only your own statements
need the sequence above.

> [!IMPORTANT]
> **The refresh after DDL under `super_read_only` needs the `duckdb_guard`
> plugin active** (it is loaded with the engine, on by default). The server
> clears the read-only exemption at the start of every statement; the guard
> sets it again for the plugin's internal session only, at the pre-parse
> event. With `--duckdb-guard=OFF` on a replica with `super_read_only = ON`,
> every replicated DDL on a loaded table fails to refresh its copy: the copy
> becomes **stale** (error log: `refresh after DDL failed ...
> super-read-only`). A stale classic copy is recovered with
> `SECONDARY_UNLOAD` + `SECONDARY_LOAD`; a stale **history** copy can be
> reattached only while the table still has the copy's structure, which a
> DDL usually changed: its archived rows are then lost. Keep the guard on.
>
> Side effect: the internal session is audited like any connection, so an
> audit plugin (e.g. `audit_log`) records the plugin's internal
> `ALTER TABLE ... SECONDARY_LOAD` statements.

Not tested: a source with the plugin and copies loaded on both servers.

### Check that it runs

```sql
SELECT PLUGIN_NAME, PLUGIN_STATUS, PLUGIN_AUTHOR
  FROM information_schema.PLUGINS WHERE PLUGIN_NAME = 'duckdb';  -- ACTIVE, Marco Tusa
SHOW ENGINES;                                       -- DUCKDB listed
SHOW GLOBAL STATUS LIKE 'duckdb_enabled';           -- ON
SHOW GLOBAL STATUS LIKE 'duckdb_lake_path';         -- the lake directory
SHOW GLOBAL STATUS LIKE 'duckdb_apply_reader_state';  -- idle
```

The error log shows `DuckDB repository: file=.../repository.duckdb, created=yes|no, executor
threads=N` and `binlog reader started at ...`.

The lake directory (`duckdb_data_path`) holds `repository.duckdb`, a native DuckDB
database file with every copy, the hidden columns and the plugin's schema
`__mysql` (registry, applied position), its WAL `repository.duckdb.wal`, and `tmp/`
for spills (`duckdb_tmp_path` puts the spills elsewhere, for example on
another disk than the repository's). Spill files left by a crash
(`duckdb_temp_*`) are removed at startup; the error log says how many and
how large.

### Move the lake (duckdb_data_path)

The lake file stores no path. After moving or restoring the lake directory
elsewhere, set `duckdb_data_path` to the new place and start the server; the
lake opens as it is.
The binary log index lists absolute paths too: when moving a whole
instance, fix `my.cnf` and the `*.index` files.

### Back up the lake

The lake is one file plus its WAL: copy `repository.duckdb` and
`repository.duckdb.wal` (if present) with mysqld stopped, or while the plugin is
disabled: `SET GLOBAL duckdb_enable = OFF` closes the lake (DuckDB writes
its WAL into the file when it closes), copy, then `SET GLOBAL duckdb_enable
= ON` (the applier resumes from the applied position, which is inside the
file, so the copy and its position always match). Queries run on InnoDB
meanwhile; FULL scope queries fail.

### Upgrade from a DuckLake lake (before 2026-11-25)

Versions before 2026-11-25 stored the lake as DuckLake (`catalog.ducklake`
and Parquet files under `data/`). This version cannot read it: the DuckLake
library was removed on 2026-12-17. If `repository.duckdb` does not exist and
`catalog.ducklake` does, the plugin refuses to start (`... is a DuckLake
lake of a version before 2026-11-25, which this version cannot read: start
once with a version up to the tag duckdb-ducklake-migration ...`) and leaves
the old files as they are. To upgrade:

1. Build the tag `duckdb-ducklake-migration` and start it once on the lake.
   It copies the lake into `repository.duckdb.migrating`, compares every
   table's row count, then renames it to `repository.duckdb` and the old
   catalog to `catalog.ducklake.migrated` (error log: `DuckDB repository
   migrated from DuckLake to ...: N tables, M rows checked`). A lake that
   was moved or restored elsewhere needs `duckdb_lake_relocate = ON` there
   (its default).
2. Stop it and start this version on the same `duckdb_data_path`.
3. After a check, `catalog.ducklake.migrated` (and its `.wal`) and the old
   `data/` directory can be deleted.

A repository named `lake.duckdb` (its name on 2026-11-25) and its WAL are
still renamed to `repository.duckdb` at startup. If both `repository.duckdb`
and `catalog.ducklake` are missing but `data/` contains files, the catalog
was lost: the plugin refuses to open the lake until it is restored.

`duckdb_lake_relocate` was removed with the migration: a my.cnf that still
sets it must use the `loose-` prefix, or the server does not start.

### Turn it off and on at runtime

```sql
SET GLOBAL duckdb_enable = OFF;  -- closes the lake, stops the applier; data kept
SET GLOBAL duckdb_enable = ON;   -- reopens it; the applier resumes where it stopped
```

---

## 3. Create tables with a DuckDB copy

Requirements for a table:

- a primary key;
- foreign keys are allowed, cascading ones too, with the default
  `innodb_native_foreign_keys = OFF`: MySQL 9.7 runs cascades in the SQL
  layer and writes the cascaded rows to the binary log, so the copies follow
  them (a tagged purge on a parent archives the cascaded rows of a history
  child). With `innodb_native_foreign_keys = ON` InnoDB applies cascades
  without logging them: a table that is the child of an `ON DELETE / ON
  UPDATE CASCADE`, `SET NULL` or `SET DEFAULT` key is refused (do not switch
  that variable to ON with such copies loaded: it is read-only and needs a
  restart, and the copies would miss cascades);
- supported column types: see "Data types and collations" below. Other
  types (VECTOR, DECIMAL above 38 digits) make the load fail,
  naming the column;
- no zero dates or zero timestamps in the data;
- columns marked `NOT SECONDARY` are not copied;
- string columns whose collation DuckDB cannot compare natively (`_ci`,
  `_as_cs`, `general_ci`, latin1 and other non-UTF-8 collations) get a
  hidden weight column in the copy (MySQL's sort weight of each value), so
  queries in DuckDB follow the MySQL collation. Copies loaded before
  2026-11-14 have none: SECONDARY_UNLOAD + SECONDARY_LOAD a classic table,
  SECONDARY_LOAD (resync) a history table.

### Data types and collations

How each MySQL column is stored in the DuckDB copy (the lake), and what that
means for queries. The rule behind every row: a query that runs in DuckDB
returns exactly what InnoDB returns; what cannot be translated exactly is
refused and runs on InnoDB (with `use_secondary_engine = FORCED`: an error
with the reason).

| MySQL type | DuckDB type in the lake | Notes |
|---|---|---|
| `TINYINT`, `SMALLINT`, `MEDIUMINT`, `INT`, `BIGINT` | `TINYINT`, `SMALLINT`, `INTEGER`, `INTEGER`, `BIGINT`; `UTINYINT` ... `UBIGINT` when `UNSIGNED` | Unsigned `+` and `*` run in DuckDB only when they cannot leave 0..2^64-1. Unsigned `-` runs in DuckDB: we compute the exact difference, and a row out of range stops the run, so the statement runs on InnoDB and gets MySQL's own answer (FULL scope: error 1690). |
| `DECIMAL(p,s)`, p ≤ 38 | `DECIMAL(p,s)` | Exact. Results MySQL declares above 38 digits: `duckdb_decimal_overflow` (section 6). |
| `DECIMAL(p,s)`, p > 38 | not supported | The table cannot be loaded. |
| `FLOAT`, `DOUBLE` | `FLOAT`, `DOUBLE` | FLOAT values are sent as FLOAT (MySQL's shortest digits). SUM / AVG: last digits can differ (`duckdb_offload_float_aggregates`). |
| `DATE` | `DATE` | Zero dates (`0000-00-00`, month or day 0) cannot be loaded. |
| `DATETIME(n)` | `TIMESTAMP` (microseconds) | Zero dates cannot be loaded. |
| `TIMESTAMP(n)` | `TIMESTAMP`, in UTC | MySQL stores UTC too; constants are converted in the session time zone as MySQL does. Functions on TIMESTAMP columns run in the session time zone (fixed offsets since 2026-11-26, zones with daylight saving through MySQL's own zone tables since DWL-09 item 4, 2026-12-10). Zero timestamps cannot be loaded. |
| `TIME(n)` | `BIGINT`, signed microseconds | Keeps MySQL's full range, -838:59:59 to 838:59:59 (DuckDB's TIME covers only one day). Compared, grouped and ordered as MySQL; most functions refused (section 6). |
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
when reading the lake directly (section 10).

How string comparisons follow the MySQL collation in DuckDB:

| MySQL collation | In DuckDB | Behaviour |
|---|---|---|
| binary strings (`BINARY`, `VARBINARY`, `BLOB`), NO PAD binary (`utf8mb4_0900_bin`) | the bytes | Exact. |
| PAD SPACE binary (`utf8mb4_bin`, `utf8mb3_bin`) | CHAR columns: the value itself (stored without trailing spaces, since 2026-11-26); VARCHAR and expressions: the value without trailing spaces (`rtrim`); a padded key to sort | `'a' = 'a '` as MySQL. |
| `latin1_bin`, `ascii_bin` | the hidden weight column; for expressions (no weight column) the value, as the bytes and their order match | Exact. |
| every other collation: `_ci`, `_ai_ci`, `_as_cs`, `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci` and other non-UTF-8 ones | the hidden weight column `__w_<col>`: MySQL's own sort weight of each value, computed at load and by the applier | Comparisons, GROUP BY, ORDER BY, joins and DISTINCT counts exactly as InnoDB, including accents and non-ASCII text; LIKE through MySQL's own LIKE code run in DuckDB (DWL-09 2a); string expressions (`SUBSTRING(name, 1, 3) = ...`, `GROUP BY LEFT(name, 1)`) through MySQL's weight computed in DuckDB (2b); SELECT DISTINCT and UNION / INTERSECT / EXCEPT on the collation keys (2c). Not supported yet: UPPER / LOWER. |

A value shown from a group (`GROUP BY name` under `_ci`) can be any of the
values the collation calls equal (`'José'`, `'jose'`): MySQL shows the
first row it meets, which depends on its plan. With
`duckdb_grouped_spelling = ANY` (the default, since 2026-12-02) DuckDB
shows one of them: the same value for the collation, maybe not the same
bytes as InnoDB. With `STRICT` DuckDB checks each group of the result and
the query runs on InnoDB when a group holds more than one stored spelling
(section 6).

### Without history (classic copy)

The DuckDB copy follows InnoDB exactly: rows deleted in InnoDB are deleted in
DuckDB.

```sql
CREATE TABLE orders (
  id BIGINT PRIMARY KEY,
  amount DECIMAL(12,2),
  created_at DATETIME
) SECONDARY_ENGINE = duckdb;

-- an existing table:
ALTER TABLE orders SECONDARY_ENGINE = duckdb;
```

### With history (`retain_history`)

Rows removed from InnoDB by a **purge** (section 8) are kept in DuckDB as
archived rows, with the time of the purge in the hidden column
`__archived_at`. InnoDB keeps only the recent data; DuckDB keeps everything.

```sql
CREATE TABLE orders_h (
  id BIGINT PRIMARY KEY,
  amount DECIMAL(12,2),
  created_at DATETIME
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';

-- an existing table:
ALTER TABLE orders_h SECONDARY_ENGINE = duckdb,
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
```

`SECONDARY_ENGINE_ATTRIBUTE` is a JSON object with two possible keys:

| Key | Type | Meaning |
|---|---|---|
| `retain_history` | boolean | Keep purged rows as archived rows (requires `sync_binlog=1`). |
| `history_undo_days` | integer ≥ 1 | Days `duckdb_history_delete` / `duckdb_history_update` on this table can be undone (section 8). Requires `retain_history`; at most `duckdb_history_undo_max_retention_days` (default 1): above it an explicit `SECONDARY_LOAD` is refused, through DDL it is capped. Absent: no undo. Changing only this attribute does not reload the copy. |
| `adopt_history_from` | string `"db.table"` or `"table"` | At the next SECONDARY_LOAD, take over the stale history copy of another table (section 5). Requires `retain_history`. |

Any other key is an error at load time.

---

## 4. Load, unload and drop

### Load

```sql
ALTER TABLE orders SECONDARY_LOAD;
```

> [!WARNING]
> **On a replica: `SET sql_log_bin = 0` first** (and `super_read_only = OFF`
> for the operation if it is set), or the load creates an errant GTID. The
> same for `SECONDARY_UNLOAD`. Why: section 2, "Replicas".

The load copies the current InnoDB rows into the lake in one operation and
records the binary log position; from then on the applier applies every change
after that position. Writes on the table wait during the load.

Check:

```sql
SELECT TABLE_NAME, CREATE_OPTIONS FROM information_schema.TABLES
 WHERE TABLE_SCHEMA = 'shop' AND TABLE_NAME = 'orders';
-- SECONDARY_ENGINE="duckdb" SECONDARY_LOAD="1"
```

Error log: `loaded shop.orders into the lake: N rows in X s`.

Loading a table that already has a copy:

| Table | Result |
|---|---|
| classic | refused: `SECONDARY_UNLOAD` first |
| history, copy stale | **reattach** (section 5) |
| history, copy loaded | **resync**: live rows replaced from InnoDB, archived rows kept, with a warning |

### Unload

```sql
-- classic table: drops the copy
ALTER TABLE orders SECONDARY_UNLOAD;

-- history table: refused unless confirmed, because the archived rows exist
-- only in the lake
SET SESSION duckdb_unload_history_confirm = ON;
ALTER TABLE orders_h SECONDARY_UNLOAD;    -- copy and archived rows dropped
SET SESSION duckdb_unload_history_confirm = OFF;
```

### Drop the MySQL table

```sql
DROP TABLE orders;     -- classic: its copy is dropped too
DROP TABLE orders_h;   -- history: its copy is KEPT, marked stale (warning)
```

A stale history copy can be reattached (same name, section 5), adopted by
another table (section 5), or deleted for good.

### Delete a history table and its history

| You want | Do |
|---|---|
| Drop the table **and** its history | `SET SESSION duckdb_unload_history_confirm = ON;` `ALTER TABLE orders_h SECONDARY_UNLOAD;` `SET SESSION duckdb_unload_history_confirm = OFF;` then `DROP TABLE orders_h;` |
| Delete the history of a table already dropped | `SET SESSION duckdb_unload_history_confirm = ON;` `SET GLOBAL duckdb_discard_stale_copy = 'shop.orders_h';` `SET SESSION duckdb_unload_history_confirm = OFF;` |
| Delete the history of a table detached with `SECONDARY_ENGINE = NULL` (the table stays; `SECONDARY_UNLOAD` is no longer possible) | the same `duckdb_discard_stale_copy` |
| Remove a copy that became stale because a refresh after DDL failed | `SECONDARY_UNLOAD` (history: with the confirmation), or `duckdb_discard_stale_copy` |
| Drop the table, keep the history for later | `DROP TABLE orders_h;` (nothing else) |

```sql
-- every stale copy in the lake
SELECT TABLE_SCHEMA, TABLE_NAME, RETAIN_HISTORY
  FROM information_schema.DUCKDB_TABLES WHERE STATE = 'STALE';
```

`duckdb_discard_stale_copy` works on stale copies only (a copy being
applied is removed with `SECONDARY_UNLOAD`), whether the MySQL table still
exists or not (2026-11-19; before, a stale copy whose table still existed
could not be removed). History copies need `duckdb_unload_history_confirm =
ON`; classic copies do not. If the MySQL table still has `SECONDARY_ENGINE =
duckdb`, it is simply not loaded afterwards. Until a stale copy is
discarded, a new table with the same name and `retain_history` reattaches it
on its first SECONDARY_LOAD (if the structure is the same).

Disk space: DuckDB reuses freed space in `repository.duckdb` at checkpoints; the
file does not shrink by itself.

---

## 5. Detach and reattach

### Classic table

```sql
ALTER TABLE orders SECONDARY_UNLOAD;      -- detach: copy dropped
ALTER TABLE orders SECONDARY_LOAD;        -- attach again: full copy from InnoDB
-- or remove the engine altogether:
ALTER TABLE orders SECONDARY_ENGINE = NULL;   -- copy dropped
```

### History table: detach, keep the history

```sql
ALTER TABLE orders_h SECONDARY_ENGINE = NULL;
-- warning: DuckDB copy of shop.orders_h kept and marked stale: it holds archived rows
```

The copy is no longer updated. To delete it instead (the table stays):
`duckdb_discard_stale_copy` with the confirmation (section 4, "Delete a
history table and its history"). To reattach it later (live rows from
InnoDB, archived rows kept):

```sql
ALTER TABLE orders_h SECONDARY_ENGINE = duckdb,
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
ALTER TABLE orders_h SECONDARY_LOAD;      -- log: reattached shop.orders_h ...
```

The same works after `DROP TABLE` + `CREATE TABLE` with the same name.

### The structure must be the same

Reattach, resync and adopt take over existing archived rows, so the table must
have exactly the structure of the copy: the same columns (by name, order does
not matter), the same type for each, the same primary key columns. Any
difference refuses the load and every difference is listed:

```sql
ALTER TABLE orders_h SECONDARY_LOAD;
-- ERROR 3877: shop.orders_h: the structure does not match the history copy
--   shop.orders_h (2 differences, see SHOW WARNINGS); nothing loaded
SHOW WARNINGS;
-- column note: in the history copy, missing in the new table (1200 archived values)
-- column amount: type DECIMAL(12,2) in the history copy, INTEGER in the new table
```

Check without loading anything:

```sql
SET SESSION duckdb_history_check_only = ON;
ALTER TABLE orders_h SECONDARY_LOAD;
-- always an error, giving the result, e.g.:
-- structure check passed: shop.orders_h can reattach its history copy;
--   nothing loaded (duckdb_history_check_only=ON)
SET SESSION duckdb_history_check_only = OFF;
```

(With `mysql -e "...; SHOW WARNINGS"` the statements after an error are
skipped: run the check in an interactive session or with a here-document and
`--force`.)

Copies loaded before this version have no recorded primary key until their
first change after the upgrade; until then a takeover is refused with
`primary key: unknown for the history copy`.

### Give the history to a table with another name (`adopt_history_from`)

When the old table no longer exists (dropped, or its engine removed) and a
table with another name should continue its history:

```sql
CREATE TABLE orders_v2 (
  id BIGINT PRIMARY KEY, amount DECIMAL(12,2), created_at DATETIME
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE =
    '{"retain_history": true, "adopt_history_from": "shop.orders_h"}';
-- optional: SET SESSION duckdb_history_check_only = ON; ALTER ... SECONDARY_LOAD;
ALTER TABLE orders_v2 SECONDARY_LOAD;
-- log: loaded (adopting the history copy shop.orders_h) shop.orders_v2 in the lake
```

Conditions: the source copy exists, has `retain_history` and is stale (a copy
still used by its table is refused: rename that table with RENAME TABLE
instead); the new table has no copy of its own; the structure is the same.
After the load the source copy no longer exists; the attribute is ignored as
long as the table has its own copy.

---

## 6. SELECT on a table with a DuckDB copy

**Status: DWL#6 steps 6a to 6d, T1 to T3, and the Beta items of DWL#9 (window functions, every collation for LIKE / string functions / DISTINCT / set operations, TIMESTAMPDIFF / STR_TO_DATE, named time zones, ROLLUP / CUBE / GROUPING SETS, GROUP_CONCAT and the other aggregates, unsigned subtraction; TPC-H: 22 of 22 queries). What is covered: the SQL coverage tracker in the design document.** A query runs in DuckDB when all of this holds,
otherwise it runs on InnoDB:

- `use_secondary_engine` is ON (default) or FORCED;
- with ON, its optimizer cost is above `secondary_engine_cost_threshold`
  (default 100000; lower it per session to offload smaller queries), or
  MySQL's plan scans a loaded table of at least `duckdb_offload_min_rows`
  rows (default 1,000,000) by a full scan, full index scan or non-unique
  index lookup (InnoDB's row estimates for those can be far too low).
  Primary key lookups and index ranges stay on InnoDB;
- it is a SELECT whose tables all have a loaded DuckDB copy: joins (inner,
  CROSS, LEFT, RIGHT), `IN (SELECT ...)`, `EXISTS`, `NOT EXISTS`, `NOT IN`
  on non-nullable columns, derived tables, views, `WITH` (not recursive),
  scalar subqueries the server turns into joins, and UNION, INTERSECT,
  EXCEPT (DISTINCT or ALL, nested, with ORDER BY / LIMIT), window
  functions (ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE;
  COUNT, SUM, AVG, MIN, MAX over a window; LEAD / LAG, FIRST / LAST /
  NTH_VALUE; ROWS and RANGE frames, also with an INTERVAL; DWL-09 1a to
  1c). The columns of a
  set operation must not mix kinds (number with string, TIMESTAMP with
  DATETIME: refused). On `_ci` and PAD SPACE strings UNION DISTINCT,
  INTERSECT and EXCEPT (DISTINCT and ALL) compare the collation keys, as
  MySQL (since DWL-09 2c). Subqueries: IN, NOT IN (with NULLs),
  EXISTS, scalar subqueries in any clause, correlated or not, ANY / ALL.
  Not offloaded: LATERAL, recursive CTEs, row subqueries `(a, b) IN (...)`,
  an IN subquery whose two sides have different collations (same
  collation, `_bin` or `_ci`, is offloaded), a correlated scalar subquery
  without an aggregate. A table without a copy anywhere in the query:
  InnoDB (with FORCED the server's error 3889);
- it uses only: columns, literals, `= <> < <= > >=`, BETWEEN, IN (list),
  LIKE (with ESCAPE, `\` as default escape as in MySQL; on every collation:
  binary ones by DuckDB's LIKE, the others, `_ci` included, by MySQL's own
  LIKE code run inside DuckDB, since DWL-09 step 2a; patterns with more
  than 256 `%` stay on InnoDB), IS [NOT] NULL, IS [NOT] TRUE / FALSE / UNKNOWN, AND, OR, NOT; `+ - *`, `/` on DOUBLE
  values and exact division of integers and decimals (as MySQL, with
  div_precision_increment), DIV, MOD, ABS, ROUND (of a DOUBLE too since 2026-12-11: MySQL's half-to-even rounding of v * 10^d); CASE, IF,
  IFNULL, COALESCE,
  NULLIF; YEAR, MONTH, DAYOFMONTH, DAYOFYEAR, QUARTER, DAYOFWEEK, WEEKDAY,
  HOUR, MINUTE, SECOND, DATE of DATE and DATETIME columns; and the
  functions of the review against DuckDB (DWL-06): EXTRACT (not WEEK),
  date +/- INTERVAL, DATE_ADD / DATE_SUB, DATEDIFF, TO_DAYS,
  TIMESTAMPDIFF (DWL-09 3a), ADDDATE / SUBDATE, TIMESTAMPADD and STR_TO_DATE
  (DWL-09 3b, 3c: subsections below), LAST_DAY,
  DAYNAME / MONTHNAME, NOW() / CURRENT_TIMESTAMP, CURDATE() / CURRENT_DATE,
  CURTIME(), UTC_TIMESTAMP / UTC_DATE / UTC_TIME, UNIX_TIMESTAMP() (the
  value fixed at the start of the statement, as MySQL; not SYSDATE()),
  CAST / CONVERT of numbers and dates to SIGNED, UNSIGNED, DECIMAL, DOUBLE,
  CHAR, DATE, DATETIME (not of strings, DOUBLE or TIMESTAMP), DATE_FORMAT
  (English names; not the week codes %U %u %V %v %X %x; GROUP BY on it, and
  ORDER BY on numeric formats such as '%Y-%m'), FLOOR, CEILING, SIGN, TRUNCATE, SQRT, LN, LOG, LOG2, LOG10,
  GREATEST / LEAST of numbers, CHAR_LENGTH, LENGTH, SUBSTRING, LEFT, RIGHT,
  CONCAT, CONCAT_WS, TRIM, REPLACE, REVERSE, LPAD, RPAD, INSTR, LOCATE,
  POSITION (every collation, LOCATE with a start position), `x COLLATE c`
  (refused because DuckDB differs: UPPER, LOWER, ASCII, EXP, POW,
  EXTRACT(WEEK)); COUNT, COUNT
  (DISTINCT), SUM, AVG (also DISTINCT), MIN, MAX, BIT_AND / BIT_OR /
  BIT_XOR, STD / STDDEV / VARIANCE and their POP / SAMP forms (DWL-09
  6a), GROUP_CONCAT (6b); DISTINCT, GROUP BY (also WITH ROLLUP and
  GROUPING(), DWL-09 item 5), HAVING,
  ORDER BY, LIMIT, OFFSET; under `ONLY_FULL_GROUP_BY` (the default), columns
  that depend on the GROUP BY columns shown without an aggregate (`GROUP
  BY w_id` showing `w_ytd`; without the mode: InnoDB, `ungrouped_column`);
- string comparisons, joins, GROUP BY, ORDER BY, COUNT(DISTINCT) and
  MIN/MAX follow the column's collation for every collation (`_bin`
  directly, `_ci`, `_as_cs`, `general_ci`, latin1 ... through the weight
  columns of the copy). LIKE follows the collation too (MySQL compares
  character by character: under `utf8mb4_0900_ai_ci` `'a' LIKE 'á'` is
  true, `'ß' LIKE 'ss'` false although `'ß' = 'ss'`). String expressions
  (`SUBSTRING(name, 1, 3) = 'abc'`, `GROUP BY LEFT(name, 1)`, `ORDER BY
  CONCAT(...)`, MIN / MAX, simple CASE, `name IN (SELECT ...)` with both
  sides under the same collation) are compared by MySQL's weight computed
  in DuckDB (DWL-09 2b). SELECT DISTINCT (also after GROUP BY and
  aggregates) and UNION / INTERSECT / EXCEPT, DISTINCT and ALL, compare
  the collation keys (2c). Not offloaded on non-`_bin` strings: IN
  subqueries mixing two collations, and UPPER / LOWER (not translated). A grouped string
  column shown in a join (`_ci` or PAD SPACE), a grouped string
  expression, MIN / MAX of such strings in a join: a group may hold
  values equal under the collation but spelled differently (`'Done'`,
  `'done'`, `'done '`), and MySQL shows the first one it meets, which
  depends on its join order. `duckdb_grouped_spelling` decides: `ANY`
  (default) offloads them and shows one of the spellings (the same value
  for the collation); `STRICT` offloads them only when each group of the
  result holds a single stored value (checked in the query, the statement
  runs first), otherwise InnoDB answers. Always exact, in both modes: the
  table's primary key in GROUP BY (`GROUP BY s.id, s.name`), a CHAR column
  under a binary collation (its equal values are identical), MIN / MAX on
  one table (the tie broken on the primary key). SELECT DISTINCT of
  `utf8mb4_bin` / `utf8mb3_bin` (PAD SPACE) columns runs on the padded key
  (`DISTINCT ON`, DWL-09 2c);
- not translated, so answered by InnoDB: unsigned `+` / `*` that could
  leave 0..2^64-1 (unsigned subtraction is checked in DuckDB, see "YEAR,
  BIT, TIME, ENUM and SET in queries"), functions outside
  the reviewed list above (UPPER / LOWER, CAST of a string
  ...),
  comparing a string column with a
  number;
- it is not inside a multi-statement transaction (`autocommit = 0`, or
  after BEGIN / START TRANSACTION): MySQL never offloads those (with
  FORCED: an error with the reason).

```sql
SET SESSION use_secondary_engine = ON;                  -- default
SET SESSION secondary_engine_cost_threshold = 1000;     -- offload smaller queries
SELECT grp, SUM(amount) FROM g GROUP BY grp;            -- runs in DuckDB
SHOW GLOBAL STATUS LIKE 'duckdb_offload%';              -- queries, refused, last_refusal

SET SESSION use_secondary_engine = FORCED;              -- DuckDB or an error
SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
-- ERROR 3877: the DuckDB secondary engine cannot run this query:
--   unsupported_function:upper
SET SESSION use_secondary_engine = OFF;                 -- always InnoDB
```

Errors: when DuckDB fails with an error MySQL has too, the client gets
MySQL's code with DuckDB's message: a scalar subquery with more than one
row `ERROR 1242: Subquery returns more than 1 row (DuckDB error: ...)`,
KILL QUERY `ERROR 1317: Query execution was interrupted (DuckDB error:
...)`, `max_execution_time` `ERROR 3024`. Other DuckDB errors during
execution are error 3877 `DuckDB error: ...`. KILL QUERY and
max_execution_time stop the DuckDB query within about a second.

After RENAME TABLE the copy follows once the applier has read the RENAME
(usually within a second; the session that ran it waits for that, section
9): a query of another session in between runs on InnoDB (FORCED:
"Table has not been loaded").

The result is the same as on InnoDB: types, NULL order, exact SUM and AVG,
TIMESTAMP in the session time zone, trailing spaces ignored by
`utf8mb4_bin`. One accepted difference: grouping by a `utf8mb4_bin` column
shows one value per group, and when MySQL groups by sorting the value shown
may differ in trailing spaces (`'a'` or `'a '`: MySQL does not define which).

Read your own writes: with `duckdb_offload_wait_applied = ON` (default), a
query waits until the applier has applied this connection's last commit (at
most `duckdb_offload_wait_timeout_ms`, 5000 by default, otherwise it runs on
InnoDB; `duckdb_offload_waits` and `duckdb_offload_wait_timeouts` count
them). A connection's first query in DuckDB waits for the end of the binary
log at that moment, so it also sees what the connection wrote before it was
first seen by the plugin. With OFF it may not see a commit made
less than about a second earlier.

### Prepared statements, stored procedures, user variables

Queries with prepared statement parameters (`PREPARE ... ?` / `EXECUTE
... USING`, and the server-side prepared statements of connectors: JDBC
`useServerPrepStmts=true`, PDO without emulation), with stored procedure
parameters and variables, and with user variables (`@x`) run in DuckDB:
their current value is used as a constant at every execution (since
2026-11-23). A query that assigns a user variable (`SELECT @x := col ...`)
runs on InnoDB.

### LIKE on any collation (since DWL-09 step 2a, 2026-12-01)

LIKE and NOT LIKE run in DuckDB under every collation with exactly
MySQL's result (TUTORIAL.md section 4.6 walks through an example):

- **Binary collations** (`utf8mb4_bin`, `utf8mb4_0900_bin`, `latin1_bin`,
  `ascii_bin` ...): DuckDB's own LIKE, which matches character for
  character there as MySQL does.
- **Every other collation** (`utf8mb4_0900_ai_ci`, `_as_cs`,
  `utf8mb4_general_ci`, `utf8mb4_unicode_ci`, `latin1_swedish_ci`,
  `cp1251_general_ci` ...): the plugin registers a function in DuckDB,
  `mysql_like()`, that calls the collation's own LIKE code (the
  `wildcmp` of MySQL's character set library) on each value. The rules
  are therefore MySQL's, including the ones that surprise:
  - LIKE compares **character by character**: under
    `utf8mb4_0900_ai_ci` `'a' LIKE 'á'` and `'A' LIKE 'a'` are true, but
    `'ß' LIKE 'ss'` is false although `'ß' = 'ss'` is true (`ß` is one
    character, `ss` two; `'ß' LIKE '_'` is true);
  - trailing spaces count: `'a ' LIKE 'a'` is false, also under PAD SPACE
    collations where `'a ' = 'a'`;
  - the escape is `\` (none under `NO_BACKSLASH_ESCAPES`), or the ESCAPE
    character, which may be any character (`ESCAPE 'é'`);
  - the LIKE's collation decides, not the column's: `name LIKE 'José%'
    COLLATE utf8mb4_0900_as_cs` is accent- and case-sensitive on a `_ci`
    column, and `bin_col LIKE 'jose%' COLLATE utf8mb4_0900_ai_ci` is
    case-insensitive on a binary column.

Check what DuckDB runs: `EXPLAIN FORMAT=TREE` (with FORCED, or a query
that goes to DuckDB), then `SHOW WARNINGS`. The note `DuckDB SQL` shows
`mysql_like(<column>, '<pattern bytes>'::BLOB, <escape>, <collation>)`:
the pattern in the collation's character set, the escape as a number (92
is `\`), the collation number (`SELECT COLLATION_NAME FROM
information_schema.COLLATIONS WHERE ID = 255` gives
`utf8mb4_0900_ai_ci`).

Stays on InnoDB (with FORCED, an error with the reason):

| Reason | When |
|---|---|
| `like_pattern_not_constant` | the pattern is a column or an expression of the row (`name LIKE city`) |
| `like_pattern_wildcards` | the pattern has more than 256 `%`: MySQL's LIKE recurses once per `%`, and its stack check does not run in DuckDB's threads, so the depth is bounded |
| `like_on_binary_string` | the value is a binary string (`VARBINARY`, `BLOB`) |
| `like_padded_char` | a CHAR column while `sql_mode` has `PAD_CHAR_TO_FULL_LENGTH` (deprecated) |
| `like_pattern_charset` | the pattern has characters the collation's character set cannot hold |
| `like_argument` | LIKE on a constant or on a value that is not a string |

Cost: the function is called once per row and DuckDB cannot use it to
skip data, but it runs on DuckDB's threads over columnar data. Measured
on 10 million rows under `utf8mb4_0900_ai_ci` (release build,
`perf/results-2026-12-01-like-ci.txt`): 0.18 to 0.58 s in DuckDB against
2.0 to 3.9 s on InnoDB, results identical. Other conditions of the same
WHERE still prune data as usual.

### String expressions on any collation (since DWL-09 step 2b, 2026-12-01)

A column under a non-binary collation compares, groups and sorts in
DuckDB through its hidden weight column. A string **expression** has no
stored weight; the plugin registers a second function in DuckDB,
`mysql_weight()`, which computes MySQL's weight of each value with the
collation's own code (`strnxfrm`, the same bytes a weight column holds).
So these run in DuckDB with InnoDB's result (TUTORIAL.md section 4.7):

- comparisons with constants or columns, IN (list), BETWEEN:
  `SUBSTRING(name, 1, 3) = 'abc'`, `LEFT(a.name, 2) = b.code`;
- ORDER BY an expression, MIN / MAX of an expression (one table: ties
  between equal values are broken by the primary key, as InnoDB's scan
  meets them);
- GROUP BY an expression; the grouped value shown is one of the
  group's spellings (`duckdb_grouped_spelling = ANY`, the default), or
  with `STRICT` only when each group holds a single spelling, checked in
  the query (otherwise InnoDB answers: MySQL shows the first spelling it
  meets, which depends on its plan);
- simple CASE (`CASE city WHEN 'malaga' THEN ...`), compared as `=`;
- `x IN (SELECT y ...)` and NOT IN, with x and y under the same
  collation (NULLs as MySQL).

The expression itself must be one the plugin translates (SUBSTRING,
LEFT, RIGHT, CONCAT, CONCAT_WS, TRIM, REPLACE, REVERSE, LPAD, RPAD ...;
not UPPER / LOWER). In the DuckDB SQL (`EXPLAIN`, then `SHOW WARNINGS`)
it appears as `mysql_weight(<expression>, <collation number>)`, compared
with the constant's weight, which MySQL computes when the query is
planned.

Stays on InnoDB (with FORCED, an error with the reason):

| Reason | When |
|---|---|
| `grouped_string_value_in_join` | with `duckdb_grouped_spelling = STRICT`: a grouped value shown (column in a join, or expression) whose group holds several spellings equal under the collation (`'Mál'`, `'Mal'`, `'MÁL'`) |
| `in_subquery_collation` | `x IN (SELECT y ...)` with x and y under different collations |
| `weight_expression_charset` | an expression compared under a collation of another character set that cannot hold every character (not utf8mb4) |
| `padded_min_max_in_join` | with `duckdb_grouped_spelling = STRICT`: MIN / MAX of a `_ci` or PAD SPACE string in a join (which equal value comes first depends on the join order) |

Cost: computing the weight row by row costs more than reading a stored
weight column, but stays well ahead of InnoDB. Measured on 10 million
rows under `utf8mb4_0900_ai_ci` (release build,
`perf/results-2026-12-01-string-expr-ci.txt`): 0.43 to 0.68 s in DuckDB
against 2.3 to 5.5 s on InnoDB for comparisons, IN, GROUP BY, ORDER BY
and MIN / MAX of expressions, against 0.085 s for a plain column
compared through its stored weight. Results identical.

### DISTINCT and set operations on any collation (since DWL-09 step 2c, 2026-12-04)

`SELECT DISTINCT` and UNION, INTERSECT, EXCEPT compare rows; a `_ci` or
PAD SPACE string compares by its collation (`'Rome' = 'ROME'`, `'a' =
'a '` under PAD SPACE). They run in DuckDB on the collation keys of the
columns (the weight columns, `mysql_weight()`, the PAD SPACE key), with
MySQL's results (TUTORIAL.md section 4.8):

- `SELECT DISTINCT`, also after GROUP BY, HAVING and aggregates, with
  ORDER BY and LIMIT: DuckDB's `DISTINCT ON` the keys of the select list;
- UNION DISTINCT and UNION ALL in any mix: the rows chained, then one row
  per key up to the last DISTINCT, as MySQL evaluates them;
- INTERSECT and EXCEPT, DISTINCT and ALL, chains of several: the left
  rows with (without) a right row of the same keys, NULLs matching NULLs;
  the ALL forms keep the multiplicities (min of the two counts, the
  difference); the values come from the left query, as in MySQL;
- the spelling a group shows follows `duckdb_grouped_spelling`: ANY (the
  default) one of the group's; STRICT the query runs on InnoDB when a group
  holds several spellings (`grouped_string_value_in_join`).

In the DuckDB SQL (`EXPLAIN`, then `SHOW WARNINGS`) a DISTINCT appears as
`SELECT DISTINCT ON (t0."__w_name") ...`, an INTERSECT ALL as a
`row_number() OVER (PARTITION BY ...)` filtered against a count of the
right rows with `IS NOT DISTINCT FROM`.

### INSTR, LOCATE, POSITION on any collation (since DWL-09 step 2d, 2026-12-04)

INSTR, LOCATE (also with its start position) and POSITION run in DuckDB
under every collation with MySQL's result: on a binary collation
DuckDB's `instr`, otherwise a third function the plugin registers,
`mysql_locate()`, which runs MySQL's own search (the collation's
`strstr`, as `Item_func_locate::val_int()`). The position counts
characters (`INSTR('Straße 5, Köln', 'koln')` is 11: `ß` is one
character, `ö` matches `o` under `_ai_ci`); a start position of 0, a
negative one or one beyond the end gives 0, an empty needle the start
position, NULL gives NULL (TUTORIAL.md section 4.6).

Stays on InnoDB: a start position that is not an integer
(`integer_argument:locate`: MySQL rounds it, and DuckDB might not round
the same way), a column or expression whose character set the
collation's cannot hold (`locate_charset`).

`x COLLATE c` is translated too (since 2026-12-04): the text of `x`, with
`c` for what compares it (`name COLLATE utf8mb4_0900_as_cs = 'José'` is
compared on MySQL's weights under `as_cs`).

### Ranking window functions (since DWL-09 step 1a, 2026-12-04)

ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST and NTILE(n) run in
DuckDB, each printed with its window inline from the window MySQL
resolved (so named windows, `OVER w`, and inheritance, `OVER (w ORDER BY
...)`, need nothing more). The window's keys are those of the query's
GROUP BY and ORDER BY:

- PARTITION BY: the collation key of each item (the weight column, MySQL's
  weight computed in DuckDB, the PAD SPACE key), so `'Paris'`, `'paris'`
  and `'Paris  '` are one partition under a `_ci` PAD SPACE collation;
- ORDER BY: the sort key (weights for `_ci`, ENUM / SET by index), with
  MySQL's NULL placement written out (`NULLS FIRST` ascending, `NULLS
  LAST` descending). Peers (rows RANK, DENSE_RANK, PERCENT_RANK and
  CUME_DIST count as equal) are the rows equal under the collation.

They work over a GROUP BY result (`RANK() OVER (ORDER BY SUM(amount)
DESC)`), in ORDER BY, and in a derived table filtered outside (`WHERE rn =
1`). A frame clause on a ranking function is ignored, by MySQL and DuckDB
alike. NTILE takes a positive integer constant or parameter, as MySQL
requires (TUTORIAL.md section 4.9).

Ties: ROW_NUMBER and NTILE number the rows that tie in the window's ORDER
BY in an order SQL leaves undefined; MySQL and DuckDB may differ there,
as two runs of either may. End the window's ORDER BY with a unique column
when the numbers must be repeatable.

### Aggregates over a window (since DWL-09 step 1b, 2026-12-04)

COUNT, SUM, AVG, MIN and MAX over a window are translated as without one,
each aggregate call of the translation followed by the window: SUM of
integers and DECIMAL exact, AVG of integers and DECIMAL MySQL's exact
division (`sum(x) OVER w` divided by `count(x) OVER w`), FLOAT / DOUBLE
under `duckdb_offload_float_aggregates` as for GROUP BY.

- The frame is printed as MySQL resolved it: ROWS or RANGE, UNBOUNDED
  PRECEDING / FOLLOWING, CURRENT ROW, `n PRECEDING / FOLLOWING` with a
  constant or a parameter (`ROWS BETWEEN ? PRECEDING AND CURRENT ROW`);
  RANGE with an offset needs one numeric ORDER BY item, as in MySQL (a
  DECIMAL offset too). No frame written: the standard's default, the same
  in DuckDB (with ORDER BY from the start of the partition to the current
  row and its peers, without it the whole partition). An empty frame gives
  NULL (COUNT 0).
- After GROUP BY an aggregate of the groups goes inside the window
  (`SUM(SUM(amount)) OVER (ORDER BY day)`, `AVG(SUM(x)) OVER ()`,
  `MAX(COUNT(*)) OVER (...)`), also with joins. The server's plan hands
  the window the aggregate as a column of its temporary table; the plugin
  finds the aggregate again by that column's name.
- MIN / MAX of a `_ci` or PAD SPACE string over a window: equal values
  spelled differently tie; `duckdb_grouped_spelling = ANY` shows one of
  them, `STRICT` refuses (`padded_min_max_in_window`).

### LEAD / LAG, FIRST / LAST / NTH_VALUE, INTERVAL frames (since DWL-09 step 1c, 2026-12-05)

- LEAD / LAG(expr [, offset [, default]]): the offset a non-negative
  integer constant or parameter; the default only for rows beyond the
  partition (a NULL value stays NULL), as in DuckDB's lead / lag; the
  frame does not apply.
- The result type is MySQL's (the type of IFNULL(expr, default)), and
  the expression and the default are converted to it as MySQL converts
  them: numbers to the result's number type (`LAG(int_col, 1, 2.5)` is a
  DECIMAL), DATE to DATETIME at midnight, TIMESTAMP to the session time
  zone, and in a text result numbers and dates as MySQL prints them
  (integers, DECIMAL with its scale, DATE, DATETIME / TIMESTAMP without
  fractional seconds), ENUM / SET values as their text. Refused
  (`window_default_type`): a text result that would hold the text of a
  DOUBLE or of fractional seconds (MySQL prints them its own way), TIME,
  YEAR, BIT mixed with another type.
- FIRST_VALUE / LAST_VALUE / NTH_VALUE(expr, n) over the frame, as in
  MySQL: with ORDER BY and no frame written, up to the current row's last
  peer (LAST_VALUE then gives the last peer, not the partition's last
  row); n a positive integer constant or parameter. RESPECT NULLS and FROM
  FIRST only, as MySQL itself.
- RANGE frames with `INTERVAL n unit PRECEDING / FOLLOWING` on a DATE,
  DATETIME or TIMESTAMP ORDER BY: units YEAR, QUARTER, MONTH, WEEK, DAY,
  HOUR, MINUTE, SECOND, MICROSECOND with an integer count; months clamp to
  the month's end, as MySQL's date arithmetic; a DATE key is compared as a
  timestamp (an INTERVAL of hours on a DATE works as in MySQL); a
  TIMESTAMP in the session time zone (any zone, see "TIMESTAMP columns
  and time zones"). Two-unit intervals (`'1:30'
  HOUR_MINUTE`) and non-integer values (`1.5 DAY`) too, since DWL-09 step
  3b (section "Intervals" below).
- Window functions over a derived table's or CTE's columns, computed ones
  included (`LAG(tot) OVER (...) FROM (SELECT ..., SUM(x) AS tot ...) t`):
  the plan hands them through a temporary table, and the plugin finds the
  derived table's column again.

JSON_ARRAYAGG / JSON_OBJECTAGG over a window wait for the JSON functions
(DWL-09 item 11). A JSON or spatial column in a window's PARTITION BY or
ORDER BY: `json_or_geometry_in_window`.

### TIMESTAMPDIFF (since DWL-09 step 3a, 2026-12-05)

TIMESTAMPDIFF(unit, a, b) as MySQL computes it
(`Item_func_timestamp_diff`): both values as DATETIME (a DATE at
midnight, a TIMESTAMP in the session time zone, a string constant as
MySQL reads it).

- MICROSECOND to WEEK: the difference in microseconds, truncated toward
  zero.
- MONTH, QUARTER, YEAR: complete calendar months from the earlier value
  to the later one, minus one when the later day of month is smaller, or
  the same day at an earlier time; QUARTER and YEAR divide the months;
  the sign at the end. `TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-02-29')`
  is 0, `'2024-03-31'` to `'2025-02-28'` is 10 (DuckDB's own date_diff /
  date_sub give 1 and 11: not used).
- Refused (`timestampdiff_argument`): TIME arguments (MySQL puts them on
  the current date), strings that are not constants.

### BIT_AND / OR / XOR, STD / VARIANCE (since DWL-09 step 6a, 2026-12-07)

- BIT_AND, BIT_OR, BIT_XOR: BIGINT UNSIGNED over the 64 bits of each
  value, as MySQL: a negative integer as its two's complement, a DECIMAL
  rounded half away from zero first, BIT columns as their value; NULLs
  skipped; a group with no value gives 18446744073709551615 for BIT_AND
  and 0 for BIT_OR / BIT_XOR (DuckDB alone would give NULL). Refused:
  DOUBLE arguments, strings (MySQL combines binary strings byte by byte),
  DECIMAL beyond 18 integer digits.
- STD, STDDEV, STDDEV_POP, STDDEV_SAMP, VARIANCE, VAR_POP, VAR_SAMP: DOUBLE
  in both engines, each with its own running algorithm: like SUM / AVG of
  FLOAT / DOUBLE they follow `duckdb_offload_float_aggregates`
  (APPROXIMATE, the default, runs them in DuckDB, the last digits may
  differ; REFUSE keeps them on InnoDB). NULL for no row, and for the
  sample forms with one row, as MySQL.
- Both grouped and over a window, with frames.

### WITH ROLLUP and GROUPING() (since DWL-09 item 5, 2026-12-08)

`GROUP BY ... WITH ROLLUP` and `GROUP BY ROLLUP(...)` as DuckDB's `GROUP
BY ROLLUP(<keys>)`, the keys those of GROUP BY (weights / PAD SPACE keys
for text, so `'b'` and `'B'`, `'x'` and `'x '` roll up together);
`GROUPING(col, ...)` as `grouping()` of the same keys (a bitmask, the
first argument the high bit, as MySQL), in the select list, HAVING and
ORDER BY.

- Without ORDER BY, MySQL's order: keys sorted under the collation (ENUM
  by index), real NULL keys first, each subtotal right after its group,
  the grand total last. With ORDER BY, that order breaks the ties (a real
  NULL group before the grand total).
- ORDER BY a grouped ENUM / SET sorts its string, NULL first in the
  rollup rows (MySQL sorts the rollup's output, where the column is a
  string); ORDER BY another ENUM / SET column is refused
  (`enum_order_in_rollup`).
- Over a join MySQL may copy the joined rows into a temporary table before
  rolling them up (STREAM / MATERIALIZE in `EXPLAIN FORMAT=TREE`); an ENUM
  / SET key then sorts by its index or by its string depending on the
  plan. Such a key is refused (`enum_key_in_rollup_over_join`) unless the
  query's ORDER BY names it. Grouped columns there are NULL in the rollup
  rows as everywhere (fixed 2026-12-08, found by the windmills_htap
  benchmark).
- A rolled-up column is NULL in its subtotal rows; a grouped `_ci` / PAD
  SPACE column shows one spelling (`duckdb_grouped_spelling = ANY`);
  under STRICT a ROLLUP over such a column is refused
  (`grouped_string_value_in_rollup`: the per-group spelling check does
  not reach the subtotal rows).
- Aggregates of every kind, DISTINCT ones included, joins, LIMIT.
- `CUBE(...)` and `GROUPING SETS (...)` (since DWL-09 step 5b,
  2026-12-11): MySQL 9.7 runs them only in a secondary engine (error
  6033, `ER_CANNOT_EXECUTE_IN_PRIMARY`, on InnoDB), so DuckDB is where
  they run; no InnoDB fallback (a refusal is an error). The grouping sets
  are MySQL's own (the GROUP BY elements' set bits), `()` included;
  GROUPING() and the NULLs of rolled-up rows as for ROLLUP. Without ORDER
  BY the rows come in ROLLUP's order extended: for each key in turn,
  `grouping(key)` then the key (collation order, ENUM by index whatever
  the plan, NULLs first). MySQL defines no order of its own here.

### GROUP_CONCAT (since DWL-09 step 6b, 2026-12-07)

GROUP_CONCAT([DISTINCT] expr, ... [ORDER BY ...] [SEPARATOR s]) as MySQL
computes it:

- each row's fields joined as CONCAT's text (integers, DECIMAL with its
  scale, DATE, DATETIME(0), strings); a row with a NULL field is skipped;
  NULL when no row is left;
- ORDER BY with MySQL's keys (collation weights, ENUM by index, NULLs
  first ascending); ties, and no ORDER BY, in the primary key's order when
  the query has one table (InnoDB's reading order in a plain scan); with
  several tables and no ORDER BY, DuckDB's order under
  `duckdb_grouped_spelling = ANY`, refused under STRICT
  (`group_concat_order`);
- DISTINCT compares each field by its collation (`Paris` and `paris` are
  one value under `_ci`) and lists the values in the order of those keys,
  as MySQL's unique tree; where equal values have several spellings, one
  is shown (ANY; STRICT refuses); with ORDER BY on the same fields in one
  direction too. DISTINCT with ORDER BY on other expressions is refused
  (`group_concat_distinct_order`: which row MySQL keeps depends on its
  reading order);
- cut at `group_concat_max_len` bytes on a character boundary, with
  warning 1260 for each cut group (`mysql_group_concat_cut()`); its "Row
  N" counts the values of that group, where MySQL counts the rows of the
  whole statement in its reading order (documented difference).

Refused: result character sets other than utf8mb4 / utf8mb3 / ascii
(MySQL cuts in bytes of that character set), values printed as a DOUBLE
or fractional seconds (as CONCAT). A self-join where the aggregate reads
a column of both copies of the table runs since DWL-09 7c (2026-12-10).
GROUP_CONCAT is not a window function in MySQL.

### Intervals of any unit (since DWL-09 step 3b, 2026-12-06)

DATE_ADD, DATE_SUB, ADDDATE, SUBDATE, TIMESTAMPADD, `d + INTERVAL ...` and
RANGE window frames accept a constant interval of any unit, read by
MySQL's own code (`get_interval_value()`) and added as MySQL adds it:

- two-unit intervals: `'1:30' HOUR_MINUTE`, `'1 2:3:4' DAY_SECOND`,
  `'1-6' YEAR_MONTH`, `'1:02:03.000004' HOUR_MICROSECOND`, negative ones
  (`'-1:30'`);
- non-integer and string values with MySQL's rounding: `1.5 DAY` is 2
  days, `1.5 SECOND` is 1.5 seconds, `'2' DAY` is 2 days;
- YEAR / QUARTER / MONTH / YEAR_MONTH as months (clamped to the month's
  end), DAY / WEEK as days, every other unit as an exact number of
  microseconds; a DATE with a time unit gives a DATETIME, as MySQL;
- a literal, a parameter or a user variable; a NULL interval gives NULL;
- beyond year 9999: NULL with warning 1441, as for one unit.

Refused: an interval MySQL reads with a warning (`INTERVAL 'x1' DAY`:
MySQL raises it for each row, `interval_value_with_warning`), parts beyond
MySQL's limits (`interval_out_of_range`). A column as the interval keeps
the rule of one unit with an integer count.

### MySQL's warnings from queries run in DuckDB (since DWL-09 step 3a)

Where MySQL computes a value with a warning (DATE_ADD beyond year 9999:
NULL and 1441 "Datetime function: datetime field overflow"; more with the
next steps), the query run in DuckDB raises it too:

- the functions the plugin registers in DuckDB record the warning for
  each row, under the DuckDB connection running the statement
  (`mysql_warning()`);
- when the statement ends, the plugin pushes them to the session with
  MySQL's codes and texts: `SHOW WARNINGS` and `@@warning_count` as on
  InnoDB (up to `max_error_count` kept, the rest counted);
- the error log gets one Note line per such statement (the event, not
  each warning), shown with `log_error_verbosity = 3`: `connection N: a
  statement run in DuckDB raised K warnings, as MySQL would (first: ...)`.

Differences: with several warnings their order can differ from InnoDB's
(DuckDB reads rows in parallel); beyond `max_error_count` the warnings
kept can be other rows' (the same total); DuckDB raises a warning once per
row, MySQL each time its plan evaluates the expression (twice per row for
an expression in GROUP BY, measured: 600 warnings on InnoDB, 300 from
DuckDB for 300 rows, 2026-12-07).

### STR_TO_DATE (since DWL-09 step 3c, 2026-12-07)

STR_TO_DATE(str, format) runs MySQL's own parser inside DuckDB
(`mysql_str_to_date()` / `mysql_str_to_time()`, a port of MySQL's
`extract_date_time()` calling MySQL's helpers):

- any format, a constant or a column; the result type MySQL chooses from
  a constant format: DATE with date codes only, TIME with time codes
  only, DATETIME with both, with microseconds when `%f` is used; DATETIME(6)
  for a format that is not a constant;
- MySQL's leniency: one-digit months and days, English month and day
  names (`%M %b %W %a`), `%D` (`5th`), `%r %T %p`, `%j`, week codes `%U %u
  %V %v` with `%X %x`, `%. %@ %#`; trailing text ignored with warning 1292;
- NULL with warning 1411 for a value that does not parse or an impossible
  date, under the session's `sql_mode` (NO_ZERO_IN_DATE, NO_ZERO_DATE,
  ALLOW_INVALID_DATES) as MySQL;
- an integer argument as its digits (`STR_TO_DATE(20240105, '%Y%m%d')`).

Refused: a `sql_mode` without NO_ZERO_DATE or NO_ZERO_IN_DATE for a DATE /
DATETIME result (MySQL would return zero dates, which DuckDB cannot hold:
`str_to_date_zero_dates`; the default mode has both), strings of
character sets other than utf8mb4 / utf8mb3 / ascii / binary
(`str_to_date_charset`: the parser reads bytes).

### When MySQL uses DuckDB: changing the thresholds

With `use_secondary_engine = ON` MySQL plans every query for InnoDB first.
It then tries DuckDB when one of these holds:

1. **The estimated cost** of the InnoDB plan is above
   `secondary_engine_cost_threshold` (server variable, default 100000).
2. **The plan reads a loaded table of at least `duckdb_offload_min_rows`
   rows** (plugin variable, default 1,000,000) by a full table scan, a full
   index scan or a non-unique index lookup, whatever the estimated cost.
   InnoDB's estimates for those plans can be far too low.

If one holds and the plugin can translate the query exactly, it runs in
DuckDB. Otherwise it runs on InnoDB.

See the cost MySQL estimated, and why a query stayed on InnoDB:

```sql
SET SESSION use_secondary_engine = OFF;
SELECT grp, COUNT(*) FROM g GROUP BY grp;
SHOW SESSION STATUS LIKE 'Last_query_cost';        -- e.g. 18775.549000

SET SESSION use_secondary_engine = ON, optimizer_trace = 'enabled=on';
SELECT grp, COUNT(*) FROM g GROUP BY grp;
SELECT JSON_EXTRACT(TRACE, '$**.secondary_engine_not_used') FROM information_schema.OPTIMIZER_TRACE;
-- [{"cost": 18775.5, "reason": "The estimated query cost does not exceed
--   secondary_engine_cost_threshold.", "threshold": 100000.0}]
SET SESSION optimizer_trace = 'enabled=off';
```

Change them where they should apply:

```sql
-- this session
SET SESSION secondary_engine_cost_threshold = 10000;
SET SESSION duckdb_offload_min_rows = 100000;
-- new sessions from now on / also after a restart
SET GLOBAL secondary_engine_cost_threshold = 10000;
SET PERSIST secondary_engine_cost_threshold = 10000;
SET PERSIST duckdb_offload_min_rows = 100000;
-- one query (optimizer hints)
SELECT /*+ SET_VAR(secondary_engine_cost_threshold = 0) */ grp, COUNT(*) FROM g GROUP BY grp;
SELECT /*+ SET_VAR(duckdb_offload_min_rows = 1000) */ grp, COUNT(*) FROM g GROUP BY grp;
SELECT /*+ SET_VAR(use_secondary_engine = FORCED) */ grp, COUNT(*) FROM g GROUP BY grp;
```

- `secondary_engine_cost_threshold = 0`: every query the plugin can
  translate goes to DuckDB, also small ones (each pays about a millisecond
  of DuckDB setup).
- `duckdb_offload_min_rows = 0` disables rule 2.
- A primary key lookup or a short index range is cheap on InnoDB and
  stays there with the defaults.
- `use_secondary_engine = FORCED` skips both rules: DuckDB, or an error
  with the reason.

### DECIMAL results above 38 digits

MySQL declares DECIMAL results up to 65 digits (an aggregate adds about 22
digits, a division more), DuckDB computes up to 38. The plugin computes such
results as `DECIMAL(38, scale)`: exact while the values fit, which is every
realistic case (the integer part can have 38 - scale digits). Statements
where a value could exceed 38 digits (declared above 38, or an exact
division whose scaled dividend could) run in DuckDB first, during
optimization; the result is kept and sent. `duckdb_decimal_overflow`
decides what an overflow does:

| Value | When a value does not fit |
|---|---|
| `FALLBACK` (default) | The query runs on InnoDB: results always identical (with FORCED: an error with the reason). |
| `ROUND` | The query runs again in DuckDB with fewer decimals, and a warning says how many were kept (`DECIMAL results rounded to 3 decimals ...`). Helps when the overflow comes from the scale (exact division); when DuckDB's own arithmetic overflows (a SUM above 38 digits) it is as FALLBACK. |
| `ERROR` | No first run: the statement streams as usual and fails with DuckDB's error, also with ON. |

```sql
SET SESSION duckdb_decimal_overflow = ROUND;
SELECT /*+ SET_VAR(duckdb_decimal_overflow = FALLBACK) */ SUM(amount) / 3 FROM orders;
```

### YEAR, BIT, TIME, ENUM and SET in queries

They are offloaded with MySQL's results; what is not translated is refused
(InnoDB with ON, an error with FORCED):

| Type | Offloaded | Refused |
|---|---|---|
| YEAR | comparisons (constants as MySQL reads them: `y = 5` is 2005, `y = '0'` 2000, `y = 0` 0000), GROUP BY, ORDER BY, MIN/MAX; arithmetic on a YEAR column and on YEAR() (`y + 1`, `YEAR(d) - YEAR(e)`, `/`, `DIV`, `%`, unary minus; subtraction below 0, see below); CAST to SIGNED, UNSIGNED, DECIMAL, DOUBLE, CHAR and CONCAT; a YEAR column of a set operation (since DWL-09 7a, 2026-12-09); a YEAR column is shown `0000` (also as text: `CAST(y AS CHAR)`, `CONCAT(y, '')`), an expression such as `MAX(y)` or `YEAR(d)` as `0`, as MySQL does | string contexts (`LIKE`, `IF(..., y, 'x')`), `CAST(... AS YEAR)` |
| BIT | comparisons with numbers and `b'..'` / `0x..` literals, `b + 0`, MIN/MAX (sent as bytes), GROUP BY, ORDER BY | `b64 + 1` (may pass 2^64-1), `b + 0.5`, `HEX(b)`, `BIN(b)`, string contexts |
| TIME | comparisons with TIME columns and constants (`'12:30:45'`, `123045`, `'1 02:00:00'`, `12.5` converted to TIME as MySQL does), BETWEEN, IN, GROUP BY, ORDER BY, MIN/MAX, COUNT(DISTINCT); negative values and more than 24 hours | SUM/AVG and `t + 0` (MySQL uses the number HHMMSS), comparison with DATETIME, `HOUR()` and other functions, TIME expressions in the result (`IFNULL(t, ...)`) |
| ENUM, SET | string comparisons with the column collation (`e = 'MEDIUM'` on `_ci`), IN, BETWEEN, LIKE (every collation), MIN/MAX (by string, as MySQL), GROUP BY, COUNT(DISTINCT); `ORDER BY e` sorts by the element position (also for a column of a derived table or CTE, since 2026-12-11), `e = 2`, `e + 0`, `s * 2` use the index / bitmask; simple CASE (`CASE e WHEN 'industry' THEN ...` compares the text under the collation, `CASE e WHEN 3 THEN ...` the index; since DWL-09 7b, 2026-12-09) | SUM, `FIND_IN_SET`, `CONCAT`, ORDER BY an ENUM computed by an expression in a derived table (`MIN(e)`), the existing collation rules (DISTINCT on `_ci` and PAD SPACE), a simple CASE mixing string and number WHEN values, an ENUM / SET as a CASE result |

Unsigned arithmetic (`+`, `*`) is offloaded only when it cannot leave
0..2^64-1 (unsigned columns and non-negative constants whose largest values
keep the result within 64 bits); otherwise MySQL may raise error 1690 on
rows DuckDB evaluates differently, so it is refused.

Unsigned subtraction (an operand unsigned: an unsigned column, YEAR,
YEAR(); since DWL-09 7a, 2026-12-09) runs in DuckDB with a range check.
MySQL raises error 1690 when the result is below 0, on the rows it
evaluates; DuckDB may evaluate other rows (filters in another order). On a
row out of range DuckDB stops: with `use_secondary_engine = ON` the
statement runs on InnoDB, which answers as MySQL (the error, or the rows if
MySQL never reaches that row); with FORCED it is a refusal
(`unsigned_out_of_range`); a statement that can only run in DuckDB (FULL
scope on a history table) fails with error 1690 and MySQL's text of the
expression. The checked statement runs to the end before its first row is
sent, as for the grouped spelling check.

### TIMESTAMP columns and time zones (since DWL-09 item 4, 2026-12-10)

A TIMESTAMP is stored in UTC, in InnoDB and in the copy. Date functions
(`DATE(ts)`, `HOUR(ts)`, `DATE_FORMAT(ts, ...)`, `TIMESTAMPDIFF`,
`DATE_ADD`, `CAST(ts AS DATE)`, `GROUP BY DATE(ts)`) read it in the
session time zone, as MySQL does:

- UTC and fixed offsets (`'+05:30'`, SYSTEM on a UTC system zone): the
  offset added in DuckDB;
- named zones and a SYSTEM zone with daylight saving (`'Europe/Rome'`,
  `CET`): MySQL's own conversion run in DuckDB (`mysql_local_time()`,
  the zone's `gmt_sec_to_TIME()`), so the result follows the zone tables
  loaded into MySQL (`mysql_tzinfo_to_sql`), transitions and leap seconds
  included, not DuckDB's own time zone data. About 10 to 15% slower than
  a fixed offset (1.4 M rows, `GROUP BY DATE(ts), HOUR(ts)`: 0.09 s
  against 0.08 s; InnoDB 1.37 s, release build).

`TIMESTAMPDIFF` across a change of the clocks counts wall-clock time, as
MySQL does (`mysql-quirks.md`).

### Live data or full history (`duckdb_history_scope`)

`duckdb_history_scope` decides what queries run in DuckDB see in history
tables: `LIVE` (default, the rows InnoDB has: archived rows are filtered out)
or `FULL` (also the archived rows). `FULL` requires the
`DUCKDB_HISTORY_READER` privilege, registered by the plugin; no account has
it until granted, root included:

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO 'analyst'@'%';
SET SESSION duckdb_history_scope = FULL;
SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ ...;   -- per query
```

Without the privilege `SET` fails with error 1227; the hint gives a warning
and is ignored.

> [!WARNING]
> **On a replica the GRANT must run on the replica itself, with
> `SET sql_log_bin = 0`.** A source without the plugin does not know the
> privilege, so it cannot come through replication, and a GRANT written to
> the replica's binary log is an errant GTID. Why: section 2, "Replicas".

Under FULL a query that reads a history table never runs on InnoDB (which
has only the live rows): the `duckdb_guard` plugin, loaded with the engine,
sends it to DuckDB whatever its cost, or stops it with an error: with
`use_secondary_engine=OFF`, for a statement that is not a SELECT (INSERT ...
SELECT, CREATE ... SELECT, and every UPDATE, DELETE or TRUNCATE of a history
table or reading one: they first read the rows to change, and InnoDB has
only the live ones; FULL is a read scope, change rows under LIVE; a plain
INSERT is not affected), when DuckDB cannot
run it (the error gives the reason), with `duckdb_enable=OFF`, or when the
copy is stale. FULL cannot be set while the guard is disabled.

```sql
SET SESSION duckdb_history_scope = FULL;
SELECT COUNT(*) FROM orders_h;          -- live + archived, or an error
SHOW GLOBAL STATUS LIKE 'duckdb_guard%';   -- forced, rejected
```

---

## 7. Check the plan (EXPLAIN)

```sql
SET SESSION secondary_engine_cost_threshold = 1000;
EXPLAIN FORMAT=TREE SELECT grp, SUM(amount) FROM g GROUP BY grp;
-- -> ... in secondary engine DUCKDB          runs in DuckDB
SHOW WARNINGS;
-- Note 1003  Query is executed in secondary engine; the actual query plan may diverge ...
-- Note 3877  DuckDB SQL: SELECT CAST(t0."grp" AS BIGINT), ... FROM lake."db"."g" AS t0 GROUP BY t0."grp"
-- Note 3877  DuckDB plan (1/4): ╭─ Hash Group By ...   (DuckDB's own plan, the one that runs)

EXPLAIN FORMAT=TREE SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
-- an InnoDB plan (no DUCKDB): refused (unsupported_function:upper), runs on InnoDB
-- with FORCED: EXPLAIN fails with the reason (error 3877)
```

`in secondary engine DUCKDB` in the plan means the query runs in DuckDB. The
plan lines are MySQL's; DuckDB makes its own plan from the generated SQL,
shown in the notes (`SHOW WARNINGS`, long text split in numbered notes).
EXPLAIN ANALYZE is not available for secondary engines (error 1235). The
generated SQL (or the reason for refusing) is also in the optimizer trace:

```sql
SET optimizer_trace = 'enabled=on';
SELECT grp, SUM(amount) FROM g GROUP BY grp;
SELECT TRACE FROM information_schema.OPTIMIZER_TRACE\G   -- "duckdb_offload": {"sql": ...}
```

The session counter `Secondary_engine_execution_count` also counts the
queries sent there.

---

## 8. Delete rows: plain and with purge

### Plain DELETE

```sql
DELETE FROM orders   WHERE id = 7;   -- classic: removed from DuckDB too
DELETE FROM orders_h WHERE id = 7;   -- history: the row is a real delete, removed
                                     -- from DuckDB too (no archived row)
```

A plain DELETE is a correction (the row should not exist), so it is applied as
a delete everywhere. UPDATE is applied as is, also on history tables.

### DELETE with purge (history tables)

A purge removes old rows from InnoDB while DuckDB keeps them as archived rows.
The transaction must carry the GTID tag `duckdb_avoid_purge`:

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM orders_h WHERE created_at < '2025-01-01';
SET gtid_next = 'AUTOMATIC';
```

- In DuckDB the rows stay, with `__archived_at` set to the commit time of the
  purge; queries on live data skip them.
- Privileges: `TRANSACTION_GTID_TAG` plus one of `SYSTEM_VARIABLES_ADMIN`,
  `SESSION_VARIABLES_ADMIN` or `REPLICATION_APPLIER`; requires `gtid_mode=ON`.
- The tag applies to the whole transaction: put only the purge in it. On a
  classic table a tagged DELETE is a normal delete.
- A row purged and inserted again with the same key: the old version stays
  archived, the new one is live.
- Large purges are fine: transactions larger than `duckdb_apply_batch_max_rows`
  (or `duckdb_apply_batch_max_bytes`) are applied in pieces inside one
  DuckDB transaction.
- The tag is always `duckdb_avoid_purge` (fixed, not configurable).
- The tag affects only the transactions of the session that set it: other
  connections deleting at the same time are not purges (`gtid_next` is a
  session variable, and every transaction has its own GTID in the binary
  log).
- It stays in effect in that session until `gtid_next` is set back to
  `AUTOMATIC`: do that right after the purge, or a later business delete in
  the same session would be archived instead of deleted.
- A purge that forgets the tag is a plain delete: the rows are removed from
  DuckDB too.

Counters: `duckdb_apply_purge_transactions` and `duckdb_apply_archived_rows`.

To see it applied (testing): `SET GLOBAL duckdb_apply_debug_log = ON;` and the
error log shows `... deleted=0 archived=N ...; DuckDB now L live, A archived`.

### Delete or update archived rows (`duckdb_history_delete`, `duckdb_history_update`, DWL-08)

Archived rows exist only in the DuckDB copy: no DML reaches them. Three
functions, available as soon as the plugin is loaded (delete and count
since 2026-11-28, update since 2026-11-29), change them with MySQL's
semantics:

Errors of these functions (and of `duckdb_check_copy`) come back as
`ER_UDF_ERROR`: `<function> UDF failed; <reason>`.

```sql
-- how many rows a DELETE or UPDATE would change; nothing changes
SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- delete them in this server's copy
SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
-- -> request 7: 1520 rows deleted
-- correct a historical flag
SELECT duckdb_history_update('UPDATE shop.orders_h SET obsolete = 1, note = ''migrated'' WHERE created_at < ''2021-01-01''', FALSE);
-- -> request 8: 4310 rows updated
```

- The statements: `DELETE FROM [db.]table WHERE <condition>` and
  `UPDATE [db.]table SET col = <value> [, ...] WHERE <condition>`, one
  table, no alias, ORDER BY, LIMIT, subquery or second statement. A
  statement without WHERE, or with a constant one (`WHERE 1 = 1`), is never
  executed.
- UPDATE values are constants (`SET flag = 1`, `SET note = 'x'`, `SET d =
  '2020-02-29'`, `SET c = NULL`), not expressions of the row (`SET a = b`).
  Each value is converted as MySQL converts it into the column and stored
  exactly as a load stores it (collation weight, ENUM / SET index, CHAR
  without trailing spaces, TIMESTAMP in the session time zone, TIME,
  DECIMAL). A value MySQL would only accept with a warning (out of range,
  truncated, NULL in a NOT NULL column) is refused. The primary key and
  generated columns cannot be set; each column once.
- The WHERE is translated by the offload translator in the caller's session
  settings (`sql_mode`, `time_zone`, character sets) and **with the
  caller's privileges**: collations, PAD SPACE, dates behave as in InnoDB,
  and anything the offload cannot translate exactly is refused with its
  reason.
- Second argument `force`: FALSE changes archived rows only (the copy stays
  identical to InnoDB for LIVE queries). TRUE also changes live rows of the
  copy: then the copy is `DIVERGED` (`INFORMATION_SCHEMA.DUCKDB_TABLES`),
  its queries run on InnoDB (`ON`) or fail with `diverged:` (`FORCED`), and
  `ALTER TABLE ... SECONDARY_LOAD` (resync, history kept) brings it back.
- Local (default): only this server's copy changes, nothing goes to the
  binary log. Run it on each server (replicas too, also with
  `super_read_only`), one at a time: you can stop, or undo, after the
  first.
- Replicated (third argument TRUE, since 2026-11-29): every server with
  the plugin and a copy of the table applies it, in binary log order:

  ```sql
  SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE, TRUE);
  -- -> request 10: 1520 rows deleted (replicated)
  ```

  The request is written as a row of `__duckdb.history_requests` (InnoDB,
  created at the first use) by a plugin session, in a transaction of its
  own with its own GTID; each server's binlog applier, the source's
  included, applies it with the source's translation (the rows and the
  new values as DuckDB SQL), in one DuckDB transaction with its applied
  position. The function waits for this server's applier and returns what
  it did here; after `duckdb_history_request_wait_timeout` seconds (default
  300) it returns `request pending (replicated): ... (REQUEST_KEY <key>)`
  instead: the request is in the binary log and is applied when the
  applier gets there (KILL QUERY also ends the wait, not the request). Run
  it on the
  source: refused with `sql_log_bin = 0`, `read_only` /
  `super_read_only` or without the binary log. Replicas need
  `log_replica_updates = ON` (the default), since their applier reads
  their own binary log. A server whose copy is missing records the request
  as `failed: ...` and goes on. Each server keeps its own undo and its own
  request ids (`GTID` in `DUCKDB_HISTORY_REQUESTS` links them).
  `__duckdb` is written by the plugin only: INSERT and UPDATE by users are
  refused; deleting old rows is allowed.
- Privileges: `DUCKDB_HISTORY_ADMIN` plus DELETE (`duckdb_history_delete`)
  or UPDATE (`duckdb_history_update`) on the table (`duckdb_history_count`:
  SELECT); the WHERE and the values need what the same SELECT would need.
- Refused inside a transaction (`BEGIN`, `autocommit = 0` with an open
  transaction): the change is not part of it and cannot roll back with it.
- Before it runs it waits until the binlog applier has applied the binary
  log up to now (at most `duckdb_history_request_wait_timeout` seconds,
  default 300; then an error, nothing changed), then runs under the
  applier's lock in one DuckDB transaction with its record.
- Arguments must be constants; in `SELECT ... FROM t` the request runs once.
- Each request is recorded: `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`
  (id, mode, table, force, rows and live rows changed, who, when, the
  statement); counters `duckdb_history_requests`,
  `duckdb_history_request_rows`, `duckdb_history_request_failures`.
- **Undo, only on tables that ask for it** (since 2026-11-29). A table
  with `"history_undo_days": N` (section 3) keeps N days (at most
  `duckdb_history_undo_max_retention_days`, default 1) to undo its history
  requests on the server where they ran:

  ```sql
  ALTER TABLE shop.orders_h SECONDARY_ENGINE_ATTRIBUTE =
    '{"retain_history": true, "history_undo_days": 1}';   -- no reload of the copy
  SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE created_at < ''2020-01-01''', FALSE);
  -- -> request 9: 1520 rows deleted; undo possible for 1 day(s): SELECT duckdb_history_undo(9)
  SELECT duckdb_history_undo(9);          -- the rows are back
  SELECT duckdb_history_undo_purge(9);    -- or: final now, the rows are gone
  ```

  - A delete with undo marks the archived rows instead of deleting them
    (hidden column `__deleted_by`); every query hides marked rows. An
    update keeps the changed columns' old values. Nothing is copied.
  - Live rows changed with `force` are never undoable (InnoDB has them: a
    reload restores them).
  - Requests on a table are undone newest first.
  - When the window ends the binlog applier makes the request final (the
    marked rows deleted, the old values dropped), when it is idle, about
    once an hour; `duckdb_history_undo_purge` does it at once.
  - `SET SESSION duckdb_history_undo = OFF` keeps no undo for this
    session's requests even on such a table (legal erasure: the data must
    really go); the result, the record (`UNDO_MODE = skipped (session)`)
    and the error log say so.
  - A DDL that reloads the copy, a resync / reattach and an unload make
    the pending requests final first (`final (DDL)`).
  - Cost: during a window FULL queries of that table hide the marked rows:
    measured +3% to +14% when the deleted rows sit together (a delete by
    date or key range), up to about +30% when they are scattered over the
    whole table; nothing outside the window, nothing on LIVE queries,
    nothing on tables without the attribute (DWL-08, Performance).

---

## 9. Rename tables and columns, other DDL

DDL on a table with `SECONDARY_ENGINE = duckdb` is never refused, locally or
through replication. The applier brings the copy in line when it reads the
statement in the binary log:

| Statement | What happens to the copy |
|---|---|
| `RENAME TABLE a TO b` (also across schemas), `ALTER TABLE a RENAME TO b` | renamed, data and history kept |
| `ALTER TABLE ... ADD COLUMN c ... DEFAULT <constant>`, `DROP COLUMN`, `RENAME COLUMN x TO y`, `CHANGE x y` or `MODIFY` that keep the type, in any combination | **changed in place** (ALTER TABLE in DuckDB, no reload; see below) |
| `ALTER TABLE ... MODIFY/CHANGE` with another type, nullability or collation, `ADD COLUMN` with a computed value (auto_increment, `CURRENT_TIMESTAMP`, an expression, a generated column, `NOT NULL` without a default), `CONVERT TO`, primary key change, `TRUNCATE`, `DROP PARTITION` | refreshed from InnoDB (archived rows kept and converted to the new types; renamed columns keep their values; rows purged between the DDL and the refresh read back from the binary log and kept as archived rows) |
| `ADD/DROP INDEX`, `COMMENT`, `ALGORITHM`, `SET DEFAULT`, `ADD` / `REORGANIZE` / `COALESCE PARTITION` and other index, partition layout or option changes | nothing (the rows do not change; the copy has no partitions) |
| `DROP TABLE`, `SECONDARY_ENGINE = NULL` | section 4 / 5 |

```sql
RENAME TABLE orders TO orders_old;            -- log: DuckDB copy ... renamed to shop.orders_old
ALTER TABLE orders_h RENAME COLUMN amount TO total;
-- log: changed shop.orders_h in place (1 column change) ... / ... changed in place after DDL
ALTER TABLE orders_h MODIFY total DECIMAL(14,2);
-- log: refreshed shop.orders_h in the lake ... / ... refreshed after DDL
SHOW GLOBAL STATUS LIKE 'duckdb_apply_ddl%';  -- in place, refreshes, renames, deferred, failures
```

A refresh of a **history** copy keeps the rows purged between the DDL and
the refresh's load (when the applier is behind, or a refresh waits for a
`RENAME TABLE`): they are no longer in InnoDB, so the load reads the purge
transactions of the table back from the binary log and adds their rows as
archived rows, with their last values (error log: `... rows purged since
the DDL kept as archived rows`). Those binary logs must still exist: if
one was purged, the refresh fails and the copy becomes stale (its archived
rows are kept; section 5).

### Column changes in place

A refresh reloads the whole table (on the applier's refresh worker since
DWL-11 11c-2; the other tables keep being applied). A column change (DWL-11
11d) is applied to the copy with
ALTER TABLE in DuckDB instead, in one DuckDB transaction with the registry,
in a fraction of a second whatever the table size, when the copy allows it:
the copy's column definitions, recorded at its load, with the statement's
changes must give exactly the table's columns now (names, types,
nullability, collation, ENUM / SET values, primary key). The hidden weight
and ENUM index columns follow their column; the existing rows get the
column's default, as InnoDB gives them; the archived rows of a history copy
keep NULL, as a refresh gives them. Anything else is a refresh, as before:
in particular when the applier is behind and the table has changed again
since the statement (the refresh then brings it to the current
definition). A copy loaded before this version has no recorded
definitions: its first column change is a refresh, the next ones can be
in place. `duckdb_apply_ddl_in_place` counts them; pending history
requests on the table become final, as with a refresh (section 8).

### The statement after a DDL waits for the refresh

With `duckdb_ddl_wait_refresh = ON` (default), after a DDL on a table with a
copy the session's **next statement** waits until the applier has brought
the copy in line (refresh, rename). The DDL itself returns at once: it
holds the table's metadata lock until the server answers, and the refresh
needs that lock. Whatever the session runs after the DDL sees the copy in
DuckDB; scripts need no waiting loop.

```sql
ALTER TABLE orders ADD COLUMN channel VARCHAR(10) NOT NULL DEFAULT 'web';
SELECT channel, COUNT(*) FROM orders GROUP BY channel;   -- waits, then runs in DuckDB
```

While it waits, the session shows the progress (any other session can look):

```sql
SHOW PROCESSLIST;
-- State: Waiting for DuckDB copy refresh of shop.orders: 2400000 of about 5000000 rows (48%), 35 s
SELECT TABLE_NAME, STATE, REFRESH_ROWS_DONE, REFRESH_ROWS_TOTAL
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES WHERE STATE = 'REFRESHING';
-- Performance Schema stages, with WORK_COMPLETED / WORK_ESTIMATED
-- (enable stage/duckdb/% and the events_stages_current consumer):
SELECT EVENT_NAME, WORK_COMPLETED, WORK_ESTIMATED
  FROM performance_schema.events_stages_current WHERE EVENT_NAME LIKE 'stage/duckdb/%';
```

- `duckdb_ddl_wait_refresh_timeout` (seconds, 0 = until done) limits the
  wait; `KILL QUERY` stops it. The DDL is committed either way: until the
  refresh is done, queries on the table run on InnoDB (under
  `duckdb_history_scope = FULL` they wait). The error log records a wait
  that took 1 s or more, or that stopped.
- `SET SESSION duckdb_ddl_wait_refresh = OFF` before a series of DDL
  statements skips the waits (each refresh still happens).
- A DDL on a table without a copy, and index-only changes, cause no wait
  worth noting (nothing to refresh).
- DML needs nothing similar: an offloaded query already waits for the
  session's last commit (`duckdb_offload_wait_applied`, section 6).
- `SECONDARY_LOAD` shows its own progress in the same places (stage
  `stage/duckdb/copy load`).

Notes:

- A refresh reloads the whole table from InnoDB. It runs on the applier's
  refresh worker (DWL-11 11c-2, one refresh at a time, in the order of the
  DDL): the applier goes on with the other tables meanwhile, and skips the
  table's own changes, which the refresh's load contains (it blocks
  writes to the table until its position is recorded). Until it is done
  the table is `REFRESHING` (also while queued): queries on it run on
  InnoDB (refusal `table_refreshing`; `use_secondary_engine = FORCED`:
  error "The DuckDB copy is being refreshed after a DDL"), under
  `duckdb_history_scope = FULL` they wait up to
  `duckdb_offload_wait_timeout_ms`, history requests wait up to
  `duckdb_history_request_wait_timeout`, and a later DDL on the same table
  is applied after it. A refresh not finished at a stop or a crash runs
  again at the next start. `duckdb_apply_refresh_queue` counts the
  refreshes queued or running. Column changes in place and attribute
  changes run on the applier itself (they are short); a column change the
  copy cannot take in place is queued as a refresh.
- If the table was renamed again before the applier read the first statement
  (an online schema change tool: ALTER, then RENAME), the refresh is deferred
  to that rename (`duckdb_apply_ddl_deferred`).
- If a copy cannot follow a DDL (no primary key any more, unsupported type, an
  archived value that cannot be converted, `retain_history` removed), it is
  marked stale, the error log says why, `duckdb_apply_ddl_failures` grows, and
  the applier goes on with the other tables. Removing `retain_history` by DDL
  is always refused (the archived rows would be lost).
- A stale copy is detached: DDL never refreshes it (a RENAME still renames
  it). It comes back only with an explicit SECONDARY_LOAD: a classic table
  needs SECONDARY_UNLOAD first, a history table is reattached after the
  structure check.
- To give a history to a table under a new name when the old table is gone,
  see `adopt_history_from` (section 5).

---

## 10. Monitoring and troubleshooting

### Which tables are in the lake

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, STATE, RETAIN_HISTORY, PRIMARY_KEY
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES ORDER BY 1, 2;
```

One row per copy in the lake (the plugin's registry,
`lake.__mysql.tables`):

| Column | Content |
|---|---|
| `TABLE_SCHEMA`, `TABLE_NAME` | the MySQL table (after a RENAME TABLE, the new name once the applier has read it) |
| `STATE` | `LOADED` (kept current by the applier), `REFRESHING` (its refresh after a DDL is queued or running on the applier's refresh worker; queries run on InnoDB), `STALE` (kept but no longer updated: the history copy of a dropped table, or a refresh after DDL that failed; see the error log), `REFRESH_PENDING` (a refresh waits for a later RENAME), `DIVERGED` (kept current, but `duckdb_history_delete` with force removed live rows: not offloaded until `SECONDARY_LOAD` again, section 8) |
| `RETAIN_HISTORY` | `YES` for history tables |
| `PRIMARY_KEY` | primary key columns, `a, b`; NULL for copies loaded before the key was recorded (the applier fills it) |
| `WEIGHT_COLUMNS` | columns with a hidden weight column (non-binary collations, section 6); NULL if none or loaded before weights |
| `LOAD_BINLOG_FILE`, `LOAD_BINLOG_POSITION`, `LOAD_GTID_SET` | binary log position and GTID set at load time: the applier skips what the load already contains |
| `REFRESH_ROWS_DONE`, `REFRESH_ROWS_TOTAL` | while `REFRESHING`: rows copied so far and InnoDB's estimate of the total; NULL otherwise |
| `HISTORY_UNDO_DAYS` | the table's `history_undo_days` (0: no undo; capped at the global maximum) |
| `APPLY_LAG_SECONDS` | the copy's apply lag (DWL-11 11f): age of the oldest transaction committed in MySQL that changed this table and is not in DuckDB yet; 0 when the table has nothing pending, even while the applier commits other tables. The binary log the applier has not read yet counts for every table (its tables are unknown), so the value is never lower than the real lag. `REFRESHING` / `REFRESH_PENDING`: age of the DDL whose refresh is queued or running. NULL: applier stopped or in error, `STALE`, or a refresh queued again at a restart (the DDL's time is not kept). |
| `APPLIED_ROWS` | rows the applier wrote in the copy since the server started (deletes, archive marks, inserts: an UPDATE counts 2), as `duckdb_apply_rows_written` for all tables |

Tables with `SECONDARY_ENGINE=duckdb` that are not loaded have no row; a
`STALE` row whose table no longer exists is a history copy waiting for a
reattach or `duckdb_discard_stale_copy` (section 4, "Delete a history table and its history"; reattach: section 5). The table is empty while
the lake is closed (`duckdb_enable=OFF`) and for accounts without the
`PROCESS` privilege (as InnoDB's INFORMATION_SCHEMA tables).
`INFORMATION_SCHEMA.TABLES` shows the same for one table in `CREATE_OPTIONS`
(`SECONDARY_LOAD="1"`), without the state.

### Check a copy against InnoDB (`duckdb_check_copy`, DWL-10)

```sql
SELECT duckdb_check_copy('sales.orders');   -- or 'orders' in the current database
-- sales.orders: identical, 4 rows in InnoDB and in the copy at binlog.000012:4711
```

The function compares the copy with InnoDB row by row and answers in one
line. It waits for the applier to reach the end of the binary log, blocks
writes on the table while it reads it (as SECONDARY_LOAD does: a large
table blocks its writers for the whole scan), copies InnoDB's rows into a
DuckDB temporary table with the conversion the load uses, and compares both
ways (`EXCEPT ALL`): every column, NULLs, DECIMAL digits, the weights of
non-binary collations, ENUM and SET values. Other tables and the applier
are not stopped.

| Answer | Meaning |
|---|---|
| `identical, N rows in InnoDB and in the copy at <file>:<pos>` | nothing to do |
| `... (M archived rows not compared)` | a history copy: only live rows have an InnoDB counterpart |
| `DIFFERENT, ...; X InnoDB rows missing or different in the copy (first key K), Y copy rows not in InnoDB (first key K)` | the copy is wrong; the error log has the same line |
| `the binlog applier is refreshing the copy after a DDL: nothing compared ...` | the applier reached a DDL on the table while the check waited; its refresh needs the table, so the check stops: run it again when the refresh is done |
| `the copy is not in use (being refreshed after a DDL): nothing to compare` | the copy's refresh after a DDL is queued or running (DWL-11 11c-2): run the check again when the table is `LOADED` |

Refused inside a transaction, without the SELECT privilege on the table, on
a table without a copy, and while the lake is closed. Repair a `DIFFERENT`
copy: a classic copy with `SECONDARY_UNLOAD` and `SECONDARY_LOAD`; a
history copy with `SECONDARY_LOAD` (the resync of section 5 keeps the
archived rows). Then run the check again, and report the case: a
difference is a bug.

### After a crash

Nothing to do: at the restart the applier goes on from the position stored
in the repository in the same DuckDB transaction as the data, so a batch is
applied whole or not at all, and never twice. A SECONDARY_LOAD interrupted
by the crash leaves no copy (its build table, `<table>__duckdb_build`, is
dropped when the lake opens, with a note in the error log): run it again. A
refresh after DDL interrupted by the crash runs again at the restart, once
the server accepts internal statements. Tested by killing mysqld at every
step of a batch, a large transaction, a load and a history request
(`crash_*` MTR tests), and by `crash_loop.sh` in windmills_htap (kill -9
under load, then `duckdb_check_copy` on every table).

When the lake opens, DuckDB first replays its WAL (the commits since the
last checkpoint): with `duckdb_checkpoint_threshold` at 256 MiB, a few
seconds at most (about 60 MB/s measured).

To check after any crash: `SELECT duckdb_check_copy('<db>.<table>')` for
the tables that matter, once `DUCKDB_TABLES` shows them `LOADED`.

### History requests (`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`)

```sql
SELECT ID, KIND, TABLE_SCHEMA, TABLE_NAME, FORCE_LIVE, ROWS_CHANGED,
       LIVE_ROWS_CHANGED, STATE, REQUESTED_BY, REQUESTED_AT
  FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS ORDER BY ID;
```

One row per `duckdb_history_delete` / `duckdb_history_update` applied on
this server (section 8), from `lake.__mysql.history_requests`: `MODE`
(`local`, `replicated`), `KIND` (`DELETE`, `UPDATE`), the table, `FORCE_LIVE`, `ROWS_CHANGED` and
`LIVE_ROWS_CHANGED` (live rows changed with force: the copy became
`DIVERGED`), `STATE` (`done`, `undone`, `final`, `final (purge)`,
`final (DDL)`, `final (reload)`, `final (unload)`, `final (undo removed)`,
`failed: <reason>`), `UNDO_MODE` (`table`, `skipped (session)`, `none`,
`none (live rows)`), `UNDO_UNTIL` (end of the undo window; NULL without
undo), `REQUESTED_BY` (user@host), `REQUESTED_AT`,
`STATEMENT` (as written), `GTID` and `REQUEST_KEY` (replicated requests:
the request's transaction and the source's key, the same on every server;
the `ID` is each server's own).
Needs the PROCESS privilege, like
`DUCKDB_TABLES`.

### Reading the lake while MySQL is down

The copies are a native DuckDB database file, `repository.duckdb`, in
`duckdb_data_path` (default `<datadir>/duckdb_data`). With MySQL stopped,
DuckDB itself can read it. Use `duckq` (`project_duckdb/tools/duckq.c`),
built from the same DuckDB libraries as the plugin, so the versions match
(DuckDB v2.0.1):

```bash
B=/opt/mysql_source/percona-server-9.7-build          # the build directory
L=$B/extra/duckdb/install/lib
clang++-21 -x c /opt/mysql_source/percona-server/project_duckdb/tools/duckq.c -x none \
  -I$B/extra/duckdb/install/include -o ~/duckq \
  -Wl,--start-group $(ls $L/lib*.a) -Wl,--end-group -lpthread -ldl
```

Each argument after the database is one SQL statement; results are
tab-separated:

```bash
LAKE=/path/to/datadir/duckdb_data
A="ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY)"
~/duckq :memory: "$A" \
  "SELECT schema_name, table_name FROM duckdb_tables() WHERE database_name = 'lake' ORDER BY 1, 2" \
  "SELECT db, tbl, state, retain_history FROM lake.__mysql.tables"
~/duckq :memory: "$A" \
  "SELECT region, COUNT(*) FROM lake.shop.orders WHERE \"__archived_at\" IS NULL GROUP BY region"
~/duckq :memory: "$A" \
  "COPY (SELECT * FROM lake.shop.orders) TO '/backup/orders.parquet' (FORMAT parquet)"
```

Export from a running server (to Parquet or CSV) and import of history
from Parquet, CSV or JSON files are planned (DWL-14, requirements 6 and
7); until then the copy is exported with mysqld stopped, as above.

What to know when reading the tables:

- **Names:** MySQL schema `db`, table `t` is `lake.db.t`. The registry of
  copies is `lake.__mysql.tables`.
- **History tables:** the column `__archived_at` is NULL for live rows and
  holds the purge time for archived rows. `WHERE "__archived_at" IS NULL`
  gives what InnoDB has.
- **Hidden columns:** `__w_<col>` holds MySQL's sort weight (BLOB) for
  collations DuckDB cannot compare. `__n_<col>` holds the ENUM index or SET
  bitmask.
- **Values as stored:**
  - Strings: UTF-8, CHAR without trailing spaces.
  - TIMESTAMP: in UTC.
  - TIME: signed microseconds (`t / 1000000` gives seconds).
  - YEAR and BIT: numbers.
  - ENUM and SET: their string value.
- **Read only:** always attach with `READ_ONLY`. A change made outside MySQL
  is not in InnoDB and is not known to the applier, so the copy would no
  longer match.
- **MySQL must be stopped:** while it runs, mysqld holds a lock on the
  lake file and the attach fails with `Could not set lock on file ...
  Conflicting lock is held in .../mysqld`. To read while MySQL runs, query
  through MySQL (`use_secondary_engine = FORCED`), or copy the whole
  `duckdb_data` directory while MySQL is stopped and read the copy.
- **Other DuckDB clients:** a DuckDB CLI or Python package also works if
  its DuckDB version matches the plugin's (v2.0.1, the `extra/duckdb/duckdb`
  submodule). A different version may refuse the file or, worse, upgrade
  it.

### A query running in DuckDB

While DuckDB computes an offloaded query's first rows (during MySQL's
optimization: the joins, aggregations and sorts happen there), SHOW
PROCESSLIST shows "DuckDB: running the query (until its first rows)" and
the Performance Schema stage `stage/duckdb/running query in DuckDB`
(2026-11-26; before, MySQL's last own stage stayed, for example "Creating
tmp table"). KILL QUERY stops DuckDB.

### Status variables

For PMM / Grafana: a dashboard and custom queries for these numbers, the
copies and the load progress are in `project_duckdb/monitoring/` (README
there).

```sql
SHOW GLOBAL STATUS LIKE 'duckdb%';
```

- `duckdb_apply_reader_state`: `idle` (everything read is committed in
  DuckDB), `reading`, `waiting to commit` (a batch waits for its commit
  deadline), `committing` (nothing left to read, the last batch is still being
  committed; DWL-11 11h), `waiting for DuckDB memory (retry N in S s):
  <DuckDB error>` (a batch commit ran out of memory, see below),
  `refreshing db.t`, `error: <reason>`, `stopped`
  (`duckdb_enable = OFF`, shutdown) or `idle: binary log disabled`. A
  rebuild after DDL runs on the refresh worker, so `idle` does not mean it
  is done: `duckdb_apply_refresh_queue` and `DUCKDB_TABLES.STATE` show it.
- Applied position: `duckdb_applied_file` / `duckdb_applied_position` /
  `duckdb_applied_gtid` (what DuckDB contains) against the reader position
  `duckdb_apply_reader_file` / `duckdb_apply_reader_position`.

While the applier runs, also in `error:` state, the server does not purge
the binary log of the applied position nor any later one (the applier is
registered as reading it, as a replica's dump thread is; since 2026-12-15).
`PURGE BINARY LOGS` stops there with warning 1867 ("file ... was not purged
because it was being read by 1 thread(s)") and the error log notes "being
read by thread number 0"; binary log expiry stops there too. So a lagging
or stopped-in-error applier keeps its binary logs, like a connected
replica: we check `duckdb_apply_reader_state` and the applied position, fix
the cause, and the files are freed as the applier moves on. To free them
anyway, `SET GLOBAL duckdb_enable = OFF`; purging them then makes a gap.

Binary logs purged before the applier read them (purged while
`duckdb_enable = OFF`, the server was down too long, or
`binlog_expire_logs_seconds` is short): the error log names the tables that
may miss changes. With `duckdb_apply_gap_action = STOP` (default) the applier
stops in `error:` state. Then:

```sql
ALTER TABLE <each named classic table> SECONDARY_UNLOAD;
ALTER TABLE <each named classic table> SECONDARY_LOAD;
ALTER TABLE <each named history table> SECONDARY_LOAD;   -- resync, history kept
SET GLOBAL duckdb_apply_start_position = 'FIRST';        -- restart the applier
```

Binary logs reset (`RESET BINARY LOGS AND GTIDS`) while copies are loaded:
at its next start the applier stops with "the applied position ... is after
the end of the binary log". Restart it at the new log, then reload the
copies that changed before the reset (those changes never reached DuckDB):

```sql
SET GLOBAL duckdb_apply_start_position = 'FIRST';   -- accepted after a reset
ALTER TABLE <each changed classic table> SECONDARY_UNLOAD;
ALTER TABLE <each changed classic table> SECONDARY_LOAD;
ALTER TABLE <each changed history table> SECONDARY_LOAD;   -- resync, history kept
```

The repoint forgets the load positions of the old log (they would make the
applier skip the new log's changes) and lists every copy in the warning.
Before 2026-11-20 `FIRST` was refused here ("before the applied position").

A query that should run in DuckDB but does not: `SHOW GLOBAL STATUS LIKE
'duckdb_offload_last_refusal'` gives the reason of the last refusal; run it
with `use_secondary_engine = FORCED` to get the reason as an error, or look
at the optimizer trace (section 7). The full list of refusal codes, with
what each means and what to do, is in the manual:
https://tusamarco.github.io/percona-server-duckdb-se/reference/refusals/.
Common reasons:
`unsupported_function:<name>`, `not_loaded:<table>`, `table_refreshing:<table>`
(its refresh after a DDL is queued or running), `in_subquery_collation`
(the two sides of an IN subquery have different collations),
`collation:<column>` (a copy loaded without weight columns: reload it).
Below `secondary_engine_cost_threshold` it is not even tried (no refusal).

A DuckDB error while the query starts (out of memory, temporary disk full)
is a refusal too: with `use_secondary_engine = ON` InnoDB answers the query
(since 2026-11-23); with `FORCED` and in FULL scope the statement fails
with the reason. DuckDB runs the heavy parts of a query (joins, aggregates,
sorts) before the first rows, so that covers the usual cases; an error
after rows were sent still reaches the client. Most operators spill to
the lake's `tmp/` directory above `duckdb_memory_limit`; some cannot, or
not entirely, and then DuckDB runs out of memory (measured: `COUNT(DISTINCT
...)` per group, `GROUP_CONCAT`, window functions; a TPC-H SF10 `SELECT
l_returnflag, COUNT(DISTINCT l_comment) FROM LINEITEM GROUP BY 1` at 256
MB, while the same without GROUP BY spilled and finished).

Out of memory (DWL#12, since 2026-12-19) has its own reason,
`out_of_memory: DuckDB ran out of memory (duckdb_memory_limit = N MB):
raise it, or run fewer heavy queries at once (...)`, followed by DuckDB's
message, and is counted in `duckdb_offload_out_of_memory`. Other DuckDB
errors keep the reason `duckdb_execution: <DuckDB error>` (a full
temporary disk: check the disk of `tmp/`).

The applier shares `duckdb_memory_limit` with the queries. When heavy
queries hold the memory and a batch cannot be committed, the applier does
not stop: DuckDB rolled the batch back, so it waits and commits the same
batch again (1, 2, 4, 8, 16 seconds, then every 30 seconds) until it fits.
Meanwhile `duckdb_apply_reader_state` is `waiting for DuckDB memory`, the
copies fall behind (`DUCKDB_TABLES.APPLY_LAG_SECONDS`), each retry writes
a warning to the error log and counts in
`duckdb_apply_out_of_memory_retries`. Nothing is lost or applied twice
(the data and the applied position commit together); `duckdb_enable = OFF`
stops the wait, and at the next start the applier reads the batch again
from the applied position. Retries growing: raise `duckdb_memory_limit`
or lower `duckdb_max_concurrent_queries`.

A transaction larger than a batch (more rows than
`duckdb_apply_batch_max_rows`, or more than `duckdb_apply_batch_max_bytes`)
is written in pieces inside one DuckDB transaction, which DuckDB holds in
memory until it commits; if it does not fit (since 2026-12-20), DuckDB
rolls it all back and the applier reads the whole transaction again from
its start after the same waits, with `duckdb_apply_reader_state` `waiting
for DuckDB memory (retry N in S s): large transaction <gtid>: <DuckDB
error>`, a warning per retry and `duckdb_apply_out_of_memory_retries`
counting. A transaction that can never fit keeps the applier waiting:
raise `duckdb_memory_limit` (the next retry succeeds) or lower the
memory the queries take. Any other commit error still stops the applier in
`error:` state.

Many concurrent memory-heavy queries (large joins, aggregations, sorts)
together exceed `duckdb_memory_limit` and spill, and then all of them
slow down (TPC-H with 16 streams: 94 GB spilled, none with the queries
alone). `duckdb_max_concurrent_queries` caps the offloaded queries that
compute in DuckDB at the same time (default max(2, CPUs available / 4)); the others
wait, in `SHOW PROCESSLIST` as `Waiting to run in DuckDB: heavy lane, N of
M heavy queries running (...)` (or `short lane`) and in Performance
Schema as `stage/duckdb/waiting to run in DuckDB (heavy lane)` or `(short
lane)`. KILL QUERY and `max_execution_time` end the wait with the usual
error, also with `use_secondary_engine = ON` (a killed query never goes on
to InnoDB). Waits: `duckdb_query_waits` and `duckdb_query_wait_us`, per
lane `_short` / `_heavy`; many waits with little spill: raise it.

**Lanes (DWL#12, since 2026-12-18).** So that short queries do not wait
behind heavy ones, `duckdb_short_queries_reserved` of the running queries
are kept for short queries (default 1). Heavy queries run in the other
places; short queries in any free place. With 4 running queries at most,
3 heavy and 1 kept for short ones. Measured on TPC-H SF10 at 16 streams
(2026-12-18): with 1 kept, short queries stay close to their time alone
and the total time grows 7%; with half kept, the total time doubled
(places kept for short queries stay idle while heavy ones wait). The lane
only decides who may start:
each running query uses all of DuckDB's threads (`duckdb_threads`), so
fewer heavy queries at once do not mean less CPU for them. The lane of a
statement, in this order:

1. `duckdb_query_lane` = `SHORT` or `HEAVY` (session, or a hint:
   `SELECT /*+ SET_VAR(duckdb_query_lane = SHORT) */ ...`). No privilege
   needed.
2. Its shape ran before: short when its average time in DuckDB is below
   `duckdb_short_query_time` (500 ms). The shape is MySQL's statement
   digest, values replaced by `?` (`BETWEEN 200 AND 4000` and `BETWEEN 100
   AND 3000` are the same shape), and the current database; identifiers
   count as written (`l_quantity` and `L_QUANTITY` are two shapes).
   The shapes are kept within `duckdb_lane_history_size` bytes (1 MB by
   default, about 8,600 shapes: 121 bytes each measured, plus malloc's
   overhead; least recently used dropped first, at once when the variable
   is lowered; 0: none); the time counted is from admission to the end
   of the statement, sending rows included; each new run counts for 30% of
   the average. On a busy server queries run slower, so a statement close
   to the limit (a 400 ms query with a 500 ms limit) can move to the heavy
   lane while the load lasts: when it matters, raise
   `duckdb_short_query_time` or use `duckdb_query_lane = SHORT` for it.
   This is the safe direction: a heavy query in the short lane would slow
   every short query. Statements longer than `max_digest_length` have no shape.
   Prepared statements have one.
3. First run with `use_secondary_engine = ON`: short when MySQL's cost of
   the InnoDB plan (`Last_query_cost` after `EXPLAIN` with
   `use_secondary_engine = OFF`) is below `duckdb_short_query_cost`; 0 (the
   default) does not use the cost. The cost grows with the data (TPC-H
   short queries cost about 3 million at SF10, about 30 million at SF100),
   so we choose it from known short and heavy queries.
4. Otherwise the heavy lane: with `FORCED` and in FULL scope MySQL makes
   no InnoDB plan, so a first run is heavy; its next runs have a time.

The optimizer trace (`SET optimizer_trace = 'enabled=on'`) shows the lane
and why (`duckdb_lane`: `lane`, `reason`, `innodb_cost`, `average_ms`).
Counters: `duckdb_queries_short` / `_heavy`, `duckdb_queries_running_short`
/ `_heavy`, `duckdb_lane_history_hits` / `_misses` / `_entries` /
`_bytes`.
To turn the lanes off: `SET GLOBAL duckdb_query_lane = SHORT` (new
sessions; every query then takes any free place, as before 2026-12-18).

Test helpers (progress you can watch, clean stop): `duckdb_test_helpers.sql`.

---

## 11. Parameters reference

### System variables

| Variable | Scope | Dynamic | Default | Range / values | Description |
|---|---|---|---|---|---|
| `duckdb_enable` | global | yes | ON | ON, OFF | Opens or closes the lake and starts or stops the applier. OFF behaves as if the plugin were not loaded; no data is deleted. |
| `duckdb_data_path` | global | no | `""` | path | Lake directory. Empty: `<datadir>/duckdb_data`; a relative path is resolved against the datadir. Must not be the datadir or inside a schema directory, must not be world-writable. |
| `duckdb_memory_limit` | global | yes | none (mandatory) | ≥ 256 MiB | Memory limit of DuckDB, applied at once. |
| `duckdb_threads` | global | yes | none (mandatory) | 1 .. CPUs available (section 2) | DuckDB worker threads, applied at once. Above the CPUs available: lowered at startup with five `duckdb_threads LOWERED` warnings (section 2), refused by `SET GLOBAL`. |
| `duckdb_checkpoint_threshold` | global | yes | 256 MiB | 1 MiB .. 64 GiB | Size of the DuckDB WAL (`repository.duckdb.wal`) at which DuckDB checkpoints: it writes the changed data into `repository.duckdb` and empties the WAL. Applied at once and when the lake opens (since 2026-12-19, DWL#12). DuckDB's own default is 16 MiB; why ours is 256 MiB, and what a larger value costs: "Checkpoints" below. |
| `duckdb_executor_threads` | global | yes | 0 (one per CPU available) | 0, 1 .. CPUs available | Threads that run DuckDB calls (DuckDB never runs on connection threads). An offloaded query holds one while DuckDB computes its first rows: with fewer threads than concurrent offloaded queries, queries wait (`duckdb_executor_queue_waits`). Above the CPUs available: lowered at startup with five `duckdb_executor_threads LOWERED` warnings (section 2), refused by `SET GLOBAL`. |
| `duckdb_max_concurrent_queries` | global | yes | 0 (max(2, CPUs available / 4)) | 0 .. 65536 | Offloaded queries that compute in DuckDB at the same time; the others wait (processlist `Waiting to run in DuckDB: ...`, `duckdb_query_waits`). KILL QUERY and `max_execution_time` end the wait. Bounds memory use and spills of concurrent heavy queries (since 2026-11-27). EXPLAIN is not counted. Split in two lanes by `duckdb_short_queries_reserved` (section 10). |
| `duckdb_short_queries_reserved` | global | yes | 1 | 1 .. 65536 | Of `duckdb_max_concurrent_queries`, how many are kept for short queries: heavy queries run in the others, short ones in any. At most `duckdb_max_concurrent_queries` - 1 (no lanes when that is 1). Since 2026-12-18 (DWL#12). |
| `duckdb_short_query_time` | global | yes | 500 | 0 .. 86,400,000 (ms) | A statement whose earlier runs of the same shape (digest and database) took less than this on average runs in the short lane, the others in the heavy lane. 0: earlier runs are not used. |
| `duckdb_short_query_cost` | global | yes | 0 | 0 .. 2^64-1 | First run of a shape with `use_secondary_engine = ON`: short lane when the cost of the InnoDB plan is below this. 0: not used (first runs are heavy). |
| `duckdb_lane_history_size` | global | yes | 1M | 0 .. 1G (bytes) | Memory for the statement shapes whose average time is kept for the lane choice (about 121 bytes each, plus malloc's overhead: 1 MB holds about 8,600), the least recently used dropped first, at once when lowered. 0: none kept. |
| `duckdb_query_lane` | session, global | yes | AUTO | AUTO, SHORT, HEAVY | The lane of the session's offloaded queries: AUTO (earlier runs, the InnoDB cost, else heavy), SHORT or HEAVY. Also a SET_VAR hint. No privilege needed. |
| `duckdb_tmp_path` | global | no | `""` | path | Directory of DuckDB's temporary data (spills). Empty: `<duckdb_data_path>/tmp`; a relative path is resolved against the datadir. Must not be the datadir or inside a schema directory, must not be world-writable. Leftover `duckdb_temp_*` files are removed at startup (since 2026-11-27). |
| `duckdb_executor_stack_size` | global | no | 8 MiB | 2 .. 64 MiB | Stack size of the executor threads. Each thread reserves it as address space (40 threads x 64 MiB = 2.5 GiB), used memory only as needed: not part of `duckdb_memory_limit`. |
| `duckdb_encryption` | global | no | OFF | ON, OFF | Not supported: ON prevents the plugin from loading. |
| `duckdb_apply_batch_max_trx` | global | yes | 1000 | 1 .. 1,000,000 | The applier commits a batch after this many source transactions that change loaded tables. While the applier is behind, the limit doubles after each batch, up to 16 times this value (`duckdb_apply_batch_scale`, DWL-11 11b). |
| `duckdb_apply_batch_max_rows` | global | yes | 100000 | 1000 .. 100,000,000 | The applier commits a batch after this many changed rows (behind: up to 16 times, as `duckdb_apply_batch_max_trx`). A larger transaction is applied in pieces of this size inside one DuckDB transaction. |
| `duckdb_apply_batch_max_bytes` | global | yes | 1 GiB | 0 .. 64 GiB | Estimated memory of a batch (the estimate of `duckdb_apply_batch_memory_max`): a batch is committed before a transaction would take it past this size, and a larger transaction is applied in pieces of about this size inside one DuckDB transaction. Unlike the two limits above it does not grow while the applier is behind. 0: no cap. Since 2026-12-20 (DWL#12). |
| `duckdb_apply_batch_max_delay_ms` | global | yes | 1000 | 10 .. 60000 | A batch is committed at most this long after its first change (bounds the lag under light load). While the applier is behind, batches close on size and stay open up to 16 times this delay. |
| `duckdb_apply_gap_action` | global | yes | STOP | STOP, FIRST_AVAILABLE | When binary logs the applier needs were purged and loaded tables miss changes: stop in error state, or warn and continue at the first available binary log. |
| `duckdb_apply_start_position` | global | yes (command) | `""` | binary log name, FIRST, CURRENT | Setting it restarts the applier at the start of that binary log (`FIRST`: the oldest one; `CURRENT`: the current end of the current binary log), which becomes the applied position. Positions before the applied position are refused (except after a binary log reset, section 10). A command: the variable stays empty afterwards. Not persisted. |
| `duckdb_discard_stale_copy` | global | yes (command) | `""` | `'db.table'` | Setting it drops a stale copy (after DROP TABLE or SECONDARY_ENGINE = NULL of a history table, or a failed refresh), whether the MySQL table exists or not. History copies need `duckdb_unload_history_confirm=ON`. A command: the variable stays empty afterwards. Not persisted. |
| `duckdb_history_scope` | session, global, `SET_VAR` | yes | LIVE | LIVE, FULL | What queries see in history tables: live rows only, or also archived rows. FULL requires `DUCKDB_HISTORY_READER` and the `duckdb_guard` plugin, and always runs in DuckDB (or fails with the reason). |
| `duckdb_apply_debug_log` | global | yes | OFF | ON, OFF | Testing aid: one error log line per change and per table of each batch, with DuckDB row counts (needs `log_error_verbosity=3`). |
| `duckdb_offload_min_rows` | session, global, `SET_VAR` | yes | 1000000 | 0 .. 2^64-1 | Also try a query in DuckDB when MySQL's plan reads a loaded table of at least this many rows by a full scan, full index scan or non-unique index lookup, whatever its estimated cost. 0: only `secondary_engine_cost_threshold` decides. |
| `duckdb_decimal_overflow` | session, global, `SET_VAR` | yes | FALLBACK | FALLBACK, ROUND, ERROR | DECIMAL results MySQL declares above 38 digits are computed as DECIMAL(38, scale) and the statement runs in DuckDB first; if a value does not fit: FALLBACK runs it on InnoDB (FORCED: error), ROUND runs it again with fewer decimals and a warning (when that helps; otherwise as FALLBACK), ERROR fails with DuckDB's error (no first run). |
| `duckdb_offload_wait_applied` | session, global, `SET_VAR` | yes | ON | ON, OFF | Before a query runs in DuckDB, wait until the applier has applied this connection's last commit (at most `duckdb_offload_wait_timeout_ms`, otherwise InnoDB). |
| `duckdb_offload_wait_timeout_ms` | session, global, `SET_VAR` | yes | 5000 | 0 - 3600000 | How long that wait lasts, in milliseconds. |
| `duckdb_ddl_wait_refresh` | session, global, `SET_VAR` | yes | ON | ON, OFF | After a DDL on a table with a copy, the session's next statement waits until the applier has refreshed the copy (section 9), showing the progress in SHOW PROCESSLIST and Performance Schema. |
| `duckdb_ddl_wait_refresh_timeout` | session, global, `SET_VAR` | yes | 0 | 0 - 31536000 | Longest wait of `duckdb_ddl_wait_refresh`, in seconds; 0 = until the refresh is done. |
| `duckdb_grouped_spelling` | session, global, `SET_VAR` | yes | ANY | ANY, STRICT | A grouped `_ci` or PAD SPACE string (a column in a join, an expression, a column dependent on GROUP BY, MIN / MAX in a join) whose group holds values equal under the collation but spelled differently (`'Paris'`, `'paris'`): MySQL shows the first one it meets, which depends on its plan. ANY: DuckDB shows one of them (the same value for the collation, maybe not InnoDB's bytes). STRICT: such queries run on InnoDB (under FULL scope they fail); for byte-for-byte comparisons with InnoDB. Since 2026-12-02 (DWL-09). |
| `duckdb_offload_float_aggregates` | session, global, `SET_VAR` | yes | APPROXIMATE | APPROXIMATE, REFUSE | SUM and AVG of FLOAT / DOUBLE: DuckDB adds in parallel in no fixed order, so the last digits can differ from InnoDB and between runs. APPROXIMATE runs them in DuckDB; REFUSE runs such queries on InnoDB (under FULL scope they fail). |
| `duckdb_history_check_only` | session, global | yes | OFF | ON, OFF | SECONDARY_LOAD of a history table only checks that it can take over a history copy (adopt, reattach, resync) and always ends with an error giving the result. |
| `duckdb_history_undo_max_retention_days` | global | yes | 1 | 1 - 3650 | Upper limit of the `history_undo_days` attribute (section 3, 8): an explicit SECONDARY_LOAD above it is refused, through DDL the value is capped. |
| `duckdb_history_request_wait_timeout` | session, global | yes | 300 | 0 to 86400 (seconds) | How long `duckdb_history_delete` / `duckdb_history_update` wait for the binlog applier (0: no limit). Local mode: an error, nothing changed. Replicated mode: the result says `request pending` (the request is in the binary log; every server applies it). |
| `duckdb_history_undo` | session, global | yes | ON | ON, OFF | OFF: this session's history requests keep no undo even on a table with `history_undo_days` (legal erasure); recorded in `DUCKDB_HISTORY_REQUESTS` and the error log. It cannot add undo to a table without the attribute. |
| `duckdb_unload_history_confirm` | session, global | yes | OFF | ON, OFF | Allows SECONDARY_UNLOAD of a history table and `duckdb_discard_stale_copy` of a history copy (archived rows are deleted). |

**Batch size under heavy writes.** Each batch costs a DuckDB transaction
plus a search of the rows its keys change, which grows with the table's
size more than with the batch's (DWL-24: 100 random keys 0.36 s, 1000 keys
0.84-1.0 s on 100 million rows). Under heavy writes the default batches
are too small: measured 2026-12-07 (Marco, sysbench-tpcc, 64 cores, NVMe),
64 TPC-C writers with `duckdb_apply_batch_max_trx = 1000` let the lag grow
past 116 s; 498 writers with `duckdb_apply_batch_max_trx = 50000`,
`duckdb_apply_batch_max_rows = 5000000`, `duckdb_apply_batch_max_delay_ms
= 5000` kept it stable at about 6 s (watched in PMM). Measured again
2026-12-14 (sysbench-tpcc, 400 s of load): the applier applied 445-464
transactions/s with the defaults and 597-617 with the large limits, the
gain coming from fewer DuckDB commits; with the large limits the batches
still closed on the delay (about 4,800 transactions each). Since DWL-11
11b the applier adapts: while it is behind, a batch closes on size only
and the size limits double after each batch up to 16 times the configured
ones (`duckdb_apply_batch_scale` shows the factor); caught up, the
configured limits and delay apply again. The defaults therefore stay small
(fresh data when caught up); raise the limits only when
`duckdb_apply_lag_bytes` keeps growing although `duckdb_apply_batch_scale`
stays at 16. `..._max_delay_ms` sets the lag floor when caught up (about
that delay plus one commit).

**Batch memory (`duckdb_apply_batch_max_bytes`, since 2026-12-20).** The
transaction and row limits count rows, not bytes: 100,000 rows of a few
columns are a few MB, 100,000 rows with large TEXT or JSON values can be
gigabytes, and while the applier is behind the limits grow 16 times. The
byte cap bounds the memory of a batch whatever the rows: the reader adds
an estimate of each change as it decodes it, and when the estimate reaches
the cap it counts the batch exactly (changes to the same key collapse into
one) and commits the batch before the next transaction would take it past
the cap. A single transaction larger than the cap is applied in pieces of
about that size, as one larger than `duckdb_apply_batch_max_rows`; the
pieces stay in one DuckDB transaction, so the cap bounds the applier's own
memory, not what DuckDB holds until that transaction commits (section 10,
out of memory, says what happens when that does not fit). The cap
does not grow while the applier is behind. Plan mysqld's memory as about
the InnoDB buffer pool + `duckdb_memory_limit` + twice the cap (one batch
being committed while the next one is read). `duckdb_apply_batch_memory_max`
shows the largest batch so far and `duckdb_apply_batches_closed_by_bytes`
how many batches the cap closed.

Measured 2026-12-20 (sysbench-tpcc catch-up of about 40,000 transactions,
`project_duckdb/perf/results-2026-12-19-dwl12-checkpoint.txt`): the batches
grew to about 950 MB without a cap, so the default of 1 GiB never closed
one and costs nothing there; at 512 MiB batches stayed at 462 MB, and run
to run noise on that machine (40%) hid any difference in throughput. Lower
the cap when mysqld's memory is tight and the rows are wide; 0 removes it.

**Checkpoints (`duckdb_checkpoint_threshold`, since 2026-12-19).** DuckDB
writes every commit to its WAL (`repository.duckdb.wal`). When the WAL has
grown past `duckdb_checkpoint_threshold`, the next commit that changes data
checkpoints: it writes the changed data into `repository.duckdb`
(compressing it) and empties the WAL. DuckDB has no background writer like
InnoDB's page cleaners: the checkpoint runs inside that commit, usually the
applier's, which waits for it, and no other write can happen meanwhile.
DuckDB decides from the WAL size before the commit's own writes, so a large
batch takes the WAL past the threshold and the next commit, even a small
one, pays the checkpoint.

A checkpoint costs seconds almost whatever the WAL size: measured
2026-12-19 (`project_duckdb/perf/results-2026-12-19-dwl12-checkpoint.txt`,
sysbench-tpcc catch-ups of 140-200 thousand transactions, 4 GB limit), 2 to
10 s each with a 16 MiB WAL, about 6 s with 300 MB, 19.6 s with 990 MB. With
DuckDB's default of 16 MiB the applier checkpointed every few seconds
(about 12 times in a 2-minute catch-up, longest commit 9.6 s, 311 us of
commit per transaction); with 256 MiB twice (longest commit 6.5 s, 172 us
per transaction: commit time nearly halved); with 1 GiB once, but that one
checkpoint stopped the applier for 19.6 s and the commit time per
transaction was back at 307 us. Hence the default of 256 MiB.

What a larger threshold costs:
- **Memory.** DuckDB keeps the changes not yet checkpointed in memory,
  inside `duckdb_memory_limit` (measured: about 460 MB in use at 256 MiB
  against about 190 MB at 16 MiB, 1.1 GB at 1 GiB). Keep the threshold at
  most about an eighth of `duckdb_memory_limit`: with the minimum limit
  (256 MiB) lower it to 32 MiB.
- **Restart after a crash.** DuckDB replays the WAL when the lake opens:
  about 12 s for 700 MB measured, so a full 256 MiB WAL adds about 4-5 s.
- **Clean shutdown.** DuckDB checkpoints when it closes: about 5 s more
  with a 250 MB WAL.
- **Disk.** The WAL file grows up to about the threshold plus one batch.

`duckdb_wal_bytes` shows the WAL size now: it rises to about the threshold
and drops to 0 at each checkpoint. A WAL far above the threshold means
checkpoints are being skipped: a commit that changes rows does not
checkpoint while another DuckDB transaction is open (a long query, a
load); the next commit in a quiet moment does. Lower the threshold for
faster restarts and less memory; raise it (with the memory to match) when
`duckdb_apply_time_commit_us` grows in steps of seconds during a catch-up.

Privileges registered by the plugin: `DUCKDB_HISTORY_READER` (needed for
`duckdb_history_scope = FULL`) and `DUCKDB_HISTORY_ADMIN` (needed for
`duckdb_history_delete` / `duckdb_history_update` / `duckdb_history_count`,
section 8).

Functions registered by the plugin (available while it is loaded, in every
database): `duckdb_history_delete(statement, force)`,
`duckdb_history_update(statement, force)`,
`duckdb_history_count(statement, force)`, `duckdb_history_undo(id)` and
`duckdb_history_undo_purge(id)` (section 8); `duckdb_check_copy(table)`
(section 10).

Server variables the plugin depends on: `log_bin`, `binlog_format=ROW`,
`binlog_row_image=FULL`, `binlog_row_metadata=FULL`, `gtid_mode=ON`,
`binlog_order_commits=ON`, `sync_binlog=1` (history tables; recommended for
all), `innodb_flush_log_at_trx_commit=1` (recommended), `binlog_encryption=OFF`,
`binlog_expire_logs_seconds` (a warning below one day),
`use_secondary_engine`, `secondary_engine_cost_threshold`,
`log_error_verbosity` (3 to see the plugin's notes).

They stay required after SECONDARY_LOAD (2026-11-26). A session cannot
write to a table with a copy with `sql_log_bin = 0`, `binlog_format`
STATEMENT or MIXED, or `binlog_row_image` MINIMAL or NOBLOB: the statement
fails ("... the DuckDB copy of db.t follows the binary log and would
silently differ from InnoDB"); the binary log is the only way changes reach
the copy. Tables without a copy are not affected, nor statements that only
read a copy. If such a change reaches the applier anyway (a source with
other settings, on a replica), the copy is marked stale (error log; STATE
`STALE` in `DUCKDB_TABLES`). `binlog_order_commits` set to OFF stops the
applier with the reason: set it back to ON, then `SET GLOBAL duckdb_enable
= OFF` and `ON` (it resumes from its applied position). `sync_binlog` other
than 1 gives an error-log warning. `binlog_row_metadata` other than FULL
stops the applier at the first change it cannot decode.

### Status variables

| Variable | Meaning |
|---|---|
| `duckdb_enabled` | The lake is open. |
| `duckdb_lake_path` | Lake directory in use. |
| `duckdb_history_undo_rows_final` | Rows made final at the end of an undo window or by `duckdb_history_undo_purge` (marked rows deleted, old values dropped), since 2026-11-29. |
| `duckdb_history_requests` / `duckdb_history_request_rows` / `duckdb_history_request_failures` | History requests done on this server (`duckdb_history_delete`, `duckdb_history_update`), the rows they changed, the requests refused or failed (since 2026-11-28, DWL-08). |
| `duckdb_queries_running` | Offloaded queries running now (computing in DuckDB or sending rows), since 2026-11-27; `duckdb_queries_running_short` / `_heavy` per lane (since 2026-12-18). |
| `duckdb_queries_short` / `duckdb_queries_heavy` | Offloaded queries admitted in each lane (since 2026-12-18). |
| `duckdb_query_waits` / `duckdb_query_wait_us` | Queries that waited to run (`duckdb_max_concurrent_queries`) and their total wait in microseconds (since 2026-11-27; `duckdb_query_slot_waits` / `_wait_us` before 2026-12-18); per lane `duckdb_query_waits_short` / `_heavy`, `duckdb_query_wait_us_short` / `_heavy`. |
| `duckdb_lane_history_hits` / `_misses` / `_entries` / `_bytes` | Lane choices from the average time of earlier runs, shapes not seen before, shapes kept, bytes they take (against `duckdb_lane_history_size`; since 2026-12-18). |
| `duckdb_executor_queue_waits` / `duckdb_executor_queue_wait_us` | Calls that waited for a free executor thread (more than 1 ms), and their total wait in microseconds (since 2026-11-26). Every DuckDB call counts, the binlog applier's included; `project_duckdb/perf/apply_sample.sh` gives the wait per offloaded query. |
| `duckdb_executor_threads_busy` / `duckdb_executor_queue_length` / `duckdb_executor_tasks` | Executor pool: busy threads, queued calls, calls run. |
| `duckdb_apply_reader_state` | Applier state (section 10). |
| `duckdb_apply_reader_file` / `duckdb_apply_reader_position` | Where the reader has read to: the end of the last transaction read, also in the middle of a reading pass (before 2026-12-07 the status showed the pass's start, which could lag behind the applied position while a long backlog was read). |
| `duckdb_apply_transactions_read` | Transactions read that change loaded tables. |
| `duckdb_apply_row_events_read` / `duckdb_apply_rows_decoded` | Row events and rows of loaded tables decoded. |
| `duckdb_apply_changes` | Net changes after collapsing per primary key. |
| `duckdb_apply_last_gtid` | Last transaction read. |
| `duckdb_apply_batches` / `duckdb_apply_rows_written` | DuckDB commits with changes, rows written. |
| `duckdb_apply_large_transactions` / `duckdb_apply_pieces` | Transactions applied in pieces, pieces written. |
| `duckdb_guard_forced` / `duckdb_guard_rejected` | FULL scope statements on history tables sent to DuckDB only / stopped with an error (DWL#7). |
| `duckdb_offload_queries` / `duckdb_offload_refused` / `duckdb_offload_last_refusal` | Queries run in DuckDB to the end (not EXPLAIN, not statements that failed while running), queries refused (then run on InnoDB, or an error with FORCED), reason of the last refusal. |
| `duckdb_offload_explained` | EXPLAIN of statements that would run in DuckDB. |
| `duckdb_offload_waits` / `duckdb_offload_wait_timeouts` | Waits for the connection's last commit, and those that timed out (the query ran on InnoDB). |
| `duckdb_offload_decimal_reruns` | Runs again with fewer decimals under `duckdb_decimal_overflow = ROUND`. |
| `duckdb_offload_out_of_memory` | Statements DuckDB could not run because it ran out of memory: refused before the first rows (reason `out_of_memory`), or ended with the error after them (since 2026-12-19, DWL#12). |
| `duckdb_offload_time_us` | Total time in DuckDB of the queries counted in `duckdb_offload_queries` (microseconds); divided by them, the average offloaded query time. |
| `duckdb_version` | Plugin version, the git commit it was built from (`-dirty`: with uncommitted changes) and the DuckDB library version; also in `INFORMATION_SCHEMA.PLUGINS.PLUGIN_DESCRIPTION` and the error log at startup. |
| `duckdb_apply_lag_seconds` | Age of the oldest transaction committed in MySQL and not yet in DuckDB (0 when everything is applied). Per table: `INFORMATION_SCHEMA.DUCKDB_TABLES.APPLY_LAG_SECONDS` (DWL-11 11f). |
| `duckdb_apply_lag_bytes` | Binary log between the applied position and its end, across files. |
| `duckdb_apply_time_read_us`, `duckdb_apply_time_write_us`, `duckdb_apply_time_commit_us`, `duckdb_apply_time_refresh_us` | Where the applier's time goes since it started, in microseconds (DWL-11): reading and decoding binary log events, writing batches in DuckDB (deletes, archive marks, appends), the applied position and COMMIT, refreshes after DDL made by the applier itself (changes in place, attributes; the refresh worker has its own counter since DWL-11 11c-2). Reading time is added each time a batch is handed to the committer, so it grows during a long catch-up too (since 2026-12-15; before, only when a read pass ended); since DWL-11 11h the commit runs beside the reading, so these times can add up to more than the wall clock. Compare their growth over a run: `project_duckdb/perf/apply_sample.sh` does it. |
| `duckdb_apply_refresh_queue` | Refreshes after DDL queued or running on the applier's refresh worker (DWL-11 11c-2). |
| `duckdb_apply_time_refresh_worker_us` | Time of the refresh worker's loads, in microseconds since the applier started. Not part of the applier's own time (`duckdb_apply_time_refresh_us` counts the changes in place and attribute updates made by the applier itself). |
| `duckdb_apply_batch_scale` | The factor of the batch size limits now: 1 when the applier is caught up, doubling after each batch while it is behind, up to 16 (DWL-11 11b). |
| `duckdb_apply_time_wait_commit_us` | Time the reader waited for the committer, in microseconds since the applier started (DWL-11 11h: a batch is committed while the next one is read, at most one in flight). Growing about as fast as the wall clock during a catch-up: committing, not reading, is the limit. |
| `duckdb_apply_out_of_memory_retries` | Batch commits, and large transactions applied in pieces (since 2026-12-20), retried because DuckDB ran out of memory (the applier waits instead of stopping; since 2026-12-19, DWL#12). |
| `duckdb_apply_batch_memory_max` | Estimated bytes of the largest batch committed since the applier started (DWL-11 11h). The applier can hold two batches at once (one being committed, one being read): plan about twice this value besides `duckdb_memory_limit`. Bounded by `duckdb_apply_batch_max_bytes` (a batch closes before it, a piece at about it). |
| `duckdb_apply_batches_closed_by_bytes` | Batches committed, and pieces written, because the next transaction or row would take them past `duckdb_apply_batch_max_bytes` (since 2026-12-20, DWL#12). Growing with lag: the rows are wide; see the batch memory paragraph in section 11. |
| `duckdb_apply_last_batch` | The last committed batch: `transactions,rows,milliseconds` (milliseconds in DuckDB: write and commit). Like `duckdb_apply_batches`, only commits with changes count: the commit of the applied position alone (transactions on tables without a copy) is not a batch. Empty until the first batch. |
| `duckdb_apply_reader_state_code` | The applier state as a number: 0 idle, 1 reading, 2 waiting to commit, 3 committing, 4 refreshing, 5 error, 6 stopped, 7 waiting for DuckDB memory (since 2026-12-19; for alerts). |
| `duckdb_memory_used_bytes` / `duckdb_temp_spill_bytes` | DuckDB memory in use and data spilled to its temporary directory, sampled about every 5 s. |
| `duckdb_wal_bytes` | Size of DuckDB's WAL (`repository.duckdb.wal`) now, read from the file at each `SHOW STATUS`; 0 when the lake is closed. Rises to about `duckdb_checkpoint_threshold`, drops to 0 at each checkpoint (since 2026-12-19, DWL#12). |
| `duckdb_apply_purge_transactions` / `duckdb_apply_archived_rows` | Tagged purge transactions on loaded tables; rows kept as archived rows. |
| `duckdb_apply_ddl_refreshes` / `duckdb_apply_ddl_in_place` / `duckdb_apply_ddl_renames` / `duckdb_apply_ddl_deferred` / `duckdb_apply_ddl_failures` | Copies refreshed (reloaded) after DDL, column changes made in place (section 9), copies renamed, refreshes deferred to a later rename, copies marked stale by a DDL. |
| `duckdb_applied_file` / `duckdb_applied_position` / `duckdb_applied_gtid` | Applied position: what DuckDB contains. |

Counters restart at 0 when the server starts.

---

## 12. Limitations of this version

Upgrade note (2026-11-26): CHAR columns are compared without `rtrim()`,
which needs CHAR values stored without trailing spaces. A table loaded by
an earlier version from a session with `sql_mode` containing
`PAD_CHAR_TO_FULL_LENGTH` may hold padded CHAR values: reload it (`ALTER TABLE ... SECONDARY_UNLOAD;
... SECONDARY_LOAD`). For a history table, SECONDARY_LOAD again resyncs the
live rows; archived rows loaded that way keep their padding (equality on
such a CHAR value then misses them).


- Offload covers the queries and constructs in section 6 (DWL#6 steps 6a
  to 6d, T1 to T3, weight strings, the types of section 6, the reviewed
  date, number and string functions, and the Beta items of DWL#9);
  everything else runs on InnoDB. Still refused, for example: UPPER /
  LOWER, CAST of strings, REGEXP / RLIKE, `<=>`, bit operators, JSON
  functions and JSON_TABLE, CONVERT ... USING, recursive CTEs, LATERAL,
  row constructors `(a, b) IN (...)`, TABLESAMPLE, VALUES / TABLE
  statements, an IN subquery whose sides have different collations. The
  full list: the SQL coverage tracker in the design document. A grouped
  string in a join whose groups mix values equal under the collation
  ('a' / 'a ' / 'A') runs in DuckDB with the default
  `duckdb_grouped_spelling = ANY` (any spelling of the group) and on InnoDB
  with STRICT.
- MySQL never offloads a query inside a multi-statement transaction
  (`autocommit = 0`, or after BEGIN / START TRANSACTION): such queries run
  on InnoDB. HammerDB's TPROC-H driver must run with autocommit on (the
  patched driver `project_duckdb/tpch/mysql_tproch_run.tcl`).
- Not supported: `binlog_encryption=ON`, `duckdb_encryption`, XA transactions
  on loaded tables (the applier stops), partial JSON updates, the types listed
  in section 3.
- `DROP PARTITION` / `TRUNCATE PARTITION` of a history table do not archive:
  the copy is refreshed and the partition's rows are gone. Purge the
  partition first (`DELETE ... PARTITION (p)` in a tagged transaction), then
  drop it (TUTORIAL.md section 8).
- Archived rows can be deleted and updated (`duckdb_history_delete`,
  `duckdb_history_update`) with constant values only, locally or on every
  server; undo is per server.
- A `SECONDARY_UNLOAD` of a history table replicates, and stops the
  replica's SQL thread there (`duckdb_unload_history_confirm` is a session
  variable, not sent with the statement). Unload on the source with
  `sql_log_bin = 0` and on each replica separately, or drop the table.
- The lake file does not shrink by itself: DuckDB reuses the space of
  deleted rows at checkpoints.
- A refresh after DDL reloads the whole table; it runs beside the applier
  (DWL-11 11c-2), one refresh at a time, and the table is answered by
  InnoDB until it is done. Column changes that keep the other columns as
  they are change the copy in place instead (section 9).
- The MTR suite (`storage/duckdb/mysql-test/duckdb`, 91 tests) covers the
  features; restarts with special options, replica, semi-sync and performance stay in `manual-test-plan.md`.
- Replicas: tested with a source without the plugin (section 2, Replicas).
  Loads, unloads and the history privilege need `sql_log_bin = 0` on the
  replica (server behaviour). With `super_read_only = ON` the refresh after a
  replicated DDL works only while `duckdb_guard` is active.
