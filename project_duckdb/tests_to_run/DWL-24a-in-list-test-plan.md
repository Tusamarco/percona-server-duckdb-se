<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-24 24a: the applier's IN list under sysbench

What we want to learn: whether the leftmost key values as an IN list next
to the applier's key join (24a) make the applier faster where it should,
and slower nowhere. DWL-24 decision 3: 24a is kept only if sysbench
confirms it.

What 24a changes: for the deletes and the archive marks of a batch (an
UPDATE reaches the copy as a delete of the old row plus an insert, so every
update counts), when the leftmost primary key column is an integer and the
batch has at most 16 distinct values of it, the statement gets `t.<col> IN
(<values>) AND` before the key join. Measured in DuckDB alone (DWL-24,
section 24a): 3 to 2.5 times faster when the values are few and far apart
(3 to 17 warehouses of 100), the same when they are a narrow range, slower
with many values (which is why the list stops at 16).

In TPC-C the leftmost key column is the warehouse for every table but
`item`, so the batch's warehouses decide it: few warehouses far apart per
batch, the list applies and should help; at `--scale=2` the list always
applies with 1 or 2 contiguous values and should change nothing.

No counter shows whether a batch used the list: each run below is built so
that it applies, or so that it does not.

## 0. Before the runs

1. **Two plugins, one server.** Release builds of the same Percona Server
   9.7.4, one `ha_duckdb.so` each:
   - **A** (before 24a): `duckdb-beta` at `e6b75db6683`;
   - **B** (24a): `duckdb-beta-dwl24` at its head (24b and 24c do not
     change the applier).

   ```bash
   git checkout e6b75db6683 && git submodule update extra/duckdb/duckdb
   make -j<n> duckdb && mkdir -p $BASE/plugins_A && rsync -av plugin_output_directory/ha_duckdb.so $BASE/plugins_A/
   git checkout duckdb-beta-dwl24 && git submodule update extra/duckdb/duckdb
   make -j<n> duckdb && mkdir -p $BASE/plugins_B && rsync -av plugin_output_directory/ha_duckdb.so $BASE/plugins_B/
   ```

   The other plugins of `plugin_dir` (if the server loads any) go into both
   directories. Switching is a restart with `plugin_dir` pointing to one or
   the other (a symbolic link `plugins` → `plugins_A` or `plugins_B` named in
   `my.cnf` makes it one command). The lake works with both: B adds two
   registry columns (`cluster_by`, `cluster_runs`) that A ignores.

2. **Server settings**: as for the DWL-11 runs (lake on NVMe, `sync_binlog
   = 1`, `innodb_flush_log_at_trx_commit = 1`); save them once, as in
   DWL-11 step 0.3. Check after each switch:

   ```sql
   SHOW GLOBAL STATUS LIKE 'duckdb_version';   -- the same DuckDB for A and B
   ```

3. **Tools**: sysbench and `sysbench-tpcc/duckdb` as in DWL-11,
   `perf/apply_sample.sh`, PMM ("Binlog applier" row).

4. Helpers (`M` as in DWL-11, with `-N -B`):

   ```bash
   wait_idle() {
     until [ "$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status
                WHERE VARIABLE_NAME = 'duckdb_apply_lag_bytes'")" = "0" ]; do sleep 5; done
   }
   use_build() {          # use_build A | use_build B
     <stop mysqld>; ln -sfn $BASE/plugins_$1 $BASE/plugins; <start mysqld>
     wait_idle; $M -e "SHOW GLOBAL STATUS LIKE 'duckdb_version'"
   }
   ```

## 1. The runs

Every run: 600 s of load, the sampler for 900 s (600 s + catch-up). Each
data set is prepared once; its runs alternate A, B, A, B (TPC-C data grows
with each run: alternating spreads that growth over both builds).

| Run | Data | Load | Batch limit (trx) | The list | Expected (B against A) |
|---|---|---|---|---|---|
| P1 | tpcc `--tables=1 --scale=100` (100 warehouses) | tpcc, `--threads=8` | 12 | applies: about 12 warehouses per batch (a few more with remote payments and stock), scattered | write ms per batch lower |
| P2 | P1's data | tpcc, `--threads=8` | 1000 (default) | does not apply: more than 16 warehouses per batch | the same |
| P3 | tpcc `--tables=10 --scale=2` (as DWL-11 R1) | tpcc, `--threads=64` | default | applies, 1 or 2 contiguous values | the same |
| P4 | as P3, history tables, schema aged (as DWL-11 R6) | tpcc, `--threads=64`, `--enable_purge=yes --purge_tag=on` | default | applies, also to archive marks | the same |
| P5 | oltp `--tables=4 --table-size=5000000` | `oltp_write_only`, `--threads=16` | default | does not apply: many scattered ids | the same |
| P6 | P5's data | `oltp_write_only`, `--threads=4` | 4 | applies to a single-column key, scattered ids | the same (neutral in DuckDB alone) |

P1's limit is 12, not 16: a TPC-C transaction can touch a second
warehouse (remote payments, remote stock), and a batch over 16 values
falls back to the join. P1 is the case 24a is for; P2 is its control on
the same data; P3 to P6 are
the usual loads, where 24a must not cost anything.

## 2. One run, step by step

The example is P1 with build A; change `RUN`, `BUILD`, the data options,
the threads and the batch limit per run.

```bash
cd sysbench-tpcc/duckdb
RUN=P1 BUILD=A THREADS=8 MAXTRX=12
OUT=~/dwl24a-results/$RUN-$BUILD-1; mkdir -p $OUT     # -2 for the second pair
O="--db-driver=mysql --mysql-host=<host> --mysql-port=<port> --mysql-user=<user> \
   --mysql-password=<password> --mysql-db=sbt24 --tables=1 --scale=100 --duckdb=on"
# P4 only: add --duckdb_history=orders,order_line,history to $O

# Once per data set (before the first run of P1, P3, P4, P5):
#   sysbench ./tpcc_duckdb.lua $O cleanup
#   sysbench ./tpcc_duckdb.lua $O --threads=32 prepare
#   sysbench ./tpcc_duckdb.lua $O --threads=10 duckdb_load
#   P4: age the schema as in the DWL-13 plan (age(), new_orders1 past o_id 3050)
#   P5: sysbench oltp_write_only <oltp options> prepare, then SECONDARY_LOAD of each sbtest table

use_build $BUILD
$M -e "SET GLOBAL duckdb_apply_batch_max_trx = $MAXTRX"
wait_idle
$M -e "SHOW GLOBAL STATUS LIKE 'duckdb%'" > $OUT/status_before.txt

MYSQL="$M" DURATION=900 INTERVAL=1 OUT=$OUT/apply.csv \
  /path/to/project_duckdb/perf/apply_sample.sh > $OUT/apply_summary.txt &
sysbench ./tpcc_duckdb.lua $O --threads=$THREADS --time=600 --report-interval=10 run \
  > $OUT/sysbench.out 2>&1
# P4: add --enable_purge=yes --purge_tag=on
# P5, P6: sysbench oltp_write_only <oltp options> --threads=$THREADS --time=600 run
wait

$M -e "SHOW GLOBAL STATUS LIKE 'duckdb%'" > $OUT/status_after.txt
$M -e "SET GLOBAL duckdb_apply_batch_max_trx = DEFAULT"
# after the second run of each pair: the copies equal to InnoDB
sysbench ./tpcc_duckdb.lua $O --threads=1 duckdb_check > $OUT/duckdb_check.out 2>&1
tail -2 $OUT/duckdb_check.out          # must say: duckdb_check PASSED
# P5, P6: SELECT duckdb_check_copy('sbt24.sbtest1') ... for each table: identical
```

No `--analytic_threads`: we measure the applier alone (offloaded queries
would share its executor threads and add noise).

## 3. What to send back

`~/dwl24a-results/` (one directory per run and build) and `settings.txt`;
from PMM, the "Binlog applier" row and the mysqld CPU for the time of the
runs.

## 4. How we read the results

From each `apply_summary.txt`: **write ms per batch** (the deletes, archive
marks and inserts of a batch; the list changes the first two), applier busy
time, lag p99, catch-up time. The pairs of a run give the noise (A-1
against A-2).

- **24a stays** if P1's write ms per batch is clearly lower with B (more
  than twice the noise) and P2 to P6 are within the noise (or within 5%).
- **24a is narrowed** if one of P3, P4 or P6 is slower beyond the noise:
  for example the list only when its values are not contiguous (P3 has
  contiguous values), or only for composite keys (P6).
- **24a is removed** if P1 does not gain: the join's own min/max pruning is
  enough at that scale.
- Any `duckdb_check` that does not pass stops the test: it is a bug, fixed
  first.

Results to `perf/results-<date>-dwl24a.txt` (the table of the four runs per
P, A against B), and the decision in DWL-24, section 24a.
