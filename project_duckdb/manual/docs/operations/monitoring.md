# Monitoring

This page describes how we monitor DUCKDB_SE: the status variables to
watch, the `INFORMATION_SCHEMA` tables and Performance Schema stages that
show the copies and the work in progress, and a ready-made dashboard and
custom queries for
[Percona Monitoring and Management](https://docs.percona.com/percona-monitoring-and-management/)
(PMM) or any Grafana with a Prometheus-compatible data source.

How to act on what we see is described in [Troubleshooting](troubleshooting.md).

## Sources of information

| Source | What it shows |
|---|---|
| `SHOW GLOBAL STATUS LIKE 'duckdb%'` | Counters and gauges of the applier, the query offload, the executor pool, DuckDB's memory and WAL. Every variable is described in [Status variables](../reference/status.md). Counters restart at 0 when the server starts. |
| `INFORMATION_SCHEMA.DUCKDB_TABLES` | One row per copy: state, apply lag, refresh progress (see [Which tables are in the lake](troubleshooting.md#tables-in-the-lake)). |
| `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` | One row per history request (see [History requests table](troubleshooting.md#history-requests-table)). |
| `SHOW PROCESSLIST`, `performance_schema.processlist` | Sessions computing in DuckDB, waiting to run, waiting for the applier, waiting for a copy refresh, loading a copy. |
| Performance Schema stages `stage/duckdb/%` | The same states, with `WORK_COMPLETED` / `WORK_ESTIMATED` for loads and refreshes (see [Performance Schema stages](../reference/stages.md) and the [MySQL Performance Schema](https://dev.mysql.com/doc/refman/9.7/en/performance-schema.html)). |
| The error log | Loads, refreshes, applier errors, retries; progress at the information level. |

[`duckdb_version`](../reference/status.md#duckdb_version) gives the plugin
version, the git commit it was built from (`-dirty` when built with
uncommitted changes) and the DuckDB library version. It is also in
`INFORMATION_SCHEMA.PLUGINS.PLUGIN_DESCRIPTION` and in the error log at
startup.

## Key numbers

| Status variable | Meaning |
|---|---|
| [`duckdb_enabled`](../reference/status.md#duckdb_enabled) | The lake is open. |
| [`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code) | The applier state as a number: 0 idle, 1 reading, 2 waiting to commit, 3 committing, 4 refreshing a copy, 5 error, 6 stopped, 7 waiting for DuckDB memory. The text is in [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state). |
| [`duckdb_apply_lag_seconds`](../reference/status.md#duckdb_apply_lag_seconds) | Age of the oldest transaction committed in MySQL and not yet in DuckDB (from its `immediate_commit_timestamp`); 0 when everything is applied. Per table: `DUCKDB_TABLES.APPLY_LAG_SECONDS`. |
| [`duckdb_apply_lag_bytes`](../reference/status.md#duckdb_apply_lag_bytes) | Binary log between the applied position and the end of the binary log, across files. |
| [`duckdb_memory_used_bytes`](../reference/status.md#duckdb_memory_used_bytes) / [`duckdb_temp_spill_bytes`](../reference/status.md#duckdb_temp_spill_bytes) | DuckDB memory in use and data spilled to its temporary directory (from `duckdb_memory()`), sampled about every 5 seconds by the applier thread. |
| [`duckdb_wal_bytes`](../reference/status.md#duckdb_wal_bytes) | Size of DuckDB's WAL, read from the file at each `SHOW STATUS`; it rises to about `duckdb_checkpoint_threshold` and drops to 0 at each checkpoint. |
| [`duckdb_lake_file_bytes`](../reference/status.md#duckdb_lake_file_bytes), [`duckdb_lake_used_bytes`](../reference/status.md#duckdb_lake_used_bytes), [`duckdb_lake_free_bytes`](../reference/status.md#duckdb_lake_free_bytes) | The lake file on disk and the used and free space inside it. The file does not shrink by itself; freed blocks (after a checkpoint) are reused before it grows. [`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake) gives the free space back. Per copy: `DUCKDB_TABLES.DATA_BYTES`. |
| [`duckdb_apply_binlog_held_bytes`](../reference/status.md#duckdb_apply_binlog_held_bytes) | Binary log the server cannot purge because the applier still needs it. It grows while the applier is behind or stuck, and with it the disk used by the binary logs. |
| [`duckdb_apply_time_read_us`](../reference/status.md#duckdb_apply_time_read_us), [`duckdb_apply_time_write_us`](../reference/status.md#duckdb_apply_time_write_us), [`duckdb_apply_time_commit_us`](../reference/status.md#duckdb_apply_time_commit_us), [`duckdb_apply_time_refresh_us`](../reference/status.md#duckdb_apply_time_refresh_us) | Where the applier's time goes since it started: reading and decoding the binary log, writing batches in DuckDB, the applied position and COMMIT, refreshes after DDL made by the applier itself. |
| [`duckdb_offload_time_us`](../reference/status.md#duckdb_offload_time_us) | Total time in DuckDB of the queries counted in [`duckdb_offload_queries`](../reference/status.md#duckdb_offload_queries). |
| [`duckdb_apply_last_batch`](../reference/status.md#duckdb_apply_last_batch) | The last committed batch, as text: `transactions,rows,milliseconds`. |

Useful ratios (in PromQL, over the PMM metric names below):

- `rate(time_..._us) / 1e6`: the share of each second the applier spends in
  each part. Near 100% in total, the applier is saturated.
- `rate(duckdb_apply_time_write_us) / rate(duckdb_apply_batches)`: the
  write time per batch.
- `rate(duckdb_offload_time_us) / rate(duckdb_offload_queries)`: the average
  offloaded query time.

## PMM and Grafana

The source tree holds a dashboard and PMM custom queries in
[`project_duckdb/monitoring/`](https://github.com/Tusamarco/percona-server-duckdb-se/tree/duckdb-beta/project_duckdb/monitoring):

| File | Content |
|---|---|
| `duckdb_pmm_dashboard.json` | The Grafana dashboard "MySQL DuckDB Secondary Engine". Import it into PMM 3, or into any Grafana with a Prometheus or VictoriaMetrics data source. |
| `queries-duckdb-medium.yml` | PMM custom queries: the copies, the sessions by DuckDB state (running, waiting to run per lane, ...), load and refresh progress, the code of the last refusal. |
| `queries-duckdb-low.yml` | PMM custom query at low resolution (once a minute): the size of each copy (`DUCKDB_TABLES.DATA_BYTES`), kept apart because it scans each copy's storage metadata. |
| `make_dashboard.py` | Generates the dashboard JSON. Panels are edited there; run `python3 make_dashboard.py`. |

!!! note
    The custom queries and the dashboard are written from the plugin's
    status variables and PMM's documented formats, and have not yet been
    run against a live PMM. Check them on the first install (step 3 below).

### Where the metrics come from

**Status variables need nothing.** PMM's `mysqld_exporter` already collects
`SHOW GLOBAL STATUS` and `SHOW GLOBAL VARIABLES`. Every numeric `duckdb_*`
status variable becomes `mysql_global_status_duckdb_*` (for example
`mysql_global_status_duckdb_offload_queries`), and every numeric system
variable `mysql_global_variables_duckdb_*`. `duckdb_enabled` (`ON` / `OFF`)
becomes 1 / 0. Text values are skipped by the exporter, for example
`duckdb_apply_last_batch`.

**Per-table state, progress and refusal reason come from the custom
queries** in `queries-duckdb-medium.yml`. Metric names are
`<query name>_<column>`, for example `mysql_duckdb_tables_copy`:

| Query | Reads | Metrics |
|---|---|---|
| `mysql_duckdb_tables` | `INFORMATION_SCHEMA.DUCKDB_TABLES` | One series per copy, labeled with schema, table, state and history flag: `copy` (always 1), `refresh_rows_done`, `refresh_rows_total`. |
| `mysql_duckdb_stages` | `performance_schema.events_stages_current`, stages `stage/duckdb/%` | One series per stage, never per connection: `running`, `work_completed`, `work_estimated`. Needs the stage instruments and consumer (step 2). |
| `mysql_duckdb_sessions` | `performance_schema.processlist` | One series per DuckDB state (running query in DuckDB, waiting to run in each lane, waiting for applier, waiting for copy refresh, copy load): `sessions` and `oldest_seconds`. No stage consumer needed. |
| `mysql_duckdb_last_refusal` | `performance_schema.global_status` | The reason code of `duckdb_offload_last_refusal` as a label (`unsupported_function`, not the function name), so the set of series stays small: `info` (always 1). |

| `mysql_duckdb_table_size` (in `queries-duckdb-low.yml`) | `INFORMATION_SCHEMA.DUCKDB_TABLES` | One series per copy, labeled with schema and table: `data_bytes`, the storage blocks of the copy. |

The queries take no server-wide lock (they do not read
`performance_schema.log_status`). They run at PMM's medium resolution,
except `mysql_duckdb_table_size`, at low resolution: `DATA_BYTES` scans each
copy's storage metadata, which grows with the copy.

### Install

**1. MySQL user for PMM.** The standard PMM grants are enough; `PROCESS` is
what `INFORMATION_SCHEMA.DUCKDB_TABLES` needs:

```sql
GRANT SELECT, PROCESS, REPLICATION CLIENT, RELOAD, BACKUP_ADMIN ON *.* TO 'pmm'@'127.0.0.1';
```

**2. Performance Schema stages (optional).** Needed only for the stage rows
of the "Refresh / load progress" panel; the refresh progress from
`DUCKDB_TABLES` works without them. In `my.cnf`:

```ini
[mysqld]
performance-schema-instrument            = 'stage/duckdb/%=ON'
performance-schema-consumer-events-stages-current = ON
```

or at runtime:

```sql
UPDATE performance_schema.setup_instruments SET ENABLED = 'YES', TIMED = 'YES'
 WHERE NAME LIKE 'stage/duckdb/%';
UPDATE performance_schema.setup_consumers SET ENABLED = 'YES'
 WHERE NAME = 'events_stages_current';
```

**3. Custom queries, on the MySQL host:**

```bash
sudo rsync -av queries-duckdb-medium.yml \
  /usr/local/percona/pmm/collectors/custom-queries/mysql/medium-resolution/
sudo rsync -av queries-duckdb-low.yml \
  /usr/local/percona/pmm/collectors/custom-queries/mysql/low-resolution/
sudo systemctl restart pmm-agent
```

Check that the metrics arrive, in PMM's Explore view or on the host:

```bash
curl -s -u pmm:<agent id> http://127.0.0.1:<exporter port>/metrics | grep -E 'mysql_duckdb_|global_status_duckdb'
```

`pmm-admin list` shows the exporter's port and agent id. If the metrics do
not arrive, the exporter logs why: `journalctl -u pmm-agent | grep -i custom`.

**4. Dashboard.** In PMM 3: **Dashboards > New > Import**, upload
`duckdb_pmm_dashboard.json` and pick a folder (for example "MySQL"). The
data source variable defaults to PMM's `Metrics`; in another Grafana,
choose the Prometheus data source.

See the [PMM documentation](https://docs.percona.com/percona-monitoring-and-management/)
for custom queries, dashboards and alert rules in general.

### What the dashboard shows

| Row | Panels | Metrics |
|---|---|---|
| Overview | Plugin ON/OFF, applier state, lag (seconds, binary log bytes), average offloaded query time, offload ratio, DDL failures, copies by state, history copies, stale copies, last refusal code | `duckdb_enabled`, `duckdb_apply_reader_state_code`, `duckdb_apply_lag_*`, `duckdb_offload_time_us`, `duckdb_offload_queries` / `_refused`, `duckdb_apply_ddl_failures`, `mysql_duckdb_tables_copy`, `mysql_duckdb_last_refusal_info` |
| Offloaded queries now | Queries running, computing in DuckDB, waiting to run, oldest wait to run, memory used %, spill; queries by state over time (running and waiting per lane, applier, copy refresh) against `duckdb_max_concurrent_queries`; average wait per query (per lane, executor thread); memory and spill; oldest session per state; waits per second | `duckdb_queries_running`, `duckdb_queries_running_short` / `_heavy`, `mysql_duckdb_sessions_*`, `duckdb_query_wait*`, `duckdb_executor_queue_wait*`, `duckdb_offload_waits`, `duckdb_memory_used_bytes`, `duckdb_temp_spill_bytes` |
| Query offload | Queries run / refused / EXPLAIN per second, offload ratio, average offloaded query time, read-your-own-writes waits and timeouts, FULL scope guard, DECIMAL reruns | `duckdb_offload_*`, `duckdb_guard_*` |
| Binlog applier | Transactions and row events read, rows decoded / changes / written, batches / large transactions / pieces / batches closed by the byte cap / out-of-memory retries, lag in seconds and bytes, the applier's busy time by part (read, write, commit, refresh: near 100% it is saturated), write and commit time per batch | `duckdb_apply_*` |
| History and DDL | Archived rows, purge transactions, archived rows changed by `duckdb_history_delete` / `_update` and refused requests, DDL refreshes / renames / deferred / failures | `duckdb_apply_archived_rows`, `_purge_transactions`, `duckdb_history_request_rows`, `_request_failures`, `duckdb_history_undo_rows_final`, `_ddl_*` |
| Copies and progress | A table of every copy (state colored), progress bars of refreshes and of loads / DDL waits by stage | `mysql_duckdb_tables_*`, `mysql_duckdb_stages_*` |
| DuckDB engine | Memory used against `duckdb_memory_limit`, spill to disk; WAL size against `duckdb_checkpoint_threshold` (a saw-tooth: each drop is a checkpoint); the largest applier batch against `duckdb_apply_batch_max_bytes` | `duckdb_memory_used_bytes`, `duckdb_temp_spill_bytes`, `duckdb_wal_bytes`, `duckdb_apply_batch_memory_max` |
| Storage space | The lake file's size and the used and free space inside it; the binary logs held for the applier against those not applied yet; the size of the largest 10 copies | `duckdb_lake_file_bytes`, `duckdb_lake_used_bytes`, `duckdb_lake_free_bytes`, `duckdb_apply_binlog_held_bytes`, `duckdb_apply_lag_bytes`, `duckdb_binlog_disk_free_bytes`, `duckdb_binlog_disk_stop`, `mysql_duckdb_table_size_data_bytes` |
| Executor | Busy threads against `duckdb_executor_threads`, queued tasks, tasks per second, tasks that waited and their wait; offloaded queries running per lane against `duckdb_max_concurrent_queries` and `duckdb_short_queries_reserved`, waits per lane, lanes chosen from earlier runs | `duckdb_executor_*`, `duckdb_queries_running_*`, `duckdb_query_waits_*`, `duckdb_lane_history_*` |
| Configuration | Memory limit, threads, batch settings, offload thresholds | `mysql_global_variables_duckdb_*` |

## Alerts

Suggested alert rules, for Grafana alerting or PMM alert rules:

| Alert | Expression |
|---|---|
| Applier stopped | `mysql_global_status_duckdb_apply_reader_state_code == 5` |
| DuckDB out of memory | `increase(mysql_global_status_duckdb_apply_out_of_memory_retries[10m]) > 0` or `increase(mysql_global_status_duckdb_offload_out_of_memory[10m]) > 5`: raise `duckdb_memory_limit` or lower `duckdb_max_concurrent_queries` |
| Applier behind | `mysql_global_status_duckdb_apply_lag_seconds > 60` for 10 minutes |
| A copy went stale | `increase(mysql_global_status_duckdb_apply_ddl_failures[10m]) > 0` |
| Queries fall back | `rate(mysql_global_status_duckdb_offload_wait_timeouts[5m]) > 0` |
| DuckDB spills | `mysql_global_status_duckdb_temp_spill_bytes > 0` for 10 minutes |
| Binary logs held for the applier | `mysql_global_status_duckdb_apply_binlog_held_bytes > 10e9` (choose the threshold from the free disk of the binary log directory) |
| Writes stopped for the binary log disk | `mysql_global_status_duckdb_binlog_disk_stop == 1` ([Troubleshooting](troubleshooting.md#binlog-disk)) |
| DuckDB memory near the limit | `mysql_global_status_duckdb_memory_used_bytes / mysql_global_variables_duckdb_memory_limit > 0.9` |
| Executor saturated | `mysql_global_status_duckdb_executor_queue_length > 0` for 5 minutes |
| Queries wait to run | `rate(mysql_global_status_duckdb_query_wait_us[5m]) / 1e6 > 1` for 10 minutes |
| Short queries wait | `rate(mysql_global_status_duckdb_query_wait_us_short[5m]) / 1e6 > 0.1` for 10 minutes: raise `duckdb_short_queries_reserved` |
| A query waits long to run | `mysql_duckdb_sessions_oldest_seconds{state=~"waiting to run in DuckDB.*"} > 60` |
| Spill at the concurrency limit | `mysql_global_status_duckdb_temp_spill_bytes > 0 and mysql_global_status_duckdb_queries_running >= mysql_global_variables_duckdb_max_concurrent_queries` for 10 minutes (only when the variable is set, not 0) |

## Not covered yet

- The plugin's temporary directory (spills) is not measured by the plugin:
  `duckdb_temp_spill_bytes` is what DuckDB reports, node_exporter shows the
  file system.

## Older plugin builds

The dashboard reads the status variables of the current version. With an
older build, the panels whose metrics do not exist yet stay empty or at 0:

| Build before | Missing |
|---|---|
| 2026-12-29 (DWL-13 binary log disk) | `duckdb_binlog_disk_free_bytes`, `duckdb_binlog_disk_stop`. |
| 2026-12-28 (DWL-13 space) | `duckdb_lake_file_bytes`, `duckdb_lake_used_bytes`, `duckdb_lake_free_bytes`, `duckdb_apply_binlog_held_bytes`; `DUCKDB_TABLES.DATA_BYTES`, so the query `mysql_duckdb_table_size` fails (install `queries-duckdb-low.yml` only with this build). |
| 2026-12-18 (query lanes) | `duckdb_queries_running_short` / `_heavy`, `duckdb_query_waits_*`, `duckdb_lane_history_*` and the stages `waiting to run in DuckDB (short lane)` / `(heavy lane)`; the waits are named `duckdb_query_slot_waits` / `_wait_us`, the stage `waiting for query slot`. |
| 2026-12-13 | `duckdb_apply_time_*_us`: the applier busy time and time per batch panels. |
| 2026-11-27 | Query slots: `duckdb_queries_running`, `duckdb_query_slot_*`, `duckdb_max_concurrent_queries`, the stage `waiting for query slot`. |
| 2026-11-26 | The stage `running query in DuckDB`. |
| 2026-11-20 | The lag, state code, memory and query time status variables. |
| 2026-11-19 | The `REFRESH_ROWS_*` columns of `DUCKDB_TABLES` and the `stage/duckdb/%` stages. |

With a build from before 2026-11-19, replace the `mysql_duckdb_tables`
query with the one below and drop `mysql_duckdb_stages`:

```yaml
mysql_duckdb_tables:
  query: "SELECT TABLE_SCHEMA AS table_schema, TABLE_NAME AS table_name, STATE AS state, RETAIN_HISTORY AS retain_history, 1 AS copy FROM information_schema.DUCKDB_TABLES"
  metrics:
    - table_schema: {usage: "LABEL", description: "Schema"}
    - table_name: {usage: "LABEL", description: "Table"}
    - state: {usage: "LABEL", description: "LOADED, STALE, REFRESH_PENDING"}
    - retain_history: {usage: "LABEL", description: "YES for history copies"}
    - copy: {usage: "GAUGE", description: "Always 1"}
```
