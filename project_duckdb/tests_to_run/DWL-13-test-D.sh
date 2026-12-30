#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
# Licensed under the GNU General Public License, version 2.
#
# DWL-13 test D: history requests (DWL-13-space-test-plan.md, "Test D").
# About half of the archived order lines deleted with duckdb_history_delete:
# tables 1-5 with an undo window of 1 day (rows marked, space given back
# when the request becomes final), tables 6-10 without undo (rows deleted
# at once). Run after test C, on C's data, with no load running:
#
#   cd sysbench-tpcc/duckdb
#   screen -S dwl13d bash /path/to/DWL-13-test-D.sh
#
# The script starts the sampler (1a) itself and stops it at the end. It
# stops by itself, before anything changes, when the cut of step 2 looks
# wrong, and before the requests when the undo window is not in place.

set -o pipefail

# ---- 0.6: the variables (the same as the plan; adjust to the bench)
export OUT=/opt/results/duckdb
export MYSQL_PWD=dba
export LAKE=/opt/mysql_instances/duck97/data/duckdb_data/
export O="--mysql-host=127.0.0.1 --mysql-port=3306  --mysql-user=dba --mysql-password=dba --mysql-db=tpcc --db-driver=mysql --tables=10 --scale=2 --report-interval=1  --histogram --report_csv=yes  --stats_format=csv --db-ps-mode=disable --mysql-ssl=preferred --duckdb=on"
M="mysql -udba -h127.0.0.1 -N -B"
TABLES=10                              # the --tables of $O
R=$OUT/dwl13-results; mkdir -p $R
DUCK="sudo -u $(stat -c %U $LAKE/repository.duckdb) /usr/local/bin/duckdb"
TEST=D HIST=1

die() { echo "STOP: $*" | tee -a $R/D-requests.txt; exit 1; }

# ---- 0.8: the helpers
wait_idle() {
  until [ "$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status
             WHERE VARIABLE_NAME = 'duckdb_apply_lag_bytes'")" = "0" ]; do sleep 5; done
}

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
  $DUCK -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
             SELECT now(), * FROM pragma_database_size();
             SELECT schema_name, table_name, estimated_size
               FROM duckdb_tables() WHERE database_name = 'lake' ORDER BY 3 DESC;
             $Q" 2>&1 | tee -a $F
  $M -e "SET GLOBAL duckdb_enable = ON"
  grep -q free_blocks $F || echo "SNAPSHOT $1: no free_blocks in $F, see the error above" | tee -a $F
}

# ---- 1a: the sampler, in the background until the end of the script
sampler() {
  local CSV=$R/sizes-$TEST.csv
  echo "time,file_bytes,wal_bytes,dir_bytes,wal_status_bytes,rows_written" >> $CSV
  while true; do
    F=$(stat -c %s $LAKE/repository.duckdb)
    W=$(stat -c %s $LAKE/repository.duckdb.wal 2>/dev/null || echo 0)
    D=$(du -sb $LAKE | cut -f1)
    S=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_wal_bytes'")
    ROWS=$($M -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME='duckdb_apply_rows_written'")
    echo "$(date +%F_%T),$F,$W,$D,$S,$ROWS" >> $CSV
    sleep 300
  done
}

# ---- the $DUCK check of 0.6: it must print free_blocks
$M -e "SET GLOBAL duckdb_enable = OFF"
CHK=$($DUCK -c "ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY);
                SELECT * FROM pragma_database_size();" 2>&1)
$M -e "SET GLOBAL duckdb_enable = ON"
echo "$CHK"
echo "$CHK" | grep -q free_blocks || die "the DuckDB CLI cannot read the lake file (section 0.6)"

sampler &
SAMPLER=$!
trap 'kill $SAMPLER 2>/dev/null' EXIT
echo "$(date +%F_%T) test D start" | tee -a $R/D-requests.txt

# ---- 1. The applier idle; before
wait_idle
snapshot before

# ---- 2. The cut per table: the median order id of its archived order
#         lines (quantile_disc: an order id), into MED[1..TABLES], checked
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
# Nothing changes here: duckdb_history_count only counts. A cut selects a
# bit under half of the archived rows (the rows at the median itself are
# not below it); we accept 30% to 55%.
: > $R/D-cut.txt
for i in $(seq 1 $TABLES); do
  [[ "${ARCH[$i]}" =~ ^[0-9]+$ && "${ARCH[$i]}" -gt 0 ]] ||
    die "order_line$i: no archived rows ('${ARCH[$i]}'), see D-cut.csv"
  [[ "${MED[$i]}" =~ ^[0-9]+$ ]] || die "order_line$i: no cut ('${MED[$i]}'), see D-cut.csv"
  n=$($M -e "SELECT duckdb_history_count(
       'DELETE FROM tpcc.order_line$i WHERE ol_o_id < ${MED[$i]}', FALSE)" 2>&1)
  echo "order_line$i: archived ${ARCH[$i]}, cut ol_o_id < ${MED[$i]}, would delete $n" \
    | tee -a $R/D-cut.txt
  [[ "$n" =~ ^[0-9]+$ ]] || die "order_line$i: duckdb_history_count failed: $n"
  pct=$(( n * 100 / ARCH[i] ))
  [ $pct -ge 30 ] && [ $pct -le 55 ] ||
    die "order_line$i: the cut selects $pct% of the archived rows, not about half"
done

# ---- 3. Tables 1-5 with an undo window of 1 day (no reload of the copy).
#         The applier applies the change when it reads the ALTER: we wait
#         for it and check, else the requests would run without undo.
for i in 1 2 3 4 5; do
  $M -e "ALTER TABLE tpcc.order_line$i SECONDARY_ENGINE_ATTRIBUTE =
         '{\"retain_history\": true, \"history_undo_days\": 1}'" ||
    die "ALTER TABLE tpcc.order_line$i failed"
done
wait_idle
$M -e "SELECT TABLE_NAME, HISTORY_UNDO_DAYS FROM INFORMATION_SCHEMA.DUCKDB_TABLES
       WHERE TABLE_SCHEMA = 'tpcc' AND TABLE_NAME LIKE 'order\_line%'
       ORDER BY TABLE_NAME" | tee -a $R/D-requests.txt
for i in 1 2 3 4 5; do
  d=$($M -e "SELECT HISTORY_UNDO_DAYS FROM INFORMATION_SCHEMA.DUCKDB_TABLES
             WHERE TABLE_SCHEMA = 'tpcc' AND TABLE_NAME = 'order_line$i'")
  [ "$d" = "1" ] || die "order_line$i: HISTORY_UNDO_DAYS is '$d', not 1"
done

# ---- 4. The requests: archived rows only (force FALSE), local; one line
#         per table, "order_line<i>: request <id>: <n> rows deleted ...",
#         <n> equal to the "would delete" of step 2
for i in $(seq 1 $TABLES); do
  U=""; [ $i -gt 5 ] && U="SET SESSION duckdb_history_undo = OFF;"
  t0=$(date +%s.%N)
  out=$($M -e "$U SELECT duckdb_history_delete(
     'DELETE FROM tpcc.order_line$i WHERE ol_o_id < ${MED[$i]}', FALSE)" 2>&1)
  t1=$(date +%s.%N)
  echo "order_line$i: $out ($(awk "BEGIN{printf \"%.1f\", $t1 - $t0}") s)" | tee -a $R/D-requests.txt
  [[ "$out" == request* ]] || die "order_line$i: the request failed"
done
snapshot after-delete

# ---- 5. Tables 1-5: make their requests final now (as at the end of the
#         undo window); each table's request id from the server
for i in 1 2 3 4 5; do
  id=$($M -e "SELECT MAX(ID) FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS
              WHERE TABLE_SCHEMA = 'tpcc' AND TABLE_NAME = 'order_line$i'
                AND KIND = 'DELETE' AND STATE = 'done'")
  if [ -z "$id" ] || [ "$id" = "NULL" ]; then
    echo "order_line$i: no undoable request found" | tee -a $R/D-requests.txt
    continue
  fi
  echo "order_line$i: request $id made final" | tee -a $R/D-requests.txt
  $M -e "SELECT duckdb_history_undo_purge($id)" 2>&1 | tee -a $R/D-requests.txt
done
# Expected: 10 DELETE requests, tables 1-5 'final (purge)', 6-10 'done'
$M -e "SELECT ID, TABLE_NAME, ROWS_CHANGED, UNDO_MODE, STATE
       FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS
       WHERE TABLE_SCHEMA = 'tpcc' ORDER BY ID" | tee -a $R/D-requests.txt
wait_idle
snapshot after-final

# ---- 6. Check. The order lines deleted in step 4 show as missing from the
#         archive (expected); the LIVE comparisons must be identical.
sysbench ./tpcc_duckdb.lua $O --duckdb_history=orders,order_line,history \
  --threads=1 duckdb_check 2>&1 | tee -a $R/D-check.out
echo "$(date +%F_%T) test D end" | tee -a $R/D-requests.txt
