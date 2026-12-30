<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-13 step 1: how the lake file grows, on the bench machine

What we want to learn: how `repository.duckdb` grows over days of writes,
how much of it is free space DuckDB could reuse, and what gives space back.
The answers decide DWL-13's design: whether a compaction is needed for
beta, offline or online, and when it should run (DWL-13 requirements 1-3).

Everything here is a draft to change: sizes, durations and the order of
the tests are suggestions.

## 0. Before the runs

1. **Build**: release build of `duckdb-beta` (DuckDB v2.0.1), the same
   for every test. Check:

   ```sql
   SHOW GLOBAL STATUS LIKE 'duckdb_version';
   ```

2. **The lake on its own disk if possible**, so `df` and `du` show only
   it. Write down the path; below it is `$LAKE` (the
   `duckdb_data_path`, or `<datadir>/duckdb_data`).
3. **DuckDB CLI v2.0.1** (the same version as the plugin, or it may
   refuse or upgrade the file), from
   https://github.com/duckdb/duckdb/releases/tag/v2.0.1. It is used only
   while the engine is OFF, always with `READ_ONLY`. It must run as the
   owner of `repository.duckdb` (usually `mysql`, mode 640): `$DUCK` in 0.6.
   Test A of 2026-12-22 lost its free-space numbers because the CLI could
   not read the file and its error went to the screen, not to the
   snapshot file.
4. **Settings**: defaults, except what the machine needs
   (`duckdb_memory_limit`, `duckdb_threads`). Keep
   `duckdb_checkpoint_threshold = 256M` (the default). Save them:

   ```bash
   mysql -e "SHOW GLOBAL VARIABLES LIKE 'duckdb%'" | tee -a settings.txt
   ```

5. **Workload**: sysbench-tpcc with `--duckdb=on` (as in the DWL-11
   runs). History tables for test C: `--duckdb_history=orders,order_line,history`.
   **Purges need aged data**: on a fresh schema they delete nothing.
   Age it first with a plain load until
   `SELECT MIN(m) FROM (SELECT MIN(no_o_id) m FROM new_orders1 GROUP BY no_w_id, no_d_id) t`
   is past about 3050 (step "age" in the tests below).
6. **Shell variables used by every step** (one shell per test; the
   sampler's shell needs them too). The same data size for all tests:

   ```bash
   cd sysbench-tpcc/duckdb
   export OUT=/opt/results/duckdb
   export MYSQL_PWD=dba
   export LAKE=/opt/mysql_instances/duck97/data/duckdb_data/
   export O="--mysql-host=127.0.0.1 --mysql-port=3306  --mysql-user=dba --mysql-password=dba --mysql-db=tpcc --db-driver=mysql --tables=10 --scale=2 --report-interval=1  --histogram --report_csv=yes  --stats_format=csv --db-ps-mode=disable --mysql-ssl=preferred --duckdb=on"
   M="mysql -udba -h127.0.0.1 -N -B"
   TABLES=10                              # the --tables of $O, used by the loops below
   R=$OUT/dwl13-results; mkdir -p $R
   # The DuckDB CLI as the owner of the lake file; the full path if duckdb
   # is not on that user's PATH (sudo resets it)
   DUCK="sudo -u $(stat -c %U $LAKE/repository.duckdb) /usr/local/bin/duckdb"
   ```

   Check it once before a test, with the engine OFF for a second: it must
   print a row with `free_blocks`, not an error.

   ```bash
   $M -e "SET GLOBAL duckdb_enable = OFF"
   $DUCK -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
             SELECT * FROM pragma_database_size();" 2>&1
   $M -e "SET GLOBAL duckdb_enable = ON"
   ```

7. **Privileges** of `dba`, besides what sysbench needs:
   `DUCKDB_HISTORY_READER` (FULL scope, test C) and
   `DUCKDB_HISTORY_ADMIN` plus `DELETE` on `tpcc` (test D):

   ```sql
   GRANT DUCKDB_HISTORY_READER, DUCKDB_HISTORY_ADMIN ON *.* TO dba@'127.0.0.1';
   ```

8. **Two helpers** used below, in the test's shell:

   ```bash
   # The applier has applied everything: no lag left
   wait_idle() {
     until [ "$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status
                WHERE VARIABLE_NAME = 'duckdb_apply_lag_bytes'")" = "0" ]; do sleep 5; done
   }
   # Ages the schema: plain load (no purge) in 10-minute runs until purges
   # can delete (new_orders1 past o_id 3050 in every district)
   age() {
     until [ "$($M -e "SELECT MIN(m) FROM (SELECT MIN(no_o_id) m FROM tpcc.new_orders1
                GROUP BY no_w_id, no_d_id) t")" -gt 3050 ]; do
       sysbench ./tpcc_duckdb.lua $O "$@" --threads=64 --time=600 run 2>&1 | tee -a $R/age-$TEST.out
     done
   }
   ```

## 1. The two measurements used by every test

**a. Sampler, every 5 minutes, while the server runs** (no pause, no
effect on the load). Leave it running in a `screen` for the whole test:

```bash
# the variables of 0.6; TEST is the test's letter, set in this shell too
# (test A wrote sizes-.csv without it)
CSV=$R/sizes-${TEST:?set TEST first}.csv
echo "time,file_bytes,wal_bytes,dir_bytes,wal_status_bytes,rows_written" | tee -a $CSV
while true; do
  F=$(stat -c %s $LAKE/repository.duckdb)
  W=$(stat -c %s $LAKE/repository.duckdb.wal 2>/dev/null || echo 0)
  D=$(du -sb $LAKE | cut -f1)
  S=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_wal_bytes'")
  ROWS=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_apply_rows_written'")
  echo "$(date +%F_%T),$F,$W,$D,$S,$ROWS" | tee -a $CSV
  sleep 300
done
```

**b. Free space snapshot, once a day and at the end of each test** (the
engine is OFF for a few seconds: offloaded queries run on InnoDB
meanwhile, FULL scope queries fail, the applier waits and catches up):

```bash
# snapshot <label>: one file per snapshot, $R/free-<test>-<label>.txt.
# With HIST=1 it also counts, per history table, all rows and archived rows
# (tests C and D), and the median order id of the archived order lines.
snapshot() {
  local F=$R/free-$TEST-$1.txt Q=""
  if [ "$HIST" = 1 ]; then
    for t in orders order_line history; do for i in $(seq 1 $TABLES); do
      Q="$Q SELECT '$t$i' AS tbl, COUNT(*) AS all_rows, COUNT(__archived_at) AS archived FROM lake.tpcc.$t$i UNION ALL"
    done; done
    Q="${Q% UNION ALL} ORDER BY tbl;"
    for i in $(seq 1 $TABLES); do
      Q="$Q SELECT 'order_line$i' AS tbl, quantile_disc(ol_o_id, 0.5) AS archived_median_o_id
              FROM lake.tpcc.order_line$i WHERE __archived_at IS NOT NULL;"
    done
  fi
  $M -e "SET GLOBAL duckdb_enable = OFF"     # closes the file, checkpoints the WAL
  ls -l $LAKE | tee -a $F
  # 2>&1: an error of the CLI goes into the file too
  $DUCK -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
             SELECT now(), * FROM pragma_database_size();
             SELECT schema_name, table_name, estimated_size
               FROM duckdb_tables() WHERE database_name = 'lake' ORDER BY 3 DESC;
             $Q" 2>&1 | tee -a $F
  $M -e "SET GLOBAL duckdb_enable = ON"
  grep -q free_blocks $F || echo "SNAPSHOT $1: no free_blocks in $F, see the error above" | tee -a $F
}
```

`pragma_database_size()` gives `total_blocks`, `used_blocks`,
`free_blocks` and `block_size`. **Free space = free_blocks x
block_size**: the part of the file DuckDB can reuse but does not give
back to the file system.

## 2. The tests

| Test | What | How long | What we read |
|---|---|---|---|
| A | Continuous writes, no history | 3 days | Does the file stop growing once the data size is stable (deleted rows' blocks reused), or does it keep growing? Free space each day |
| B | Unload and reload a large copy | 1 hour | After `SECONDARY_UNLOAD` of the biggest table: file size (expected the same), free blocks (expected to grow by about its size). After `SECONDARY_LOAD` again: does the file stay the same size (free blocks reused) or grow? |
| C | History: writes with tagged purges | 3 days | Growth with archived rows kept: bytes per archived row, from the file size and `SELECT COUNT(*)` in FULL scope |
| D | History requests | 1 hour, after C | `duckdb_history_delete` of a large share of the archived rows (for example the oldest half): free blocks after, and after `duckdb_history_undo_max_retention_days` expires the undo copy (or with undo OFF) |
| E | Offline compaction trial | 1 hour, after C or D | The size a compacted copy would have, and how long it takes (below) |

Order: A, then B on A's data; C on a fresh schema, then D and E on C's
data. Each test is meant to run as one script under `screen` or `nohup`
(the 3-day tests outlive a login; `$DUCK` checked as in 0.6),
with the variables and helpers of 0.6-0.8 in its shell (`TEST=<letter>`),
and the sampler 1a in a `screen` of its own
(started at the step that says so, stopped with Ctrl-C at the end of the
test).

### Test A: continuous writes, no history (3 days)

TPC-C only inserts, so without purges the data never stops growing and
the question "does the file stop growing" has no answer. A runs with
**untagged purges** (`--enable_purge=yes`, `--purge_tag` off): they reach
DuckDB as plain deletes, the data size levels off, and we see whether
DuckDB reuses the deleted rows' blocks. `--purge_weight=10` is a first
guess to balance the new orders (weight 10 of 23); if `order_line1`
still grows a lot from one day to the next, raise it for the next run.

```bash
TEST=A HIST=0
# 1. Fresh schema, the copies loaded, the schema aged (purges can delete)
sysbench ./tpcc_duckdb.lua $O cleanup
sysbench ./tpcc_duckdb.lua $O --threads=32 prepare
sysbench ./tpcc_duckdb.lua $O --threads=10 duckdb_load
age
wait_idle
$M -e "SHOW GLOBAL VARIABLES LIKE 'duckdb%'" | tee -a $R/settings-A.txt
# 2. Sampler 1a in another screen (TEST=A), then the day-0 snapshot
snapshot day0
$M -e "SELECT COUNT(*) FROM tpcc.order_line1" | tee -a $R/rows-A-day0.txt
# 3. The load, 3 days, in the background
sysbench ./tpcc_duckdb.lua $O --threads=64 --enable_purge=yes --purge_weight=10 \
  --time=259200 run 2>&1 | tee -a $R/A-sysbench.out &
SB=$!                                  # the pipeline (tee): it ends when sysbench ends
# 4. One snapshot every 24 hours while the load runs (day1, day2)
for d in 1 2; do
  sleep 86400
  kill -0 $SB 2>/dev/null || break     # the load ended early: go to step 5
  snapshot day$d
  $M -e "SELECT COUNT(*) FROM tpcc.order_line1" | tee -a $R/rows-A-day$d.txt
done
# 5. At the end: wait for the load and the applier, last snapshot, check
wait $SB
wait_idle
snapshot end
$M -e "SELECT COUNT(*) FROM tpcc.order_line1" | tee -a $R/rows-A-end.txt
sysbench ./tpcc_duckdb.lua $O --threads=1 duckdb_check 2>&1 | tee -a $R/A-check.out
tail -2 $R/A-check.out                 # must say: duckdb_check PASSED
# 6. Stop the sampler (Ctrl-C in its screen)
```

### Test B: unload and reload a large copy (1 hour, on A's data)

No load runs during B, so every change in the file comes from the unload
and the load.

```bash
TEST=B HIST=0
# 1. Sampler 1a in another screen (TEST=B); the applier idle
wait_idle
# 2. Before: the biggest copy is the first line of duckdb_tables() in the
#    snapshot (estimated_size); below it is order_line1, change it if not
snapshot before
T=tpcc.order_line1
$M -e "SELECT COUNT(*) FROM $T" | tee -a $R/rows-B.txt
# 3. Unload
time $M -e "ALTER TABLE $T SECONDARY_UNLOAD"
snapshot after-unload
# 4. Load again
time $M -e "ALTER TABLE $T SECONDARY_LOAD"
wait_idle
snapshot after-reload
# 5. A second cycle: do the free blocks get reused again, or does the
#    file grow at each cycle?
time $M -e "ALTER TABLE $T SECONDARY_UNLOAD"
snapshot after-unload2
time $M -e "ALTER TABLE $T SECONDARY_LOAD"
wait_idle
snapshot after-reload2
# 6. Check the copy, stop the sampler
$M -e "SELECT duckdb_check_copy('$T')" | tee -a $R/B-check.txt
```

The numbers to read: file size (`ls -l` at the top of each snapshot) and
`free_blocks`, in the five snapshots.

### Test C: history, writes with tagged purges (3 days)

```bash
TEST=C HIST=1
OH="$O --duckdb_history=orders,order_line,history"
# 1. Fresh schema; history copies loaded before any purge, so every purged
#    row is archived; the schema aged without purges
sysbench ./tpcc_duckdb.lua $OH --duckdb_unload_history=on duckdb_unload
sysbench ./tpcc_duckdb.lua $OH cleanup
sysbench ./tpcc_duckdb.lua $OH --threads=32 prepare
sysbench ./tpcc_duckdb.lua $OH --threads=10 duckdb_load
O="$OH" age                            # age() uses $O
wait_idle
$M -e "SHOW GLOBAL VARIABLES LIKE 'duckdb%'" | tee -a $R/settings-C.txt
# 2. Sampler 1a in another screen (TEST=C), then the day-0 snapshot
#    (archived counts are 0 here)
snapshot day0
# 3. The load with tagged purges, 3 days, in the background
sysbench ./tpcc_duckdb.lua $OH --threads=64 --enable_purge=yes --purge_tag=on \
  --time=259200 run 2>&1 | tee -a $R/C-sysbench.out &
SB=$!
# 4. One snapshot every 24 hours while the load runs (day1, day2)
for d in 1 2; do
  sleep 86400
  kill -0 $SB 2>/dev/null || break
  snapshot day$d
done
# 5. At the end
wait $SB
wait_idle
snapshot end
sysbench ./tpcc_duckdb.lua $OH --threads=1 duckdb_check 2>&1 | tee -a $R/C-check.out
tail -2 $R/C-check.out                 # must say: duckdb_check PASSED
# 6. Stop the sampler
```

Bytes per archived row, from two snapshots: (file size growth, or better
`used_blocks` growth x `block_size`) divided by the growth of the
archived counts. Live rows change too (new orders, purges), so we also
read the `estimated_size` of each table.

`duckdb_unload` in step 1 deletes the archived rows of an earlier run
(`--duckdb_unload_history=on`): skip it on a server that never had
history copies of `tpcc`.

### Test D: history requests (1 hour, after C)

We delete about half of the archived order lines with
`duckdb_history_delete`: tables 1-5 with an undo window (the rows are
marked, the space is given back when the request becomes final), tables
6-10 without undo (`duckdb_history_undo = OFF`, the rows are deleted at
once). No load runs during D.

**The whole test as one script: `DWL-13-test-D.sh`** (next to this plan;
the variables of 0.6 at its top). It starts the sampler itself, stops
before anything changes when a cut of step 2 selects no rows or not about
half (30-55%) of a table's archived rows, and stops before the requests
when the undo window of step 3 is not in place. The steps below are the
same, for reading or for running by hand.

```bash
TEST=D HIST=1
# 1. Sampler 1a in another screen (TEST=D); the applier idle; before
wait_idle
snapshot before
# 2. The cut per table: the median order id of its archived order lines
#    (quantile_disc: an order id; median() would give a DOUBLE such as
#    1523.5), read into MED[1..TABLES] by the script, then checked
Q=""
for i in $(seq 1 $TABLES); do
  Q="$Q SELECT $i AS i, quantile_disc(ol_o_id, 0.5) AS med, COUNT(*) AS archived
        FROM lake.tpcc.order_line$i WHERE __archived_at IS NOT NULL UNION ALL"
done
Q="${Q% UNION ALL} ORDER BY i;"
$M -e "SET GLOBAL duckdb_enable = OFF"
$DUCK -csv -noheader -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY); $Q" \
  2>&1 | tee $R/D-cut.csv
$M -e "SET GLOBAL duckdb_enable = ON"
wait_idle
MED=(_); ARCH=(_)
while IFS=, read -r i med n; do MED[$i]=$med; ARCH[$i]=$n; done < $R/D-cut.csv
# The check, nothing changes: each table has archived rows and a cut, and
# the cut selects a bit under half of them (the rows at the median itself
# are not below it). STOP here if a line shows 0 archived rows, an empty
# cut, an error, or a count far from half: send D-cut.csv and D-cut.txt.
for i in $(seq 1 $TABLES); do
  n=$($M -e "SELECT duckdb_history_count(
       'DELETE FROM tpcc.order_line$i WHERE ol_o_id < ${MED[$i]}', FALSE)" 2>&1)
  echo "order_line$i: archived ${ARCH[$i]}, cut ol_o_id < ${MED[$i]}, would delete $n" \
    | tee -a $R/D-cut.txt
done
# 3. Tables 1-5 with an undo window of 1 day (no reload of the copy)
for i in 1 2 3 4 5; do
  $M -e "ALTER TABLE tpcc.order_line$i SECONDARY_ENGINE_ATTRIBUTE =
         '{\"retain_history\": true, \"history_undo_days\": 1}'"
done
# the applier applies it when it reads the ALTER: wait, then check that
# tables 1-5 show HISTORY_UNDO_DAYS 1 (else the requests keep no undo)
wait_idle
$M -e "SELECT TABLE_NAME, HISTORY_UNDO_DAYS FROM INFORMATION_SCHEMA.DUCKDB_TABLES
       WHERE TABLE_SCHEMA = 'tpcc' AND TABLE_NAME LIKE 'order\_line%' ORDER BY 1"
# 4. The requests: archived rows only (force FALSE), local
for i in $(seq 1 $TABLES); do
  U=""; [ $i -gt 5 ] && U="SET SESSION duckdb_history_undo = OFF;"
  time $M -e "$U SELECT duckdb_history_delete(
     'DELETE FROM tpcc.order_line$i WHERE ol_o_id < ${MED[$i]}', FALSE)" \
     | sed "s/^/order_line$i: /" | tee -a $R/D-requests.txt
done
# one line per table: "order_line<i>: request <id>: <n> rows deleted ...";
# <n> should equal the "would delete" of step 2
cat $R/D-requests.txt
snapshot after-delete
# 5. Tables 1-5: make their requests final now (as at the end of the undo
#    window); the id of each table's request is asked from the server
#    (STATE 'done': applied and still undoable)
for i in 1 2 3 4 5; do
  id=$($M -e "SELECT MAX(ID) FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS
              WHERE TABLE_SCHEMA = 'tpcc' AND TABLE_NAME = 'order_line$i'
                AND KIND = 'DELETE' AND STATE = 'done'")
  if [ -z "$id" ] || [ "$id" = "NULL" ]; then
    echo "order_line$i: no undoable request found" | tee -a $R/D-requests.txt
    continue
  fi
  echo "order_line$i: request $id made final" | tee -a $R/D-requests.txt
  $M -e "SELECT duckdb_history_undo_purge($id)" | tee -a $R/D-requests.txt
done
# Expected: 10 DELETE requests, tables 1-5 'final (purge)', 6-10 'done'
# (no undo window, nothing to make final)
$M -e "SELECT ID, TABLE_NAME, ROWS_CHANGED, STATE
       FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS
       WHERE TABLE_SCHEMA = 'tpcc' ORDER BY ID" | tee -a $R/D-requests.txt
snapshot after-final
# 6. Check, stop the sampler
sysbench ./tpcc_duckdb.lua $O --duckdb_history=orders,order_line,history \
  --threads=1 duckdb_check 2>&1 | tee -a $R/D-check.out
```

`duckdb_check` compares the archived rows with the purge log, so it
reports the order lines deleted in step 4 as missing: expected; the LIVE
comparisons must still be identical.

The numbers to read: `used_blocks`, `free_blocks` and the file size in
the three snapshots, for tables 1-5 (undo) and 6-10 (no undo) through
their `estimated_size`.

### Test E: the offline compaction trial (1 hour, after C or D)

The engine is OFF for the whole copy: offloaded queries run on InnoDB
meanwhile, FULL scope queries fail, the applier catches up after.

```bash
TEST=E HIST=1
# 1. No load; the applier idle; before
wait_idle
snapshot before
# 2. The copy into a new file on another disk
$M -e "SET GLOBAL duckdb_enable = OFF"
# the directory of compact.duckdb writable by the owner of the lake file
time $DUCK -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
                ATTACH '/<other disk>/compact.duckdb' AS compact;
                COPY FROM DATABASE lake TO compact;" 2>&1
$M -e "SET GLOBAL duckdb_enable = ON"
# 3. The sizes and the free blocks of the compacted file
ls -l $LAKE/repository.duckdb /<other disk>/compact.duckdb | tee -a $R/E-sizes.txt
$DUCK -c "ATTACH '/<other disk>/compact.duckdb' AS compact (READ_ONLY);
           SELECT * FROM pragma_database_size();" 2>&1 | tee -a $R/E-sizes.txt
# 4. Delete the trial file
sudo rm /<other disk>/compact.duckdb       # owned by the lake file's owner
```

This only measures. **Do not put `compact.duckdb` in place of the lake**:
the swap is what DWL-13 has to design and test (row counts and
`duckdb_check_copy` before and after).

## 3. What to send back

The whole `$OUT/dwl13-results` directory (`/opt/results/duckdb/dwl13-results`):

- `sizes-<test>.csv` and the snapshots `free-<test>-<label>.txt` of each
  test.
- `settings-A.txt`, `settings-C.txt`, the sysbench `run` lines and the
  data size (`--tables`, `--scale`), and `A-sysbench.out`,
  `C-sysbench.out`.
- `rows-A-*.txt` (does the data level off?), the `*-check.out` /
  `B-check.txt` results.
- Tests B and D: the times of the unloads, loads and requests (the
  `time` output, copied from the screen).
- Test D: `D-cut.csv`, `D-cut.txt`, `D-requests.txt`. Test E: `E-sizes.txt` and the time of the
  copy.
- Anything odd in the error log (`grep -i duckdb` on it).

Results go to `project_duckdb/perf/results-<date>-dwl13-space.txt`,
like the DWL-11 and DWL-12 results.
