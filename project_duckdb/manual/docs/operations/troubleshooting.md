# Troubleshooting

This page describes how we find out what the plugin is doing and how we
repair the usual problems: which copies are in the lake and in which state,
how to compare a copy with InnoDB, what happens after a crash, the state of
the binlog applier and the binary logs it keeps, why a query does not run
in DuckDB, what to do when DuckDB runs out of memory, and how to read the
lake with DuckDB while MySQL is stopped.

The numbers to watch over time are described in
[Monitoring](monitoring.md); every status variable is listed in
[Status variables](../reference/status.md).

## Which tables are in the lake {#tables-in-the-lake}

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, STATE, RETAIN_HISTORY, PRIMARY_KEY
  FROM INFORMATION_SCHEMA.DUCKDB_TABLES ORDER BY 1, 2;
```

`INFORMATION_SCHEMA.DUCKDB_TABLES` has one row per copy in the lake, read
from the plugin's registry (`lake.__mysql.tables`). After a `RENAME TABLE`
it shows the new name once the applier has read the statement. All its
columns are described in
[INFORMATION_SCHEMA tables](../reference/information-schema.md).

| Column | Content |
|---|---|
| `TABLE_SCHEMA`, `TABLE_NAME` | The MySQL table. |
| `STATE` | See the next table. |
| `RETAIN_HISTORY` | `YES` for history tables. |
| `PRIMARY_KEY` | The primary key columns, as `a, b`. NULL for copies loaded before the key was recorded (the applier fills it). |
| `WEIGHT_COLUMNS` | The columns that have a hidden weight column (non-binary collations, see [Collations](../using/tables.md#collations)). NULL if none, or if the copy was loaded before weight columns existed. |
| `CLUSTER_BY` | The column the rows were sorted by at the load (`cluster_by`, see [Row order](../using/tables.md#cluster-by)). NULL: primary key order. |
| `CLUSTER_RUNS` | Sorted runs the load wrote (1: fully sorted). NULL when not clustered. |
| `LOAD_BINLOG_FILE`, `LOAD_BINLOG_POSITION`, `LOAD_GTID_SET` | The binary log position and GTID set at load time: the applier skips what the load already contains. |
| `REFRESH_ROWS_DONE`, `REFRESH_ROWS_TOTAL` | While `REFRESHING`: rows copied so far and InnoDB's estimate of the total. NULL otherwise. |
| `HISTORY_UNDO_DAYS` | The table's `history_undo_days` (0: no undo; capped at the global maximum). |
| `APPLY_LAG_SECONDS` | The copy's apply lag (below). |
| `APPLIED_ROWS` | Rows the applier wrote in the copy since the server started (deletes, archive marks, inserts; an `UPDATE` counts 2), as [`duckdb_apply_rows_written`](../reference/status.md#duckdb_apply_rows_written) counts them for all tables. |
| `DATA_BYTES` | Bytes of the storage blocks holding the copy in the lake file, history rows included; computed only when the query reads the column. The whole file: [`duckdb_lake_used_bytes`](../reference/status.md#duckdb_lake_used_bytes), [`duckdb_lake_free_bytes`](../reference/status.md#duckdb_lake_free_bytes). |

The states of a copy:

| `STATE` | Meaning |
|---|---|
| `LOADED` | Kept current by the applier. |
| `REFRESHING` | Its refresh after a DDL is queued or running on the applier's refresh worker; queries run on InnoDB (see [DDL](../using/ddl.md#refresh)). |
| `REFRESH_PENDING` | A refresh waits for a later `RENAME TABLE`. |
| `STALE` | Kept but no longer updated: the history copy of a dropped or detached table, or a copy whose refresh after a DDL failed (the error log says why). |
| `DIVERGED` | Kept current, but `duckdb_history_delete` or `duckdb_history_update` with `force` changed live rows: not offloaded until the next `SECONDARY_LOAD` (see [History requests](../using/history-requests.md)). |

`APPLY_LAG_SECONDS` is the age of the oldest transaction committed in MySQL
that changed this table and is not in DuckDB yet. It is 0 when the table has
nothing pending, even while the applier commits other tables. The binary log
that the applier has not read yet counts for every table (its tables are not
known yet), so the value is never lower than the real lag. For `REFRESHING`
and `REFRESH_PENDING` it is the age of the DDL whose refresh is queued or
running. It is NULL when the applier is stopped or in error, for `STALE`
copies, and for a refresh queued again at a restart (the time of the DDL is
not kept).

Notes:

- Tables with `SECONDARY_ENGINE = duckdb` that are not loaded have no row.
- A `STALE` row whose table no longer exists is a history copy waiting for
  a reattach or for `duckdb_discard_stale_copy` (see
  [Detach and reattach](../using/detach-reattach.md) and
  [Delete a history table and its history](../using/load-unload.md#delete-history)).
- The table is empty while the lake is closed (`duckdb_enable = OFF`), and
  for accounts without the `PROCESS` privilege, as InnoDB's
  INFORMATION_SCHEMA tables are.
- `INFORMATION_SCHEMA.TABLES` shows whether one table is loaded in
  `CREATE_OPTIONS` (`SECONDARY_LOAD="1"`), without the state.

## Check a copy against InnoDB (duckdb_check_copy) {#check-copy}

```sql
SELECT duckdb_check_copy('sales.orders');   -- or 'orders' in the current database
-- sales.orders: identical, 4 rows in InnoDB and in the copy at binlog.000012:4711
```

The function compares the copy with InnoDB row by row and answers in one
line:

1. It waits for the applier to reach the end of the binary log.
2. It blocks writes on the table while it reads it, as `SECONDARY_LOAD`
   does: a large table blocks its writers for the whole scan.
3. It copies InnoDB's rows into a DuckDB temporary table, with the
   conversion the load uses, and compares both ways (`EXCEPT ALL`): every
   column, NULLs, DECIMAL digits, the weights of non-binary collations,
   ENUM and SET values.

Other tables and the applier are not stopped.

| Answer | Meaning |
|---|---|
| `identical, N rows in InnoDB and in the copy at <file>:<pos>` | Nothing to do. |
| `... (M archived rows not compared)` | A history copy: only live rows have an InnoDB counterpart. |
| `DIFFERENT, ...; X InnoDB rows missing or different in the copy (first key K), Y copy rows not in InnoDB (first key K)` | The copy is wrong. The error log has the same line. |
| `the binlog applier is refreshing the copy after a DDL: nothing compared ...` | The applier reached a DDL on the table while the check waited. Its refresh needs the table, so the check stops: run it again when the refresh is done. |
| `the copy is not in use (being refreshed after a DDL): nothing to compare` | The copy's refresh after a DDL is queued or running: run the check again when the table is `LOADED`. |

The function is refused inside a transaction, without the `SELECT`
privilege on the table, on a table without a copy, and while the lake is
closed.

To repair a `DIFFERENT` copy: a classic copy with `SECONDARY_UNLOAD` and
`SECONDARY_LOAD`; a history copy with `SECONDARY_LOAD` (the resync keeps
the archived rows, see [Load, unload and drop](../using/load-unload.md)).
Then run the check again, and report the case: a difference is a bug.

## After a crash {#after-a-crash}

Nothing needs to be done. At the restart the applier goes on from the
position stored in the repository, in the same DuckDB transaction as the
data, so a batch is applied whole or not at all, and never twice.

- A `SECONDARY_LOAD` interrupted by the crash leaves no copy: its build
  table, `<table>__duckdb_build`, is dropped when the lake opens, with a
  note in the error log. Run the load again.
- A refresh after DDL interrupted by the crash runs again at the restart,
  once the server accepts internal statements.
- When the lake opens, DuckDB first replays its WAL (the commits since the
  last checkpoint). With
  [`duckdb_checkpoint_threshold`](../reference/variables.md#duckdb_checkpoint_threshold)
  at 256 MiB this takes a few seconds at most (about 60 MB/s measured).

This is tested by killing mysqld at every step of a batch, of a large
transaction, of a load and of a history request (the `crash_*` tests of the
MTR suite), and by repeated `kill -9` under load followed by
`duckdb_check_copy` on every table.

To check after any crash, run `SELECT duckdb_check_copy('<db>.<table>')`
for the tables that matter, once `DUCKDB_TABLES` shows them `LOADED`.

## The binlog applier {#applier}

```sql
SHOW GLOBAL STATUS LIKE 'duckdb%';
```

[`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
gives the applier's state:

| State | Meaning |
|---|---|
| `idle` | Everything read is committed in DuckDB. |
| `reading` | Reading the binary log. |
| `waiting to commit` | A batch waits for its commit deadline. |
| `committing` | Nothing left to read; the last batch is still being committed. |
| `waiting for DuckDB memory (retry N in S s): <DuckDB error>` | A batch commit ran out of memory and is retried (see [Out of memory](#out-of-memory)). |
| `refreshing db.t` | Refreshing a copy. |
| `error: <reason>` | Stopped on an error. |
| `stopped` | `duckdb_enable = OFF`, or shutdown. |
| `idle: binary log disabled` | The server runs without a binary log. |

A rebuild after DDL runs on the refresh worker, so `idle` does not mean that
it is done: `duckdb_apply_refresh_queue` and `DUCKDB_TABLES.STATE` show it.
[`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code)
gives the same state as a number, for alerts (see [Monitoring](monitoring.md)).

The applied position, what DuckDB contains, is
[`duckdb_applied_file`](../reference/status.md#duckdb_applied_file) /
[`duckdb_applied_position`](../reference/status.md#duckdb_applied_position) /
[`duckdb_applied_gtid`](../reference/status.md#duckdb_applied_gtid). Compare
it with the reader position,
[`duckdb_apply_reader_file`](../reference/status.md#duckdb_apply_reader_file) /
[`duckdb_apply_reader_position`](../reference/status.md#duckdb_apply_reader_position).

### Binary logs kept for the applier

While the applier runs, also in `error:` state, the server does not purge
the binary log of the applied position nor any later one: the applier is
registered as reading it, as a replica's dump thread is.

- `PURGE BINARY LOGS` stops there with warning 1867 ("file ... was not
  purged because it was being read by 1 thread(s)"), and the error log
  notes "being read by thread number 0".
- Binary log expiry stops there too.

So a lagging applier, or one stopped in error, keeps its binary logs, like a
connected replica. Check `duckdb_apply_reader_state` and the applied
position, fix the cause, and the files are freed as the applier moves on. To
free them anyway, `SET GLOBAL duckdb_enable = OFF`; purging them then makes
a gap (below).

### The binary log disk runs short {#binlog-disk}

A stuck applier keeps its binary logs, so the disk of the binary logs can
fill up; with `binlog_error_action = ABORT_SERVER` (the default) the server
then shuts down. To lose nothing and keep the server up, the plugin stops
what writes binary logs before the disk is full
([`duckdb_binlog_disk_action`](../reference/variables.md#duckdb_binlog_disk_action)
= `STOP`, the default):

- Below twice
  [`duckdb_binlog_disk_min_free`](../reference/variables.md#duckdb_binlog_disk_min_free)
  (10% of the file system by default), a warning in the error log, at most
  once a minute: the free bytes, the bytes held, the oldest held file and
  the applier's state.
- Below the limit, while the applier holds binary logs: a source becomes
  `super_read_only`; a replica that receives from its source stops its
  receiver (`STOP REPLICA IO_THREAD`). Its SQL thread goes on: it applies
  the relay log and removes the files it applied, while its binary log
  grows by the same amount. With the relay log on another file system the
  backlog moves to the binary log disk: leave room for it in the limit.
  The error log names what we ran and the ways out, and
  [`duckdb_binlog_disk_stop`](../reference/status.md#duckdb_binlog_disk_stop)
  is `ON`.
- A short disk the plugin does not cause (it holds no binary log) gets the
  warning only.

The applier goes on while writes are stopped: it writes only to DuckDB.
Ways out:

1. Fix what stops the applier (`duckdb_apply_reader_state`, the error log).
   Once it catches up it releases the binary logs; purge them, then
   `SET GLOBAL super_read_only = OFF` (and `read_only = OFF`) or
   `START REPLICA IO_THREAD`.
2. `SET GLOBAL duckdb_enable = OFF`: the binary logs are released and the
   server may purge them, and the copies become stale. A history copy then
   misses the changes of the purged logs: choose this only when that loss
   is acceptable.

We never undo a stop ourselves. If the DBA undoes it while the disk is
still short, we do not stop again until the free space has risen above the
limit and fallen below it again. With `duckdb_binlog_disk_action = NONE`
nothing of this happens.

### Writes stopped: durability of history copies {#durability-stop}

A server started with `sync_binlog` or `innodb_flush_log_at_trx_commit`
other than 1 while history copies exist stops writes the same way, within
about five seconds, whatever `duckdb_binlog_disk_action` says: a source
becomes `super_read_only`, a replica stops its receiver. The error log
names the values, one history copy and what we ran
(`... while history copies exist (db.h is one) ...`);
`duckdb_binlog_disk_stop` stays `OFF`, as the disk is not the cause.

Way out: `SET GLOBAL sync_binlog = 1` and `SET GLOBAL
innodb_flush_log_at_trx_commit = 1`, fix the configuration file (or `SET
PERSIST`), then `SET GLOBAL super_read_only = OFF` (and `read_only = OFF`)
or `START REPLICA IO_THREAD`. We never undo the stop; if it is undone
without fixing the values, we stop again only after both have been 1. See
[Durability of history copies](../config/server.md#history-copies).

### Binary logs purged before the applier read them {#gap}

This happens when binary logs are purged while `duckdb_enable = OFF`, when
the server was down too long, or when `binlog_expire_logs_seconds` is
short. The error log names the tables that may miss changes. With
[`duckdb_apply_gap_action`](../reference/variables.md#duckdb_apply_gap_action)
`= STOP` (the default) the applier stops in `error:` state. Then:

```sql
ALTER TABLE <each named classic table> SECONDARY_UNLOAD;
ALTER TABLE <each named classic table> SECONDARY_LOAD;
ALTER TABLE <each named history table> SECONDARY_LOAD;   -- resync, history kept
SET GLOBAL duckdb_apply_start_position = 'FIRST';        -- restart the applier
```

### Binary logs reset {#binlog-reset}

If the binary logs are reset (`RESET BINARY LOGS AND GTIDS`) while copies
are loaded, the applier stops at its next start with "the applied position
... is after the end of the binary log". Restart it at the new log, then
reload the copies that changed before the reset (those changes never
reached DuckDB):

```sql
SET GLOBAL duckdb_apply_start_position = 'FIRST';   -- accepted after a reset
ALTER TABLE <each changed classic table> SECONDARY_UNLOAD;
ALTER TABLE <each changed classic table> SECONDARY_LOAD;
ALTER TABLE <each changed history table> SECONDARY_LOAD;   -- resync, history kept
```

The repoint forgets the load positions of the old log (they would make the
applier skip the new log's changes) and lists every copy in the warning.
See [`duckdb_apply_start_position`](../reference/variables.md#duckdb_apply_start_position).

### The binary log is not the one the copies follow {#foreign-binlog}

The copies follow one binary log. After a CLONE, after InnoDB is restored
without its copies, or after a reset with `gtid_purged` set back, the
binary log has the same file names but other contents. The applier then
refuses to start, with one of:

- "the last transaction applied to the DuckDB copies, ..., is not in this
  server's gtid_executed";
- "the applied position F:P is after the end of F (N bytes)".

The copies do not hold this InnoDB's data. The right fix is to restore
the copies that belong to this InnoDB (taken with `duckdb_backup_begin()`
and `duckdb_backup_end()`, see [Backup and restore](backup.md)). When
there are none, restart the applier on this log and reload every copy:

```sql
SET GLOBAL duckdb_apply_start_position = 'FIRST';   -- accepted, as after a reset
ALTER TABLE <each classic table> SECONDARY_UNLOAD;
ALTER TABLE <each classic table> SECONDARY_LOAD;
```

The repoint forgets every load position (all of them name the other log).
History copies cannot be rebuilt this way: their archived rows exist only
in the copies of the server they came from.

### A replicated restore or import cannot read its file {#restore-file-missing}

A replicated `duckdb_history_restore` (see
[Backup and restore](backup.md#history-restore)) is applied by every
server's applier from the same file under its own `duckdb_restore_path`.
When the file is not there, the applier stops (`duckdb_apply_reader_state`)
with "history restore of db.t: .../repository.duckdb is not a file on this
server" (or "duckdb_restore_path is not set on this server", or "cannot
open ... as a DuckDB repository"). It stops instead of skipping because
the restore must be applied in binary log order, as on the source.

A replicated `duckdb_history_import`
([Import and export](import-export.md#history-import)) stops the applier
the same way when a file of the batch is not under the server's own
`duckdb_files_path` ("history import of db.t: .../db.t.parquet is not a
file on this server", or "duckdb_files_path is not set on this server").

We make the file readable at that path (mount the backup volume, or put
the batch there), then restart the applier; it applies the request and goes
on:

```sql
SET GLOBAL duckdb_enable = OFF;
SET GLOBAL duckdb_enable = ON;
```

`duckdb_restore_path` and `duckdb_files_path` are read only: when one is
not set, we set it in the configuration and restart the server.

## A query does not run in DuckDB {#not-offloaded}

- `SHOW GLOBAL STATUS LIKE 'duckdb_offload_last_refusal'` gives the reason
  of the last refusal
  ([`duckdb_offload_last_refusal`](../reference/status.md#duckdb_offload_last_refusal)).
- Run the query with `use_secondary_engine = FORCED` to get the reason as an
  error.
- Or look at the optimizer trace (see [EXPLAIN](../using/explain.md)).

Common reasons:

| Reason | Meaning |
|---|---|
| `unsupported_function:<name>` | A function that does not run in DuckDB (see [SQL support](../using/sql-support.md)). |
| `not_loaded:<table>` | The table has no loaded copy. |
| `table_refreshing:<table>` | Its refresh after a DDL is queued or running. |
| `in_subquery_collation` | The two sides of an `IN` subquery have different collations. |
| `collation:<column>` | A copy loaded without weight columns: reload it. |

The full list is in [Refusal reasons](../reference/refusals.md). Below
`secondary_engine_cost_threshold`, MySQL does not try DuckDB at all, and
there is no refusal (see [Queries in DuckDB](../using/queries.md)).

## A query running in DuckDB {#running-query}

While DuckDB computes the first rows of an offloaded query (this happens
during MySQL's optimization: the joins, aggregations and sorts run there),
`SHOW PROCESSLIST` shows "DuckDB: running the query (until its first rows)"
and the Performance Schema shows the stage
`stage/duckdb/running query in DuckDB`. `KILL QUERY` stops DuckDB.

A query that waits for its turn, because
[`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries)
queries already compute in DuckDB, shows `Waiting to run in DuckDB: heavy
lane, N of M heavy queries running (...)` (or `short lane`) in
`SHOW PROCESSLIST`, and the stage
`stage/duckdb/waiting to run in DuckDB (heavy lane)` or `(short lane)`.
`KILL QUERY` and `max_execution_time` end the wait with the usual error, also
with `use_secondary_engine = ON`: a killed query never goes on to InnoDB.
Concurrency and lanes are described in
[Resources](../config/resources.md).

## DuckDB errors and out of memory {#out-of-memory}

### In queries

A DuckDB error while the query starts (out of memory, temporary disk full)
is a refusal too:

- with `use_secondary_engine = ON`, InnoDB answers the query;
- with `FORCED` and in `FULL` scope, the statement fails with the reason.

DuckDB runs the heavy parts of a query (joins, aggregates, sorts) before the
first rows, so this covers the usual cases. An error after rows were sent
still reaches the client.

Most operators spill to the lake's `tmp/` directory (or
[`duckdb_tmp_path`](../reference/variables.md#duckdb_tmp_path)) above
[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit).
Some cannot, or not entirely, and then DuckDB runs out of memory. Measured
cases: `COUNT(DISTINCT ...)` per group, `GROUP_CONCAT`, window functions;
for example, on TPC-H at scale factor 10,
`SELECT l_returnflag, COUNT(DISTINCT l_comment) FROM LINEITEM GROUP BY 1`
ran out of memory at a 256 MB limit, while the same query without
`GROUP BY` spilled and finished.

Out of memory has its own refusal reason, followed by DuckDB's message:

```text
out_of_memory: DuckDB ran out of memory (duckdb_memory_limit = N MB):
raise it, or run fewer heavy queries at once (...)
```

It is counted in
[`duckdb_offload_out_of_memory`](../reference/status.md#duckdb_offload_out_of_memory).
Other DuckDB errors keep the reason `duckdb_execution: <DuckDB error>`; for
a full temporary disk, check the disk of `tmp/`.

Many concurrent memory-heavy queries (large joins, aggregations, sorts)
together exceed `duckdb_memory_limit` and spill, and then all of them slow
down (TPC-H with 16 streams: 94 GB spilled, none with the queries alone).
`duckdb_max_concurrent_queries` caps the offloaded queries that compute in
DuckDB at the same time. The waits are counted in
[`duckdb_query_waits`](../reference/status.md#duckdb_query_waits) and
[`duckdb_query_wait_us`](../reference/status.md#duckdb_query_wait_us)
(per lane with the suffixes `_short` and `_heavy`). Many waits with little
spill: raise it. See [Resources](../config/resources.md).

### In the applier

The applier shares `duckdb_memory_limit` with the queries. When heavy
queries hold the memory and a batch cannot be committed, the applier does
not stop. DuckDB rolled the batch back, so the applier waits and commits
the same batch again, after 1, 2, 4, 8 and 16 seconds, then every 30
seconds, until it fits. Meanwhile:

- `duckdb_apply_reader_state` is `waiting for DuckDB memory (retry N in S s): <DuckDB error>`;
- the copies fall behind (`DUCKDB_TABLES.APPLY_LAG_SECONDS`);
- each retry writes a warning to the error log and is counted in
  [`duckdb_apply_out_of_memory_retries`](../reference/status.md#duckdb_apply_out_of_memory_retries).

Nothing is lost or applied twice, since the data and the applied position
commit together. `duckdb_enable = OFF` stops the wait, and at the next start
the applier reads the batch again from the applied position. If the retries
keep growing, raise `duckdb_memory_limit` or lower
`duckdb_max_concurrent_queries`.

A transaction larger than a batch (more rows than
[`duckdb_apply_batch_max_rows`](../reference/variables.md#duckdb_apply_batch_max_rows),
or more bytes than
[`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes))
is written in pieces inside one DuckDB transaction, which DuckDB holds in
memory until it commits. If it does not fit, DuckDB rolls it all back and
the applier reads the whole transaction again from its start, after the
same waits. The state is then
`waiting for DuckDB memory (retry N in S s): large transaction <gtid>: <DuckDB error>`,
with a warning per retry and `duckdb_apply_out_of_memory_retries` counting.
A transaction that can never fit keeps the applier waiting: raise
`duckdb_memory_limit` (the next retry succeeds) or lower the memory the
queries take.

Any other commit error still stops the applier in `error:` state.

## History requests table {#history-requests-table}

```sql
SELECT ID, KIND, TABLE_SCHEMA, TABLE_NAME, FORCE_LIVE, ROWS_CHANGED,
       LIVE_ROWS_CHANGED, STATE, REQUESTED_BY, REQUESTED_AT
  FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS ORDER BY ID;
```

`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` has one row per history
request applied on this server: `duckdb_history_delete`,
`duckdb_history_update`, `duckdb_history_restore` and
`duckdb_history_import` (see [History requests](../using/history-requests.md)), read from
`lake.__mysql.history_requests`. Like `DUCKDB_TABLES`, it needs the
`PROCESS` privilege.

| Column | Content |
|---|---|
| `ID` | The request id, this server's own. |
| `MODE` | `local` or `replicated`. |
| `KIND` | `DELETE`, `UPDATE`, `RESTORE` or `IMPORT`. |
| `TABLE_SCHEMA`, `TABLE_NAME` | The table. |
| `FORCE_LIVE` | Whether `force` was given. |
| `ROWS_CHANGED` | Rows deleted, updated, restored or imported. |
| `LIVE_ROWS_CHANGED` | Live rows changed with `force` (the copy became `DIVERGED`). |
| `STATE` | `done`, `undone`, `final`, `final (purge)`, `final (DDL)`, ... |
| `UNDO_MODE` | `table`, `skipped (session)`, `none`, `none (live rows)`. |
| `UNDO_UNTIL` | The end of the undo window; NULL without undo. |
| `REQUESTED_BY` | `user@host`. |
| `REQUESTED_AT` | When the request ran. |
| `STATEMENT` | The statement as written. |
| `GTID`, `REQUEST_KEY` | Replicated requests: the request's transaction and the source's key, the same on every server. |

## Reading the lake while MySQL is down {#reading-the-lake}

The copies are a native DuckDB database file, `repository.duckdb`, in
[`duckdb_data_path`](../reference/variables.md#duckdb_data_path) (default
`<datadir>/duckdb_data`). With MySQL stopped, DuckDB itself can read it.

We use `duckq` (`project_duckdb/tools/duckq.c` in the source tree), built
from the same DuckDB libraries as the plugin, so the versions match (DuckDB
v2.0.1). Replace `<build-dir>` with the server's build directory and
`<source-dir>` with the source tree:

```bash
B=<build-dir>
L=$B/extra/duckdb/install/lib
clang++-21 -x c <source-dir>/project_duckdb/tools/duckq.c -x none \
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

From a running server, [`duckdb_export`](import-export.md#export) writes
the copies to Parquet, CSV or JSON files, and
[`duckdb_history_import`](import-export.md#history-import) and
[`duckdb_import`](import-export.md#live-import) read such files back (see
[Import and export](import-export.md)). Reading the file directly, as
above, is for a stopped server.

What to know when reading the tables:

- **Names:** MySQL schema `db`, table `t` is `lake.db.t`. The registry of
  copies is `lake.__mysql.tables`.
- **History tables:** the column `__archived_at` is NULL for live rows and
  holds the purge time for archived rows. `WHERE "__archived_at" IS NULL`
  gives what InnoDB has.
- **Hidden columns:** `__w_<col>` holds MySQL's sort weight (BLOB) for
  collations that DuckDB cannot compare; `__n_<col>` holds the ENUM index or
  the SET bitmask (see [Data types](../using/tables.md#data-types)).
- **Values as stored:**
    - strings: UTF-8, CHAR without trailing spaces;
    - TIMESTAMP: in UTC;
    - TIME: signed microseconds (`t / 1000000` gives seconds);
    - YEAR and BIT: numbers;
    - ENUM and SET: their string value.
- **Read only:** always attach with `READ_ONLY`. A change made outside MySQL
  is not in InnoDB and is not known to the applier, so the copy would no
  longer match.
- **MySQL must be stopped:** while it runs, mysqld holds a lock on the lake
  file, and the attach fails with `Could not set lock on file ...
  Conflicting lock is held in .../mysqld`. To read while MySQL runs, query
  through MySQL (`use_secondary_engine = FORCED`), or copy the whole
  `duckdb_data` directory while MySQL is stopped and read the copy.
- **Other DuckDB clients:** the DuckDB CLI or the Python package also work
  if their DuckDB version matches the plugin's (v2.0.1, the
  `extra/duckdb/duckdb` submodule). A different version may refuse the file
  or, worse, upgrade it.

!!! warning
    Never open the lake read-write with another DuckDB client, and never
    with a DuckDB version different from the plugin's.

## Test helpers

`project_duckdb/duckdb_test_helpers.sql` in the source tree holds helpers
for tests: progress we can watch, and a clean stop.
