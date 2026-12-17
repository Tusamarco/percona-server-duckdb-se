<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-11 11a: apply throughput measurements on thebeast

What we want to learn: how far behind the DuckDB copy falls under heavy
TPC-C writes, and **where the single applier spends its time** (reading
the binary log, writing batches in DuckDB, committing). The answer decides
what DWL-11 changes next: batch sizes (11b), the key search of the writes
(DWL-24), or parallel decoding (11e).

The runs repeat the measurement of 2026-12-07 (64 and 512 threads), now
with the timing counters, plus one point in between for the batch sizes
and one run with purges.

## 0. Before the runs

1. **Build**: release build of `duckdb-beta-dwl11` (11a included):
   Percona Server 9.7.4, DuckDB v2.0.1. A full rebuild: the previous
   release build had a 9.7.2 mysqld.
2. **Check the server** (the commit must be 11a's, DuckDB v2.0.1):

   ```sql
   SHOW GLOBAL STATUS LIKE 'duckdb_version';
   SHOW GLOBAL STATUS LIKE 'duckdb_apply_time%';   -- four rows
   ```

3. **Server settings**, as on 2026-12-07: `duckdb_threads = 40`,
   `duckdb_executor_threads = 40`, `duckdb_max_concurrent_queries = 20`,
   the lake on NVMe, `sync_binlog = 1`, `innodb_flush_log_at_trx_commit
   = 1`, `binlog_order_commits = ON`. Save them once:

   ```bash
   mysql -e "SHOW GLOBAL VARIABLES WHERE Variable_name LIKE 'duckdb%' OR Variable_name IN
     ('sync_binlog','innodb_flush_log_at_trx_commit','innodb_buffer_pool_size',
      'binlog_order_commits','binlog_transaction_compression','max_connections')" > settings.txt
   ```

4. **PMM**: import the new `project_duckdb/monitoring/duckdb_pmm_dashboard.json`
   (panels "Applier busy time" and "Time per batch" in "Binlog applier").
5. **Tools**: sysbench from Tusamarco/sysbench, `sysbench-tpcc/duckdb`,
   and `project_duckdb/perf/apply_sample.sh` from this branch.
6. **Data size**: `--tables=10 --scale=2`, as on 2026-12-07 (if the
   2026-12-07 runs used another size, use that one and write it in the
   results: the write cost grows with the table size).

## 1. The runs

| Run | `--threads` | `--analytic_threads` | Batch limits (trx / rows / delay ms) | Purges |
|---|---|---|---|---|
| R1 | 64 | 14 | 1000 / 100000 / 1000 (defaults) | no |
| R2 | 64 | 14 | 50000 / 5000000 / 5000 | no |
| R3 | 512 | 14 | 1000 / 100000 / 1000 (defaults) | no |
| R4 | 512 | 14 | 10000 / 1000000 / 2000 | no |
| R5 | 512 | 14 | 50000 / 5000000 / 5000 | no |
| R6 | 512 | 14 | 50000 / 5000000 / 5000 | yes, tagged (history tables) |

Each run: 900 s of load, then the sampler goes on for 300 s more to
measure how long the applier needs to catch up.

## 2. One run, step by step

The example is R3; change `RUN`, `THREADS` and the three limits per run.

```bash
cd sysbench-tpcc/duckdb
RUN=R3 THREADS=512 MAXTRX=1000 MAXROWS=100000 DELAY=1000
OUT=~/dwl11-results/$RUN; mkdir -p $OUT
M="mysql -h <host> -P <port> -u <user> -p<password>"     # also used by the sampler
O="--db-driver=mysql --mysql-host=<host> --mysql-port=<port> --mysql-user=<user> \
   --mysql-password=<password> --mysql-db=sbt --tables=10 --scale=2 --duckdb=on"
# R6 only: add --duckdb_history=orders,order_line,history to $O

# 1. Fresh data, so every run starts from the same tables
sysbench ./tpcc_duckdb.lua $O cleanup
sysbench ./tpcc_duckdb.lua $O --threads=32 prepare
sysbench ./tpcc_duckdb.lua $O --threads=10 duckdb_load

# 2. Batch limits of the run
$M -e "SET GLOBAL duckdb_apply_batch_max_trx = $MAXTRX,
              duckdb_apply_batch_max_rows = $MAXROWS,
              duckdb_apply_batch_max_delay_ms = $DELAY"

# 3. Wait until the applier is idle and nothing is behind
until [ "$($M -N -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status
          WHERE VARIABLE_NAME = 'duckdb_apply_lag_bytes'")" = "0" ]; do sleep 5; done
$M -e "SHOW GLOBAL STATUS LIKE 'duckdb%'" > $OUT/status_before.txt

# 4. Sampler (1200 s: 900 s of load + 300 s of catch-up), then the load
MYSQL="$M" DURATION=1200 INTERVAL=1 OUT=$OUT/apply.csv \
  /path/to/project_duckdb/perf/apply_sample.sh > $OUT/apply_summary.txt &
sysbench ./tpcc_duckdb.lua $O --threads=$THREADS --analytic_threads=14 \
  --analytic_mode=ON --time=900 --report-interval=10 run > $OUT/sysbench.out 2>&1
# R6 only: add --enable_purge=yes --purge_tag=on to the run line
date +%s > $OUT/load_end.txt
wait                                   # the sampler ends 300 s later

# 5. After the run
$M -e "SHOW GLOBAL STATUS LIKE 'duckdb%'" > $OUT/status_after.txt
sysbench ./tpcc_duckdb.lua $O --threads=1 duckdb_check > $OUT/duckdb_check.out 2>&1
tail -2 $OUT/duckdb_check.out          # must say: duckdb_check PASSED
```

`project_duckdb/perf/run_test.sh` runs R1-R6 in one go (Marco's version,
2026-12-14): 400 s of load per run, sampling until the applier has caught
up (at most 1500 s), `SUMMARY_FORMAT=csv` with one row per run in
`summary.csv`, R6 on schema `sbth` (history tables), duckdb_check per
schema at the end. It does not save `status_before.txt` /
`status_after.txt`. Edit its paths and credentials before running it.

Since 2026-12-14 the sampler also records the queries offloaded during
the run and their waits; summary columns `queries_per_s`,
`slot_waited_pct`, `slot_wait_ms_per_query`, `queue_waits`,
`queue_wait_ms_per_query` (every DuckDB call that waited over 1 ms for an
executor thread, the applier's included, divided per offloaded query) and
`ryw_waits` (read-your-writes waits, a count: they are not timed). A
summary.csv of earlier runs has 20 columns, the new one 26.

If the applier has not caught up 300 s after the load (the summary's
"last sample behind" is the end of the sampling), note the lag at the end
(last line of `apply.csv`) and let duckdb_check wait: it waits for the
applier itself. How long it waited is then the catch-up time.

## 3. What to send back, per run

The whole `~/dwl11-results/<run>/` directory:

| File | What it gives |
|---|---|
| `apply_summary.txt` | lag max / p50 / p95 / p99; applied transactions and rows per second; batches and transactions per batch; applier busy time and its split (read / write / commit / refresh); write and commit ms per batch; when it was last behind; DuckDB memory max |
| `apply.csv` | the same every second (lag curve, batch sizes over time) |
| `sysbench.out` | TPC-C throughput and latency every 10 s; per analytic query: runs, in DuckDB, average time, the applier lag the queries met |
| `load_end.txt` | when the load stopped: catch-up time = "last sample behind" minus 900 s |
| `status_before.txt`, `status_after.txt` | every DuckDB counter around the run |
| `duckdb_check.out` | the copy identical to InnoDB after the run (PASSED, or which lines differ) |

Once, for all runs: `settings.txt`, and from PMM for the time of each run
(screenshots or a PMM snapshot) the "Binlog applier" row, the mysqld CPU
and the NVMe disk utilization and throughput.

## 4. How we read the results

- **The lag is stable** when lag p99 stays flat over the run and the
  applier catches up within a few seconds after the load; **it grows**
  when the lag curve climbs and the catch-up takes minutes.
- **Applier busy near 100%**: the single applier is the limit. Then the
  split says why:
  - **write** largest: the search of the batch's keys in big tables
    (DWL-24) and the appends; larger batches help up to a point (R3 →
    R4 → R5 shows how far);
  - **commit** largest: too many small batches; larger batches help;
  - **read** largest: decoding is the limit; parallel decoding (11e).
- **Applier busy well below 100%** with a growing lag: the time goes
  somewhere the counters do not see: the wait for the apply mutex at the
  start of a batch (held by a load, a refresh or a history request), or
  the batch delay; then we look at the CSV and PMM together.
- **R6 against R5**: the cost of the archive marks of the purges.
- From these numbers we set the lag target for the beta and the new
  default batch limits (11b).
