<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-24 24b: `cluster_by` at a large scale

What we want to learn, on a release build and tables of hundreds of
millions of rows:

1. what a date range gains when the copy is sorted by the date, against
   the copy in primary key order (the spike measured 3.8 ms against
   200 ms at 100M rows in DuckDB alone);
2. what the sort costs at the load (time, memory), and that the sorted
   runs keep the temporary directory empty: a run holds at most a quarter
   of `duckdb_memory_limit`, and nothing else is staged on disk;
3. how the number of runs (a smaller memory limit gives more runs) changes
   the gain;
4. how long a history resync holds the applier (the archived rows are
   copied in sorted runs inside T2, under the apply mutex);
5. optionally, what TPROC-H gains with ORDERS and LINEITEM clustered by
   their dates.

The table: TPC-H `ORDERS` at scale factor 100 (150M rows), HammerDB's
schema (`tpch/tpch_schema.sql`). Its key `O_ORDERKEY` is not in date
order, so a range of `O_ORDERDATE` finds rows in every row group of a copy
in key order.

## 0. Before the runs

1. **Build**: release build of `duckdb-beta-dwl24` (its head, with 24b's
   sorted runs and 24c), Percona Server 9.7.4, DuckDB v2.0.1.
2. **The TPROC-H schema at scale factor 100**, built by HammerDB as for
   the 2026-11-28 runs (`tpch/README.md`), the copies loaded. Database
   below: `tpch` (HammerDB's default; change `DB` if it differs).
3. **Settings**: the bench's usual ones; write down `duckdb_memory_limit`,
   `duckdb_threads` and where the spill directory is
   (`duckdb_tmp_path`, or `<lake>/tmp`):

   ```bash
   $M -e "SHOW GLOBAL VARIABLES LIKE 'duckdb%'" > settings.txt
   ```

4. Helpers (`M` = `mysql -N -B` with the bench's options; `LAKE` the lake
   directory, `TMP` the spill directory, `PIDFILE` mysqld's pid file,
   `ERRLOG` its error log, `R` the results directory):

   ```bash
   DB=tpch; R=~/dwl24b-results; mkdir -p $R
   # Space and memory every 2 s while a load runs: spill directory bytes,
   # lake file bytes, mysqld RSS (KiB). Started before each load, killed after.
   sample_space() {        # sample_space <label>
     while true; do
       echo "$(date +%s),$(du -sb $TMP | cut -f1),$(stat -c %s $LAKE/repository.duckdb),$(ps -o rss= -p $(cat $PIDFILE))"
       sleep 2
     done > $R/space-$1.csv
   }
   # A query, FORCED, one warm-up then 5 runs: the median in ms (the time
   # includes the client's connection, a few ms, the same for every run)
   q() {                   # q <label> "<sql>"
     $M -e "SET SESSION use_secondary_engine = FORCED; $2" > /dev/null
     for i in 1 2 3 4 5; do
       s=$(date +%s%N); $M -e "SET SESSION use_secondary_engine = FORCED; $2" > /dev/null
       echo $(( ($(date +%s%N) - s) / 1000000 ))
     done | sort -n | sed -n 3p | sed "s/^/$1 /"
   }
   queries() {             # queries <label>: the query set, one line per query
     {
       q Q1_day   "SELECT COUNT(*), SUM(O_TOTALPRICE) FROM $DB.ORDERS WHERE O_ORDERDATE = '1995-03-15'"
       q Q2_month "SELECT COUNT(*), SUM(O_TOTALPRICE) FROM $DB.ORDERS WHERE O_ORDERDATE BETWEEN '1995-03-01' AND '1995-03-31'"
       q Q3_year  "SELECT COUNT(*), SUM(O_TOTALPRICE) FROM $DB.ORDERS WHERE O_ORDERDATE BETWEEN '1995-01-01' AND '1995-12-31'"
       q Q4_cust  "SELECT COUNT(*), SUM(O_TOTALPRICE) FROM $DB.ORDERS WHERE O_CUSTKEY = 1234567"
       q Q5_all   "SELECT O_ORDERPRIORITY, COUNT(*) FROM $DB.ORDERS GROUP BY O_ORDERPRIORITY"
     } | tee $R/queries-$1.txt
   }
   load() {                # load <label>: SECONDARY_LOAD with the sampler
     sample_space $1 & S=$!
     $M -e "ALTER TABLE $DB.ORDERS SECONDARY_LOAD"
     kill $S
     grep "into the lake" $ERRLOG | tail -1 | tee $R/load-$1.txt
     $M -e "SELECT TABLE_NAME, CLUSTER_BY, CLUSTER_RUNS FROM INFORMATION_SCHEMA.DUCKDB_TABLES
            WHERE TABLE_SCHEMA = '$DB' AND TABLE_NAME = 'ORDERS'" | tee -a $R/load-$1.txt
   }
   ```

   Q1 to Q3 are the ranges the order helps; Q4 (another column) and Q5 (the
   whole table) are controls: the order must not make them slower.

## 1. Key order, then sorted by the date

| Step | Command | Expected |
|---|---|---|
| 1 | `queries keyorder` (the copy as loaded by HammerDB's setup: key order) | the baseline |
| 2 | `$M -e "ALTER TABLE $DB.ORDERS SECONDARY_UNLOAD"`, then `load keyorder` | the load time without a sort; `CLUSTER_BY` NULL |
| 3 | unload; `$M -e "ALTER TABLE $DB.ORDERS SECONDARY_ENGINE_ATTRIBUTE = '{\"cluster_by\": \"O_ORDERDATE\"}'"`; `load sorted` | error log `loaded tpch.ORDERS into the lake: 150000000 rows in X s, sorted by O_ORDERDATE in N runs`; N small with the bench's memory limit (1 when the table fits in a quarter of it); `space-sorted.csv`: the spill directory stays near 0 (far below the table's size); the lake file grows by about one copy, as for any reload |
| 4 | `queries sorted` | Q1 to Q3 much faster than step 1 (the spike: a month 3.8 ms against 200 ms); Q4 and Q5 about the same |
| 5 | the results of Q2 with and without the attribute (`SET SESSION use_secondary_engine = OFF` gives InnoDB's) | the same numbers |

## 2. More runs: a smaller memory limit

The run size is a quarter of `duckdb_memory_limit` divided by the row size
(InnoDB's mean row length, at least 16 bytes per column: about 150 bytes
for ORDERS), rounded down to whole row groups of 122,880 rows.

| Step | Command | Expected |
|---|---|---|
| 1 | `$M -e "SET GLOBAL duckdb_memory_limit = 4294967296"` (4G); unload; `load runs4g`; `queries runs4g` | about 7M rows per run: ~21 runs; the spill directory near 0; Q1 to Q3 between step 1.1 and 1.4 (a narrow range reads about one row group per run) |
| 2 | the same with `1073741824` (1G): `load runs1g`; `queries runs1g` | ~1.7M rows per run: ~85 runs; Q1 to Q3 slower than with 4G, still far below key order |
| 3 | `$M -e "SET GLOBAL duckdb_memory_limit = <the bench's value>"`; unload; `load sorted2` | as step 1.3 again |

These numbers say whether the default (a quarter of the memory limit) is
right, or whether a variable for the run size is needed (Marco,
2026-12-28: only if a measurement asks for it).

## 3. The order after writes

| Step | Command | Expected |
|---|---|---|
| 1 | 1% new orders, dates over the whole range: `INSERT INTO $DB.ORDERS SELECT O_ORDERDATE, O_ORDERKEY + 1000000000, O_CUSTKEY, O_ORDERPRIORITY, O_SHIPPRIORITY, O_CLERK, O_ORDERSTATUS, O_TOTALPRICE, O_COMMENT FROM $DB.ORDERS WHERE O_ORDERKEY % 100 = 0` (in chunks if the binary log or the undo log mind: `AND O_ORDERKEY BETWEEN ...`) | the applier appends them in commit order |
| 2 | `queries afterwrites` | Q1 to Q3 a little slower than 1.4 (the appended row groups hold every date) |
| 3 | unload, `load resorted`, `queries resorted` | as 1.4 again |
| 4 | `DELETE FROM $DB.ORDERS WHERE O_ORDERKEY > 1000000000` (chunks), unload, `load sorted3` | back to the table of section 1 |

## 4. History resync: the applier during T2

A history table of a quarter of ORDERS, sorted by the date, with 30% of
its rows archived (the oldest), then resynced while a light write load
runs on another table with a copy.

```bash
$M -e "CREATE TABLE $DB.ORDERS_H LIKE $DB.ORDERS;
       ALTER TABLE $DB.ORDERS_H SECONDARY_ENGINE = duckdb,
         SECONDARY_ENGINE_ATTRIBUTE = '{\"retain_history\": true, \"cluster_by\": \"O_ORDERDATE\"}'"
for lo in $(seq 0 10000000 600000000); do            # 37.5M rows, in key chunks
  $M -e "INSERT INTO $DB.ORDERS_H SELECT * FROM $DB.ORDERS
         WHERE O_ORDERKEY % 4 = 0 AND O_ORDERKEY >= $lo AND O_ORDERKEY < $lo + 10000000"
done
$M -e "ALTER TABLE $DB.ORDERS_H SECONDARY_LOAD"
# tagged purges of 1992-1993 (~30%), in chunks
until [ "$($M -e "SELECT COUNT(*) FROM $DB.ORDERS_H WHERE O_ORDERDATE < '1994-01-01'")" = 0 ]; do
  $M -e "SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
         DELETE FROM $DB.ORDERS_H WHERE O_ORDERDATE < '1994-01-01' LIMIT 50000;
         SET gtid_next = 'AUTOMATIC'"
done
```

(`sync_binlog = 1` is required for a history table; the purging user
needs `TRANSACTION_GTID_TAG`.)

| Step | Command | Expected |
|---|---|---|
| 1 | wait until the applier is idle; FULL count: `SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ COUNT(*) FROM $DB.ORDERS_H` and the live count | FULL - live = the rows purged |
| 2 | a light write load on another table with a copy (an insert every 0.1 s, as the loop of manual test 53), and `apply_sample.sh` (`DURATION=0`, Ctrl-C at the end) | lag near 0 |
| 3 | the resync: `ALTER TABLE $DB.ORDERS_H SECONDARY_LOAD` (a warning says the live rows are replaced); watch `SHOW PROCESSLIST` for the phases (`copying rows`, `committing`, `copying archived rows, swapping`) and note when each starts | T1 (the live rows, sorted in runs) does not hold the applier; during `copying archived rows, swapping` the applier waits: the sampler's lag grows for that time and drops after |
| 4 | stop the sampler: its summary's lag max is the time the applier was held; `DUCKDB_TABLES.CLUSTER_RUNS` | lag max ≈ the length of the T2 phase; runs = live runs + archived runs |
| 5 | FULL counts again; `SELECT duckdb_check_copy('$DB.ORDERS_H')`; a FULL range in the archived years, timed with `q` but `SET SESSION duckdb_history_scope = FULL` in the statement list | counts unchanged; identical; the archived range fast (archived rows sorted in their own runs) |
| 6 | cleanup: `DROP TABLE $DB.ORDERS_H`, then `SET SESSION duckdb_unload_history_confirm = ON; SET GLOBAL duckdb_discard_stale_copy = '$DB.ORDERS_H'` | the stale copy gone |

If the applier is held for long (minutes) in step 3, we look at moving the
sort of the archived rows out of T2 (DWL-24).

## 5. Optional: TPROC-H with clustered dates

ORDERS by `O_ORDERDATE` and LINEITEM (600M rows) by `L_SHIPDATE`, then the
TPROC-H power run of 2026-11-28 (1 VUser, `tpch/mysql_tproch_run.tcl`).
Q1, Q3, Q4, Q5, Q6, Q7, Q10, Q12, Q14 and Q15 filter on these dates. The
LINEITEM load also shows the sorted runs on the largest table (its spill
directory near 0). Compare per query with `perf/tproch-sf100-2026-11-28.tsv`
(same machine) and send the HammerDB output.

## 6. What to send back

`~/dwl24b-results/` (the `load-*.txt`, `queries-*.txt` and `space-*.csv`
files, the sampler output of section 4, the phase times noted in 4.3),
`settings.txt`, and the error log lines of the loads. Results go to
`perf/results-<date>-dwl24b.txt` and DWL-24, section 24b.
