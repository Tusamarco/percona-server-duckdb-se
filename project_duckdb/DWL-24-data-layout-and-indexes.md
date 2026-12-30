# DWL#24: Data layout and indexes

Affects: Percona Server 9.7 — Status: code steps merged into `duckdb-beta` on 2026-12-29 (b4eab97c00c, full MTR suite 108 tests and unit tests 54 passed); measurements open; question S7 answered 2026-12-29 (probe, string top-N parked in DWL#26). Branch `duckdb-beta-dwl24` (2026-12-28): indexes deferred; 24a IN-list batches (leftmost key column) committed 2026-12-28, sysbench confirmation to run; 24b clustering at load (`cluster_by`, sorted runs) committed 2026-12-28, release-build measurement to run; 24c exactness on clustered copies (requirement 4) done 2026-12-28 — Target: Beta

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Make the DuckDB copies fast for every access that does not need a whole
table, not only time windows: needle lookups, IN lists, ranges on any
column, filters on several columns, selective joins, on live rows and on
archived rows. History is where it matters most: InnoDB keeps the live
rows and its own indexes, but the archived rows exist only in DuckDB,
grow for years, and a FULL scope query always runs in DuckDB (the guard
sends it there whatever its cost, DWL#7), so finding a few rows of 1997 in
thirty years of history is a scan of the whole copy today.

DuckDB's index support is much narrower than InnoDB's (next section), so
"general index use" cannot mean mirroring InnoDB's indexes and expecting
the same effect. We measure several mechanisms per filter shape and
choose by the numbers:

| | Mechanism | What it gives |
|---|---|---|
| a | Zone maps only (today) | min / max per row group; prunes when the data is laid out in the filtered column's order |
| b | DuckDB ART indexes (`CREATE INDEX` on the copy) | point lookups within DuckDB's limits |
| c | Clustering: the copy written in the order of a chosen column (load, reload, compaction) | zone maps prune for ranges and equality on that column |
| d | Live and archived rows apart (two physical tables, or archived rows moved at compaction) | LIVE queries never read history; history laid out in archive order |
| e | Generator rewrites | filters DuckDB can prune or index: `YEAR(d) = 1997` as a range, a filter on several columns split so one ART applies (`rowid IN (SELECT rowid ... WHERE a = ?)`), the live filter placed so it does not stop an ART |
| f | Our own key-to-rowid tables, sorted by key, kept by the applier | general secondary access (several columns, ranges, joins) through zone maps on a small sorted table; the expensive option, only if a to e fall short |

Discussed with Marco on 2026-12-04 and 2026-12-05 ("we should consider a
more general index use", "especially when data refers to historical data
not present in InnoDB").

### WHAT DUCKDB v2.0 DOES WITH AN ART (read in our submodule, 2026-12-05)

- An index scan is tried only when the table scan has exactly one pushed
  filter (`src/function/table/table_scan.cpp`: "We currently only support
  scanning one ART with one filter"; `a = 11 AND b = 24` scans the table).
- Only when few rows match: fewer than `MAX(index_scan_max_count,
  index_scan_percentage * rows)`, defaults 2048 and 0.001 (0.1 %)
  (`settings.hpp`); otherwise the table is scanned.
- No index join operator: a join (the applier's batch keys, a star join)
  never probes an ART.
- ORDER BY, GROUP BY and ranges beyond the single-filter case get nothing.
- Consequence to verify: a LIVE query on a history copy reads it as
  `SELECT ... FROM t WHERE "__archived_at" IS NULL` (`duckdb_offload_blocks.cc`),
  so `customer_id = 42` under LIVE has two filtered columns, and an ART on
  `customer_id` may never be used; under FULL it has one.

### CURRENT STATE

- No index in the copies: every filter is a scan, pruned only by zone
  maps.
- `SECONDARY_LOAD` reads InnoDB in primary key order: with an
  auto-increment key close to time order; with a composite key such as
  TPC-C's `(o_w_id, o_d_id, o_id)` every row group holds all the dates of
  a district, so the zone maps of a date column prune nothing.
- Archiving is an in-place `UPDATE ... SET __archived_at` (`duckdb_applier.cc`):
  archived and live rows stay interleaved in the row groups, so the zone
  maps of `__archived_at` prune nothing, and every LIVE query reads all the
  history to drop it. The cost of LIVE queries grows with the history
  although their answers do not.
- The applier appends inserts in commit order (mostly time order), and
  finds the rows a batch deletes or archives with `DELETE ... WHERE EXISTS
  (SELECT 1 FROM <batch keys> ...)` / `UPDATE ... FROM <batch keys>`
  (`commit_batch()`): a join of the batch keys with the whole copy, whose
  cost follows the table's size, not the batch's.
- The generator translates `YEAR(d)`, `MONTH(d)`, `DATE(ts)`,
  `DATE_FORMAT(d, ...)` as functions of the column: correct, never pruned.

## Cases

Organized by filter shape; each user case is measured on live rows (LIVE)
and on archived rows (FULL).

### Filter shapes (user queries)

| # | Shape | Example | Candidates |
|---|---|---|---|
| S1 | Equality, one value, few rows | every order of customer 42 in 30 years | b (FULL; LIVE only with e), c if it is the main access, f |
| S2 | IN list | `customer_id IN (42, 77, 1003)` | b (does DuckDB's ART take IN?), c, f |
| S3 | Range on any type | `price BETWEEN 100 AND 110`, `d BETWEEN '1997-01-01' AND '1997-12-31'`, `name >= 'M'` | c, f; b only below the selectivity limit |
| S4 | Filters through functions | `YEAR(d) = 1997`, `DATE(ts) = '1997-09-15'`, `DATE_FORMAT(d, '%Y-%m') = '1997-09'` | e (exact ranges under MySQL's semantics, TIMESTAMP in the session zone) then c |
| S5 | Several columns | `customer_id = 42 AND status = 'paid'`, `warehouse = 3 AND d >= ...` | e (one ART for the most selective column, the rest after), c on a composite order, f |
| S6 | Selective join | sales of the stores of one city (star join) | DuckDB's join filter pushdown (min / max of the build side into the fact scan) + c by the key; f |
| S7 | Top-N | `ORDER BY order_date DESC LIMIT 10` | c (does DuckDB read the last row groups first?) |
| S8 | `_ci` string equality | `name = 'José'` (compared on `__w_name`) | b / c / f on the weight column, not the value |
| S9 | Point lookup by primary key | one archived order by id (FULL) | b on the primary key (shared with I1) |

Selectivities measured for S1 to S5: 1 row, 0.01 %, 0.1 %, 1 %, 10 %
(DuckDB's ART limit is 0.1 % or 2048 rows; the crossover with a scan, a
clustered scan and f is the point of the spike).

### Internal (the plugin's own data management)

| # | Case | Today | Candidates |
|---|---|---|---|
| I0 | LIVE queries on a history copy read the archived rows to drop them | the live filter over the whole copy | d; c by `__archived_at` at compaction |
| I1 | Applier deletes and archive marks: the rows of a batch's keys in a large copy | semi-join of the batch keys with the whole copy | b on the primary key cannot help a join (no index join): e (a lookup per key, or keys sent as an IN list below the ART limit), c by the key, f |
| I2 | Applier updates of random keys (TPC-C: stock, customer) | the same | the same |
| I3 | History maintenance (DWL#8): `rowid IN (SELECT ... WHERE <condition>)` | a scan with the condition | the user-side tools (c, b, f on the filtered column) |
| I4 | Undo of an update (DWL#8): old values written back by key and `__archived_at` | a join on the key | as I1 |
| I5 | Load, reload after DDL, resync: the order rows are written | InnoDB's primary key order | c: sorted at load by the chosen column |
| I6 | The order drifting after months of applied changes | not handled | re-cluster with a reload, or with the compaction of DWL#13 |

## Requirements

1. **Measurement spike first** (release build, throwaway instance, the
   plugin and `duckq` on the same repository file):
   - data: one history table, 100 million rows over 32 years, archived by
     age (94 %, clustered) and scattered (30 %), with columns for each
     shape (date, customer id, columns of fixed selectivity, price,
     status, name);
   - each shape S1 to S9 at each selectivity, under LIVE and FULL, with a,
     b, c, d and e (f only designed if a to e fall short): time, rows read
     (EXPLAIN ANALYZE), and whether DuckDB used the ART;
   - I0: a LIVE query as history grows (0 %, 30 %, 70 % archived),
     interleaved against separated (d);
   - I1, I2: apply throughput and lag with sysbench-tpcc, with and without
     b, with the e variants, at a scale where the copy is far bigger than
     a batch;
   - costs: memory of each ART (and whether it can be evicted under
     `duckdb_memory_limit`), load time with c and with b, write cost of b
     on the applier, size on disk.
2. Then a design note for Marco's review, per mechanism that pays:
   - table attributes, e.g. `"duckdb_cluster_by": "order_date"`,
     `"duckdb_indexes": ["customer_id"]`, checked at SECONDARY_LOAD like
     `retain_history`;
   - whether InnoDB's secondary indexes are mirrored automatically (the
     user has declared the access paths already) or chosen per column;
   - whether a primary key ART is automatic (if I1 / I2 / S9 show it pays);
   - the generator rewrites (S4, S5, the live filter), which need no
     attribute;
   - the split of live and archived rows (I0), if it pays.
3. Visible: the indexes and the clustering of each copy in
   `INFORMATION_SCHEMA.DUCKDB_TABLES`, their memory in the status
   variables (DWL#12, DWL#20).
4. Exactness unchanged: an index, a layout or a rewrite never changes a
   result (MTR: every query of the offload tests run with and without
   them).

## Decision (Marco and Clio, 2026-12-05)

After the spike (numbers below, one table per choice):

1. **Indexes: deferred, not implemented now.** No automatic ART on the
   primary key, no mirroring of InnoDB's secondary indexes, and the opt-in
   ART with its generator rewrite (Choices 4 and 5) postponed. The only
   case where an ART helps is a needle in long history, and at our scales
   a scan already answers it fast (about 40 ms at 20M rows through MySQL,
   about 110 ms at 100M warm); 3-7 ms instead rarely matters, against an
   attribute, a rewrite, rebuilds on reload and DDL, visibility in
   INFORMATION_SCHEMA, 1.6-5x the space and a slower applier on slow
   storage.
   - Reopen when: history tables of billions of rows (a scan grows with
     the rows: about 1 s warm per needle, more cold), or a workload with
     many concurrent needle lookups. Choices 3 to 5 have the numbers and
     the design (opt-in attribute, the indexed filter first behind a
     MATERIALIZED CTE) to start from. Parked in DWL#26 item 3
     (2026-12-19).
2. **Clustering at load: to implement** (Choice 6), as a small item after
   DWL#9: a table attribute (`"cluster_by": "<column>"`, name decided by
   Marco on 2026-12-28) and
   SECONDARY_LOAD (and reload, resync) writing the copy in that order. The
   largest measured gain (a month of 1997 3.8 ms against 200 ms when the
   primary key is not in time order), the only help for two-bounded
   ranges, no cost on the applier. Limit accepted: rows appended by the
   applier drift from the order until a reload or the compaction of
   DWL#13.
3. **IN-list batches in the applier: to implement** (Choice 2), small item
   after DWL#9, local to `commit_batch()`: small batches of keys as a
   constant IN list, large ones and recent keys with the join (100 random
   keys 66 ms against 365 ms). Kept only if sysbench-tpcc confirms it.
   Changed 2026-12-28 (Marco): the list is on the single-column key or the
   leftmost column of a composite key, next to the join (24a below).
4. **Live and archived rows apart** (Choice 7): with the compaction of
   DWL#13 (rewrite ordered by `__archived_at`), only for archives purged by
   criteria other than age; nothing to do for archives by age.
5. **YEAR() / MONTH() rewrite** (Choice 8) and **own index tables**
   (Choice 9): not planned.

## 24a: leftmost key values as an IN list in the applier (2026-12-28)

Branch `duckdb-beta-dwl24`. Marco (2026-12-28): the IN list is for a
single-column key or the leftmost column of a composite key, not only for
single-column keys.

Measured first (DuckDB 2.0.1 Python package, the plugin's library
version; 20M rows, key `(w, d, o)` in TPC-C order, 100 leading values;
archive marks inside a rolled-back transaction, median of 3-5 runs, SSD;
scripts in the session scratch area):

| Batch | Join (before) | Row-value `(w, d, o) IN (...)` | Join + `w IN (...)` |
|---|---|---|---|
| 100 keys, 3 leading values far apart | 55 ms | - | 16 ms |
| 100 keys, 8 far apart | 67 ms | - | 25 ms |
| 100 keys, 17 far apart | 62 ms | - | 34 ms |
| 1000 keys, 8 far apart | 113 ms | - | 80 ms |
| 100 keys, 10 contiguous (1-10) | 19 ms | - | 20 ms |
| 100 keys, 40 contiguous | 33 ms | - | 51 ms |
| 100 keys over all 100 values | 56-62 ms | 179 ms | 78 ms |
| 1000 keys over all 100 values | 114-121 ms | 241 ms | 124 ms |

- A row-value IN list is expanded into row comparisons over a full scan:
  always slower than the join. Not used.
- The join already prunes when the leading values are a narrow range
  (DuckDB passes the batch's min and max to the scan); the list prunes
  when they are few and far apart (a few tenants or warehouses of many),
  and costs when they are many.
- Single-column key over the whole table (random ids): join 28 ms, join +
  IN 28 ms, IN alone 33 ms at 100 keys; IN alone 7 ms against 10 ms at 10
  keys. Adding the list to the join is neutral there.

Implementation (`duckdb_applier.cc`, `leftmost_in()`): for the deletes
and the archive marks of a batch, when the leftmost key column's values
are integers (every type decoded as INT / UINT is an integer type in
DuckDB: integers, BIT, YEAR, TIME as microseconds) and at most 16 distinct
(`kLeftmostInMax`), `t.<col> IN (<values>) AND` is added before the key
join; otherwise the join alone, as before. The join still matches the
keys: the result is the same either way.

MTR `applier_leftmost_in`: composite key with negative leading values (3
values: the list; 40: the join), the largest unsigned values, BIT and YEAR
leading columns, a string leading column (the join), a history copy
(purges merged into one batch of 16 leading values); every copy equal to
InnoDB (`duckdb_check_copy`). The list was checked once with a temporary
log line: present exactly in those cases.

Still to confirm, as decided: a sysbench run where batches touch few
leading values far apart (sysbench-tpcc with many warehouses and few
threads), and that the usual runs (tpcc at scale 2, oltp_write_only) do
not get slower. Plan: `tests_to_run/DWL-24a-in-list-test-plan.md`
(2026-12-29).

## 24b: clustering at load, `cluster_by` (2026-12-28)

Marco (2026-12-28): the attribute is `cluster_by`. Two points were left
to Clio's proposed defaults: a DDL that drops or renames the column (the
copy is rebuilt in primary key order, with a warning) and a change of the
attribute alone (applies at the next load, no reload).

Implementation (`duckdb_load.cc`, `load_table_into_lake()`):

- `parse_attributes()` accepts `cluster_by`, a non-empty string; the
  column is matched without regard to case among the loaded columns and
  stored with its real spelling.
- An explicit SECONDARY_LOAD refuses a missing column and JSON, spatial
  and VECTOR columns. The rebuild after DDL (internal session of the
  applier) never fails for the attribute: it loads in primary key order
  and logs a warning.
- Sorted runs (Marco, 2026-12-28: a full sort of a terabyte table would
  spill about its size into the temporary directory, by default on the
  lake's volume, and DuckDB's own cap, `max_temp_directory_size`, is "90%
  of available disk space", read in our submodule). A run holds at most a
  quarter of `duckdb_memory_limit`: rows = limit / 4 / row size, row size
  the larger of InnoDB's mean row length and 16 bytes per DuckDB column,
  rounded down to whole row groups (122,880 rows, at least one). No second
  variable for now (Marco: added if a need shows).
- T1: the InnoDB rows of a run are appended to a temporary table
  (`temp.main.<t>__duckdb_build`), written to the build table with `ORDER
  BY <column> ASC NULLS LAST, <primary key>` (for a column with a weight
  column the sort is on the weight: the zone maps the offloaded comparisons
  use), the stage dropped and the run committed. Measured with the DuckDB
  2.0.1 Python package (20M rows in runs of 2M, 300 MB memory limit): a
  temporary table dropped inside an open transaction keeps its memory and
  temporary files until the commit (temporary files grew by about 70 MB a
  run, 706 MB after 10 runs); committing each run keeps them at 0, and the
  sort of a run did not spill. So T1 of a clustered load is one transaction
  per run; the build table is private until T2 and a leftover is dropped
  when the lake opens, so readers and crash recovery see no difference. A
  failure or KILL drops the build table. The count check runs on the build
  table after the last run. Purged rows read back from the binary log are
  appended after the live runs, as before (one more run).
- T2 (history copies): `copy_archived_rows()` copies the archived rows in
  runs over rowid ranges of the old copy (`rowid // run_rows`), each sorted
  by the value (their weights are computed after the copy), all in T2 as
  before. LIVE queries skip archived row groups through `__archived_at IS
  NULL` either way.
- Registry: columns `cluster_by` and `cluster_runs` (migrations `ADD
  COLUMN IF NOT EXISTS`), in `LoadedTable` / `TableState`;
  `INFORMATION_SCHEMA.DUCKDB_TABLES` columns `CLUSTER_BY` (NULL: key order)
  and `CLUSTER_RUNS` (1: fully sorted). A column change in place
  (DWL#11 11d) renames it with the column or clears it on a drop.
- Rows the applier writes are appended in commit order: the order
  degrades until the next load (and the compaction of DWL#13, requirement
  5).

MTR `cluster_by` (physical order read through `duckdb_export` CSV, which
scans in row order): load, reload, rename in place, rebuild after a
primary key change, drop of the column, weights (`utf8mb4_0900_ai_ci`),
NULLs last, refusals, a history resync (two sorted runs); every copy equal
to InnoDB. MTR `cluster_by_runs_debug` (debug point
`duckdb_load_small_runs`: runs of 2048 rows): 5000 rows in 3 sorted runs,
then a resync with 1000 live rows (1 run) and archived rows in 3 runs;
`CLUSTER_RUNS` equals the runs counted in the export.

Still to do (plan: `tests_to_run/DWL-24b-cluster-by-test-plan.md`,
2026-12-29): a release-build measurement of the load cost of the sort and
of a date range on a table whose key is not in time order (the spike
measured 3.8 ms against 200 ms in DuckDB alone, 100M rows, and 115-131 s
to sort them).

## 24c: a layout never changes a result (requirement 4, 2026-12-28)

Requirement 4 asks that every query of the offload tests run with and
without a layout. Until 24b the offload tests ran on copies in primary key
order only.

- Debug point `duckdb_load_cluster_auto` (`load_table_into_lake()`): a
  table without `cluster_by` is clustered by its first non-key column that
  can be sorted, through the same code as the attribute.
- The 45 `offload_*` tests run with it (`--mysqld=--debug=d,...`), every
  load verified clustered in the error log ("sorted by ..."). One
  difference, in the test, none in a result: `offload_date_fn` printed the
  warnings of a whole-table `STR_TO_DATE` in the order DuckDB reads the
  rows, which follows the layout (InnoDB guarantees no order either). The
  test now compares their count there (it already compares the texts row
  by row). All 45 pass on clustered copies.
- Kept in the suite: `offload_window`, `offload_aggregates` (GROUP_CONCAT,
  joins), `offload_ungrouped` (ANY_VALUE, LIMIT), `offload_join_distinct`
  and `offload_lateral` have a `.combinations` file (`key_order`,
  `clustered` with `loose-debug=d,duckdb_load_cluster_auto`) and run both
  ways against the same result file (10 runs, all pass). The command for
  the whole set is in the suite README.

## S7: top-N (probe, 2026-12-29)

Question: does DuckDB read the last row groups first for `ORDER BY ...
DESC LIMIT n`? Probe on DuckDB 2.0.1 alone, 30M rows, the SQL our
generator writes (`perf/results-2026-12-29-dwl24-s7.txt`).

- Yes, for numbers and dates: for a small LIMIT DuckDB runs the Top N on
  the ORDER BY column alone with a dynamic filter, reads row groups in the
  order of their min/max and skips those that cannot beat the N-th value,
  then fetches the other columns by rowid. `LIMIT 10` on unique random
  timestamps in key order read 10 of 245 row groups (19 ms), the clustered
  copy 1 (6 ms).
- A clustered copy, or rows inserted in the column's order, wins 10-15x
  for a larger LIMIT (1000: 245 row groups against 1), OFFSET, a second
  ORDER BY column, NULLS FIRST with NULLs present and a range filter plus
  top-N. `GROUP BY` the key `ORDER BY` it `LIMIT n` prunes in neither.
- Strings never prune, clustered or not: the weight columns are BLOB and
  DuckDB 2.0.1 builds no top-N dynamic filter for BLOB (a range filter on
  the same column does prune), and PAD SPACE sort keys are expressions
  (`rtrim(c) || repeat(' ', n)`: 2.3 s on 30M rows against 9-39 ms for the
  bare column). Sorting on the bare column would change results ('a'
  against 'a\t' under PAD SPACE). Parked as DWL#26 item 6.
- The manual (`cluster_by`) says when clustering helps a top-N.

## Spike results (2026-12-05)

Numbers, method and caveats: `perf/results-2026-12-05-dwl24-spike.txt`;
scripts and the `duckbench` tool: `perf/dwl24/`.

- **Phase 1, DuckDB alone** (DuckDB v2.0.0, the plugin's library): one
  history table of 100 million rows, 1995-2026, in three layouts (time
  order, random order, sorted by customer), on the HDD; queries written
  as the plugin writes them. "Warm" is the median of runs 2 and 3, "cold"
  the first run in a new process.
- **Phase 2, through the plugin** (release build, throwaway instance):
  `spike.hist`, 20 million rows with `retain_history`, purged by year
  1995-2024 (18.75 million archived, 1.25 million live); an ART added to
  the copy with the server stopped; queries timed in a MySQL session,
  applier batches timed until `duckdb_apply_lag_bytes` is 0. The
  repository of that instance is on tmpfs (RAM).

The synthetic columns of phase 1 are computed from the id and some are
correlated; scan times are not affected, some counts are (details in the
results file).

### Choice 1: no automatic ART on the primary key

The applier's writes find their rows with a join on the batch keys
(`UPDATE ... FROM`, `DELETE ... WHERE EXISTS`), and DuckDB has no index
join: an ART on the key is never used by them. Point lookups on a key in
insert order are already cheap through the zone maps.

| Measure (100M rows, HDD) | No index | ART on the key |
|---|---|---|
| `id = 12345678`, key in insert order (warm) | 2.9 ms | 2.5 ms |
| insert 10k rows | 17-53 ms | 32-34 ms |
| archive marks, 1000 random keys | 793-1,684 ms | 829-939 ms |
| delete 1000 random keys | 372 ms | 717-934 ms |
| checkpoint after these writes | 279 ms | 1,847 ms |
| index size, build | - | about 2.4 GB, 19 s |

The cost is moderate (about 2x on inserts and deletes), the gain nil.

### Choice 2: in the applier, small key batches as an IN list

Without any index, recent keys are cheap (the zone maps and DuckDB's join
filter pushdown prune); random keys cost a scan per batch. For small
batches of random keys a constant IN list is evaluated faster than the
join with a temporary table:

| Applier batch (100M rows, no index) | Join (today) | IN list |
|---|---|---|
| archive marks, 100 random keys | 357-376 ms | 65-66 ms |
| archive marks, 1000 random keys | 838-999 ms | 804-827 ms |
| archive marks, 100 recent keys | 9-11 ms | 8-10 ms |
| delete 1000 random keys | 312-381 ms | 303-332 ms |
| delete 1000 recent keys | 6-9 ms | 31-36 ms |

The IN list pays (5x) for small batches of scattered keys; the join stays
for large batches and recent keys. To confirm with sysbench-tpcc when it
is implemented.

### Choice 3: no automatic mirroring of InnoDB's secondary indexes

An ART is used by DuckDB only for one filtered column, with equality, IN
or a one-sided range, and only when few rows match (fewer than
max(2048, 0.1 %)); it costs more space than the table and, when it is
non-unique on scattered values, slows the applier a lot on slow storage.

| What the ART does (100M rows, warm) | Plan | Time | Without ART |
|---|---|---|---|
| `cust = 42`, 100 rows | Index Scan | 3.5 ms | 113 ms |
| 10,000 rows match | Index Scan | 34 ms | 128-168 ms |
| 100,000 rows match | Index Scan | 216 ms | 195-306 ms |
| `cust IN (...)` 100 values (10k rows) | Index Scan | 36-37 ms | - |
| `cust IN (...)` 1000 values (100k rows) | Sequential | 574-581 ms | - |
| `cust BETWEEN 42 AND 51` (1000 rows) | Sequential | 150-159 ms | - |
| `cust = 42 AND status = 'paid'` | Sequential | 110-124 ms | - |
| join of 100 keys on `cust` | Sequential | 201-207 ms | - |

| What the ART costs | ART on `cust` (non-unique, scattered) |
|---|---|
| size, build (100M rows) | about 2.4 GB (the table: 1.5 GB), 42-44 s |
| size, build (20M rows, phase 2) | 643 MB (the copy: 135 MB), 7 s |
| applier on HDD, 100M rows | inserts 150-210 ms against 17-53 ms; archive marks 2,355-8,501 against 793-1,684 ms; deletes 2,002-2,910 against 372 ms; checkpoint 35 s against 0.3 s |
| applier through the plugin, RAM storage, 20M rows | +5 to +20 % per batch (one purge batch 2x) |
| memory for a lookup | paged and loaded lazily: 127 MB RSS for a fresh process |

Most InnoDB secondary indexes serve accesses DuckDB answers by a scan
anyway (ranges, several columns, joins, sorting); mirroring them would add
the costs without the gains.

### Choice 4: ART opt-in per column, for history read by needle

Where it does apply, the gain is large, and largest on history: archived
rows are only in DuckDB, and a FULL query runs there whatever its cost.

| Needle query | No index | ART |
|---|---|---|
| FULL `cust = 42`, 100M rows, warm (cold) | 113 ms (797 ms) | 3.5 ms (383 ms) |
| FULL `cust IN (42, 77, 1003)`, 100M rows, warm | - | 6.0 ms |
| FULL `cust = 42` through MySQL, 20M rows | 38-48 ms | 6.4-6.9 ms |
| FULL `cust IN (42, 77, 1003)` through MySQL, 20M rows | 136-181 ms | 4.8-5.4 ms |
| the same LIVE needle on InnoDB (no InnoDB index on cust), 20M rows | 429-491 ms | - |

Opt-in, documented with Choice 3's costs (space; applier slower on slow
storage, mostly at checkpoint).

### Choice 5: the generator writes the indexed filter first

The plugin's LIVE form puts the live filter next to the user's filter: two
filtered columns, so an ART is never used under LIVE (phase 2 plan:
`Filters: __archived_at IS NULL, cust = 42`). The same for any filter on
several columns. Evaluated behind an optimizer barrier, the indexed filter
uses the ART:

| Query (100M rows, ART on cust, warm) | Plan | Time |
|---|---|---|
| LIVE `cust = 42`, the plugin's form, archive by age | Sequential | 11 ms |
| the same, archive scattered | Sequential | 108 ms |
| LIVE index first (`OFFSET 0`), archive scattered | Index Scan | 3.3 ms |
| LIVE index first (MATERIALIZED CTE), archive scattered | Index Scan | 4.1-5.2 ms |
| `cust = 42 AND status = 'paid'`, as written | Sequential | 110-124 ms |
| the same, index first (`OFFSET 0` / MATERIALIZED CTE) | Index Scan | 3.9-5.7 ms |
| `rowid IN (SELECT rowid ... WHERE cust = 42)` | Index + Sequential | 42-49 ms |

Only for tables with an opt-in ART, only for an equality or IN on the
indexed column; exactness unchanged (the same predicates, evaluated in
two steps).

### Choice 6: clustering by a chosen column

Sorting the copy by a column makes its zone maps prune: as fast as an ART
for that column, with no index to keep, and the only tool for
two-bounded ranges. The biggest win is a table whose primary key is not
in time order (TPC-C style composite keys), where time windows otherwise
read every row group.

| Query (100M rows, warm) | Time order | Random order | Sorted by cust |
|---|---|---|---|
| a month of 1997 (`d BETWEEN`) | 3.8 ms | 200 ms | 168 ms |
| `cust = 42` | 113 ms | 128 ms | 2.8 ms |
| cost of sorting 100M rows (load, reload, compaction) | - | - | 115-131 s |

One column per table; the applier's appends drift from the order, so it
is restored at reload or compaction (DWL#13).

### Choice 7: live and archived rows apart, only for scattered archives

When history is purged by age (Marco's case: InnoDB has 2026, the copy
1995-2026) the archived rows are clustered and the null statistics of
`__archived_at` let LIVE queries skip them. Purged by other criteria
(status, TPC-C deletes) they are scattered and every LIVE query reads the
whole history:

| LIVE count + sum of the live rows | Time |
|---|---|
| FULL, all 100M rows | 91 ms |
| LIVE, archive by age (6.2M live rows) | 11 ms |
| LIVE, archive scattered (70M live rows) | 191-224 ms |
| LIVE, archive by age but table in random order | 185 ms |
| through MySQL, 20M rows, LIVE archive by age / on InnoDB | 7-8 ms / 484-554 ms |

A rewrite ordered by `__archived_at` at compaction (DWL#13) is the
candidate; nothing to do for archives by age.

### Choice 8: YEAR() / MONTH() rewrite, low priority

DuckDB already prunes through date-part functions:

| A month of 1997 | Time order | Random order | Through MySQL, 20M |
|---|---|---|---|
| `d >= ... AND d < ...` | 3.8 ms | 200 ms | 5.4-6.5 ms |
| `YEAR(d) = 1997 AND MONTH(d) = 9` | 14 ms | 283 ms | 21-22 ms |

### Choice 9: no key-to-rowid tables of our own (for now)

Choices 4 to 6 cover needles, several-column filters and ranges; joins are
covered by DuckDB's join filter pushdown and clustering. Our own secondary
structures would only be worth their maintenance if a workload shows a
gap.

## Open questions (to verify in DuckDB v2.0, not assumed)

- Answered by the spike: an ART scan takes equality, IN and one-sided
  ranges, not two-bounded ranges in any form tried; `rowid IN (subquery)`
  is a scan again; an ART is 24-32 bytes per row, paged and loaded
  lazily; a non-unique one on scattered values slows the applier a lot on
  slow storage (mostly at checkpoint), a unique one on the insert-order
  key about 2x; recent batch keys are cheap without any index.
- Still open: the applier cost of an opt-in ART at 100M rows through the
  plugin on the HDD (the phase 2 instance was on RAM storage); the IN-list
  applier batches with sysbench-tpcc.
- Answered 2026-12-29: how DuckDB orders the row groups it reads for a
  top-N (S7), section "S7: top-N" above.

## Dependent Tasks

- DWL#3 (load), DWL#4 (applier), DWL#5 / DWL#7 (history scope, guard),
  DWL#6 / DWL#9 (generator), DWL#11 (apply throughput), DWL#12 (memory),
  DWL#13 (compaction, re-clustering).
