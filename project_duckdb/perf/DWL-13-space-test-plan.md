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
   while the engine is OFF, always with `READ_ONLY`.
4. **Settings**: defaults, except what the machine needs
   (`duckdb_memory_limit`, `duckdb_threads`). Keep
   `duckdb_checkpoint_threshold = 256M` (the default). Save them:

   ```bash
   mysql -e "SHOW GLOBAL VARIABLES LIKE 'duckdb%'" > settings.txt
   ```

5. **Workload**: sysbench-tpcc with `--duckdb=on` (as in the DWL-11
   runs). History tables for test C: `--duckdb_history=orders,order_line,history`.
   **Purges need aged data**: on a fresh schema they delete nothing.
   Age it first with a plain load until
   `SELECT MIN(m) FROM (SELECT MIN(no_o_id) m FROM new_orders1 GROUP BY no_w_id, no_d_id) t`
   is past about 3050.

## 1. The two measurements used by every test

**a. Sampler, every 5 minutes, while the server runs** (no pause, no
effect on the load). Leave it running in a `screen` for the whole test:

```bash
M="mysql -h <host> -P <port> -u <user> -p<password> -N -B"
LAKE=<lake dir>; OUT=~/dwl13-results/sizes.csv; mkdir -p $(dirname $OUT)
echo "time,file_bytes,wal_bytes,dir_bytes,wal_status_bytes,rows_written" > $OUT
while true; do
  F=$(stat -c %s $LAKE/repository.duckdb)
  W=$(stat -c %s $LAKE/repository.duckdb.wal 2>/dev/null || echo 0)
  D=$(du -sb $LAKE | cut -f1)
  S=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_wal_bytes'")
  R=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_apply_rows_written'")
  echo "$(date +%F_%T),$F,$W,$D,$S,$R" >> $OUT
  sleep 300
done
```

**b. Free space snapshot, once a day and at the end of each test** (the
engine is OFF for a few seconds: offloaded queries run on InnoDB
meanwhile, FULL scope queries fail, the applier waits and catches up):

```bash
$M -e "SET GLOBAL duckdb_enable = OFF"     # closes the file, checkpoints the WAL
duckdb -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
           SELECT now(), * FROM pragma_database_size();
           SELECT schema_name, table_name, estimated_size
             FROM duckdb_tables() WHERE database_name = 'lake' ORDER BY 3 DESC;" \
  >> ~/dwl13-results/free-$(date +%F).txt
$M -e "SET GLOBAL duckdb_enable = ON"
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

### Test A, step by step

```bash
# fresh schema, loaded, then the sampler (1a) in another screen
sysbench ./tpcc_duckdb.lua $O cleanup
sysbench ./tpcc_duckdb.lua $O --threads=32 prepare
sysbench ./tpcc_duckdb.lua $O --threads=10 duckdb_load
# snapshot 1b once now (day 0)
sysbench ./tpcc_duckdb.lua $O --threads=64 --time=259200 --report-interval=60 run > A-sysbench.out
# snapshot 1b once a day, and at the end
```

### Test E, the compaction trial (engine OFF for the whole copy)

```bash
$M -e "SET GLOBAL duckdb_enable = OFF"
time duckdb -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
                ATTACH '/<other disk>/compact.duckdb' AS compact;
                COPY FROM DATABASE lake TO compact;"
$M -e "SET GLOBAL duckdb_enable = ON"
ls -l $LAKE/repository.duckdb /<other disk>/compact.duckdb
```

This only measures. **Do not put `compact.duckdb` in place of the lake**:
the swap is what DWL-13 has to design and test (row counts and
`duckdb_check_copy` before and after). Delete the trial file afterwards.

## 3. What to send back

- `sizes.csv` of each test and the daily `free-*.txt` files.
- `settings.txt`, the sysbench `run` line and the data size
  (`--tables`, `--scale`).
- Test B: the four numbers (file size and free blocks, after unload and
  after reload).
- Test E: the time of the copy and the two file sizes.
- Anything odd in the error log (`grep -i duckdb` on it).

Results go to `project_duckdb/perf/results-<date>-dwl13-space.txt`,
like the DWL-11 and DWL-12 results.
