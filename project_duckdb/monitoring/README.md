<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# Monitoring the DuckDB plugin with PMM / Grafana

| File | What |
|---|---|
| `duckdb_pmm_dashboard.json` | Grafana dashboard "MySQL DuckDB Secondary Engine" (import into PMM 3 or any Grafana with a Prometheus / VictoriaMetrics source) |
| `queries-duckdb-medium.yml` | PMM custom queries: copies, sessions by DuckDB state (running, waiting to run per lane ...), load / refresh progress, last refusal code |
| `queries-duckdb-low.yml` | PMM custom query at low resolution (once a minute): size per copy (`DUCKDB_TABLES.DATA_BYTES`, which scans each copy's storage metadata) |
| `make_dashboard.py` | Generates the JSON; edit panels there and run `python3 make_dashboard.py` |

## Where the metrics come from

1. **Status variables: nothing to do.** PMM's `mysqld_exporter` already
   collects `SHOW GLOBAL STATUS` and `SHOW GLOBAL VARIABLES`. Every numeric
   `duckdb_*` status variable becomes `mysql_global_status_duckdb_*` (for
   example `mysql_global_status_duckdb_offload_queries`), every numeric
   variable `mysql_global_variables_duckdb_*`. `duckdb_enabled` (ON/OFF)
   becomes 1/0. Since 2026-11-20 the plugin gives the monitoring numbers
   directly:

   | Status variable | Meaning |
   |---|---|
   | `duckdb_apply_lag_seconds` | age of the oldest transaction committed in MySQL and not yet in DuckDB (its `immediate_commit_timestamp`); 0 when everything is applied |
   | `duckdb_apply_lag_bytes` | binary log between the applied position and the end of the binary log, across files |
   | `duckdb_apply_reader_state_code` | 0 idle, 1 reading, 2 waiting to commit, 3 committing, 4 refreshing a copy, 5 error, 6 stopped, 7 waiting for DuckDB memory (a batch commit is retried, DWL-12), 8 restoring backup (the applier replays a restored backup's binary log segment, DWL-14) |
   | `duckdb_memory_used_bytes` / `duckdb_temp_spill_bytes` | DuckDB memory and temporary storage (`duckdb_memory()`, sampled about every 5 s by the applier thread) |
   | `duckdb_wal_bytes` | Size of DuckDB's WAL, read from the file at each scrape; drops to 0 at each checkpoint (since 2026-12-19) |
   | `duckdb_lake_file_bytes`, `duckdb_lake_used_bytes`, `duckdb_lake_free_bytes` | size of `repository.duckdb` and the used and free blocks inside it (sampled about every 5 s; freed blocks count after a checkpoint) (since 2026-12-28) |
   | `duckdb_apply_binlog_held_bytes` | binary log files the server cannot purge because the applier still needs them; 0 when it works in the current file or is stopped (since 2026-12-28) |
   | `duckdb_apply_time_read_us`, `_write_us`, `_commit_us`, `_refresh_us` | where the applier's time goes since it started (DWL-11, 2026-12-13): reading and decoding the binary log, writing batches in DuckDB, the applied position and COMMIT, refreshes after DDL; `rate(...) / 1e6` is the share of each second, `rate(time_write_us) / rate(batches)` the time per batch. (`duckdb_apply_last_batch` is text, `transactions,rows,ms`: the exporter skips it.) |
   | `duckdb_offload_time_us` | total time in DuckDB of the queries counted in `duckdb_offload_queries`: `rate(time) / rate(queries)` is the average offloaded query time |

2. **Per-table state, progress, refusal reason: custom queries.**
   `queries-duckdb-medium.yml` reads `INFORMATION_SCHEMA.DUCKDB_TABLES` (one
   series per copy), the sessions in a DuckDB state now from
   `performance_schema.processlist` (count and oldest per state: computing
   in DuckDB, waiting to run in each lane, for the applier, for a copy refresh,
   copy load; no stage consumer needed), the Performance Schema stages
   `stage/duckdb/%` (aggregated by stage, never per connection) and the reason code of the
   last refusal (`unsupported_function`, not the function name). It takes
   no server-wide lock (no `performance_schema.log_status`).

## Install

### 1. MySQL user for PMM

The standard PMM grants are enough (PROCESS for
`INFORMATION_SCHEMA.DUCKDB_TABLES`):

```sql
GRANT SELECT, PROCESS, REPLICATION CLIENT, RELOAD, BACKUP_ADMIN ON *.* TO 'pmm'@'127.0.0.1';
```

### 2. Performance Schema stages (load and refresh progress)

Optional, for the "Refresh / load progress" panel (stage rows). In `my.cnf`:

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

The refresh progress of `DUCKDB_TABLES` works without them.

### 3. Custom queries (on the MySQL host)

```bash
sudo rsync -av queries-duckdb-medium.yml \
  /usr/local/percona/pmm/collectors/custom-queries/mysql/medium-resolution/
sudo rsync -av queries-duckdb-low.yml \
  /usr/local/percona/pmm/collectors/custom-queries/mysql/low-resolution/
sudo systemctl restart pmm-agent
```

Check that the metrics arrive (PMM: Explore, or on the host):

```bash
curl -s -u pmm:<agent id> http://127.0.0.1:<exporter port>/metrics | grep -E 'mysql_duckdb_|global_status_duckdb'
```

(`pmm-admin list` shows the exporter's port and agent id.) If they do not,
the exporter logs why: `journalctl -u pmm-agent | grep -i custom`.

### 4. Dashboard

PMM 3: **Dashboards > New > Import**, upload `duckdb_pmm_dashboard.json`,
pick a folder (for example "MySQL"). The data source variable defaults to
PMM's `Metrics`; in another Grafana choose your Prometheus source.

## What the dashboard shows

| Row | Panels | Metrics |
|---|---|---|
| Overview | plugin ON/OFF, applier state, lag (seconds, binlog bytes), average offloaded query time, offload ratio, DDL failures, copies by state, history copies, stale copies, last refusal code | `duckdb_enabled`, `duckdb_apply_reader_state_code`, `duckdb_apply_lag_*`, `duckdb_offload_time_us`, `duckdb_offload_queries` / `_refused`, `duckdb_apply_ddl_failures`, `mysql_duckdb_tables_copy`, `mysql_duckdb_last_refusal_info` |
| Offloaded queries now | queries running, computing in DuckDB, waiting to run, oldest wait to run, memory used %, spill; queries by state over time (running and waiting per lane, applier, copy refresh) against `duckdb_max_concurrent_queries`; average wait per query (per lane, executor thread); memory and spill; oldest session per state; waits per second | `duckdb_queries_running`, `duckdb_queries_running_short` / `_heavy`, `mysql_duckdb_sessions_*`, `duckdb_query_wait*`, `duckdb_executor_queue_wait*`, `duckdb_offload_waits`, `duckdb_memory_used_bytes`, `duckdb_temp_spill_bytes` |
| Query offload | queries run / refused / EXPLAIN per second, offload ratio, average offloaded query time, read-your-own-writes waits and timeouts, FULL scope guard, DECIMAL reruns | `duckdb_offload_*`, `duckdb_guard_*` |
| Binlog applier | transactions and row events read, rows decoded / changes / written, batches / large transactions / pieces / closed by the byte cap / retried out of memory, lag in seconds and bytes, the applier's busy time by part (read, write, commit, refresh: near 100% it is saturated), write and commit time per batch | `duckdb_apply_*` |
| History and DDL | archived rows, purge transactions, archived rows changed by `duckdb_history_delete` / `_update` and refused requests, DDL refreshes / renames / deferred / failures | `duckdb_apply_archived_rows`, `_purge_transactions`, `duckdb_history_request_rows`, `_request_failures`, `duckdb_history_undo_rows_final`, `_ddl_*` |
| Copies and progress | table of every copy (state colored), progress bars of refreshes and of loads / DDL waits by stage | `mysql_duckdb_tables_*`, `mysql_duckdb_stages_*` |
| DuckDB engine | memory used against `duckdb_memory_limit`, spill to disk; WAL size against `duckdb_checkpoint_threshold` (a saw-tooth: each drop is a checkpoint); the largest applier batch against `duckdb_apply_batch_max_bytes` | `duckdb_memory_used_bytes`, `duckdb_temp_spill_bytes`, `duckdb_wal_bytes`, `duckdb_apply_batch_memory_max` |
| Storage space | lake file size, used and free; binary logs held for the applier against those not applied; size of the largest 10 copies | `duckdb_lake_*_bytes`, `duckdb_apply_binlog_held_bytes`, `duckdb_apply_lag_bytes`, `mysql_duckdb_table_size_data_bytes` |
| Executor | busy threads against `duckdb_executor_threads`, queued tasks, tasks per second, tasks that waited and their wait; offloaded queries running per lane against `duckdb_max_concurrent_queries` and `duckdb_short_queries_reserved`, waits per lane, lanes chosen from earlier runs | `duckdb_executor_*`, `duckdb_queries_running_*`, `duckdb_query_waits_*`, `duckdb_lane_history_*` |
| Configuration | memory limit, threads, batch settings, offload thresholds | `mysql_global_variables_duckdb_*` |

Alert ideas (Grafana alerting / PMM alert rules):

| Alert | Expression |
|---|---|
| Applier stopped | `mysql_global_status_duckdb_apply_reader_state_code == 5` |
| DuckDB out of memory | `increase(mysql_global_status_duckdb_apply_out_of_memory_retries[10m]) > 0` or `increase(mysql_global_status_duckdb_offload_out_of_memory[10m]) > 5`: raise `duckdb_memory_limit` or lower `duckdb_max_concurrent_queries` |
| Applier behind | `mysql_global_status_duckdb_apply_lag_seconds > 60` for 10 min |
| A copy went stale | `increase(mysql_global_status_duckdb_apply_ddl_failures[10m]) > 0` |
| Queries fall back | `rate(mysql_global_status_duckdb_offload_wait_timeouts[5m]) > 0` |
| DuckDB spills | `mysql_global_status_duckdb_temp_spill_bytes > 0` for 10 min |
| Binary logs held for the applier | `mysql_global_status_duckdb_apply_binlog_held_bytes > 10e9` (choose the threshold from the free disk of the binary log directory) |
| DuckDB memory near the limit | `mysql_global_status_duckdb_memory_used_bytes / mysql_global_variables_duckdb_memory_limit > 0.9` |
| Executor saturated | `mysql_global_status_duckdb_executor_queue_length > 0` for 5 min |
| Queries wait to run | `rate(mysql_global_status_duckdb_query_wait_us[5m]) / 1e6 > 1` for 10 min |
| Short queries wait | `rate(mysql_global_status_duckdb_query_wait_us_short[5m]) / 1e6 > 0.1` for 10 min: raise `duckdb_short_queries_reserved` |
| A query waits long to run | `mysql_duckdb_sessions_oldest_seconds{state=~"waiting to run in DuckDB.*"} > 60` |
| Spill at the concurrency limit | `mysql_global_status_duckdb_temp_spill_bytes > 0 and mysql_global_status_duckdb_queries_running >= mysql_global_variables_duckdb_max_concurrent_queries` for 10 min (only when the variable is set, not 0) |

## Not covered yet

- The temporary (spill) directory on disk: `duckdb_temp_spill_bytes` is
  what DuckDB reports; node_exporter shows the file system.
- Not yet run against a live PMM: the queries and the dashboard are written
  from the plugin's status variables and PMM's documented formats; check
  them on the first install (step 3).

## Older plugin builds

Before 2026-12-28 (DWL-13 step 2) there are no `duckdb_lake_*_bytes`,
`duckdb_apply_binlog_held_bytes` and `DUCKDB_TABLES.DATA_BYTES`: the
Storage space panels stay empty, and `queries-duckdb-low.yml` fails (install
it only with a newer build). Before 2026-11-20 the lag, state code, memory and query time status
variables do not exist: those panels stay empty. Before DWL-11 11a
(2026-12-13) there are no `duckdb_apply_time_*_us`: the applier busy time
and time per batch panels stay empty. Before 2026-11-27 there
are no query slots (`duckdb_queries_running`, `duckdb_query_slot_*`,
`duckdb_max_concurrent_queries`) and no stages `running query in DuckDB`
(2026-11-26) / `waiting for query slot`: those panels stay empty or at 0.
Before DWL-12 (2026-12-18) the waits are `duckdb_query_slot_waits` /
`_wait_us` and the stage `waiting for query slot`, and there are no lanes
(`duckdb_queries_running_short` / `_heavy`, `duckdb_query_waits_*`,
`duckdb_lane_history_*`, the stages `waiting to run in DuckDB (short
lane)` / `(heavy lane)`): those panels stay empty. Before 2026-11-19 (T0)
`DUCKDB_TABLES` has no `REFRESH_ROWS_*` columns and there are no
`stage/duckdb/%` stages: replace the `mysql_duckdb_tables` query with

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

and drop `mysql_duckdb_stages`.
