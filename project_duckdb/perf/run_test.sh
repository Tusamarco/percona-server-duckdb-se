#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
#
# DWL#11: runs R1-R6 of DWL-11-apply-test-plan.md with sysbench-tpcc
# (tpcc_duckdb.lua) and samples the binlog applier with apply_sample.sh.
# Each run sets its batch limits, starts from a caught-up applier, writes
# for 400 s and keeps sampling until the applier has caught up again.
# Output per run in $BASE_OUT/<run>/; one row per run in
# $BASE_OUT/summary.csv; duckdb_check per schema at the end.
# R6 (tagged purges) runs on schema sbth, prepared with history tables.
# Run from the sysbench-tpcc directory (tpcc_duckdb.lua).

BASE_OUT=/opt/tools/dwl11-results
mkdir -p "$BASE_OUT"
export MYSQL_PWD=dba
SCHEMA="sbt"
M="mysql -h 127.0.0.1 -P 3306 -u dba"
O="--db-driver=mysql --mysql-host=127.0.0.1 --mysql-port=3306 --mysql-user=dba --mysql-password=dba --tables=10 --scale=2 --duckdb=on"
LAG_WAIT_MAX=3600   # seconds; a run that never catches up stops the script

#      run threads analytic max_trx max_rows delay_ms tagged
runs=(
  "R1 64  14 1000  100000  1000 no"
  "R2 64  14 50000 5000000 5000 no"
  "R3 512 14 1000  100000  1000 no"
  "R4 512 14 10000 1000000 2000 no"
  "R5 512 14 50000 5000000 5000 no"
  "R6 512 14 50000 5000000 5000 yes"
)

lag_bytes() {
  $M -N -e "SELECT VARIABLE_VALUE FROM performance_schema.global_status WHERE VARIABLE_NAME = 'duckdb_apply_lag_bytes'"
}

# Waits until the applier has caught up (lag 0). Gives up after LAG_WAIT_MAX
# seconds, or when the server does not answer (empty value), and says why.
wait_caught_up() {
  local waited=0 lag
  while :; do
    lag=$(lag_bytes)
    [ "$lag" = "0" ] && return 0
    if [ -z "$lag" ]; then echo "lag_bytes: no answer from the server" >&2; return 1; fi
    if [ "$waited" -ge "$LAG_WAIT_MAX" ]; then
      echo "applier still behind after ${LAG_WAIT_MAX}s (lag $lag bytes)" >&2; return 1
    fi
    sleep 5; waited=$((waited + 5))
  done
}

for entry in "${runs[@]}"; do
  read -r RUN THREADS ANALYTIC_THREADS MAXTRX MAXROWS DELAY TAGGED <<< "$entry"
  export RUN
  OUT="$BASE_OUT/$RUN"
  mkdir -p "$OUT"
  echo "=== $RUN (THREADS=$THREADS, MAXTRX=$MAXTRX, MAXROWS=$MAXROWS, DELAY=$DELAY, TAGGED=$TAGGED) ==="

  # The batch limits of this run.
  $M -e "SET GLOBAL duckdb_apply_batch_max_trx = $MAXTRX, duckdb_apply_batch_max_rows = $MAXROWS, duckdb_apply_batch_max_delay_ms = $DELAY"

  # Start from a caught-up applier (the previous run's backlog is not this run's).
  wait_caught_up || exit 1

  EXTRA=""
  if [[ "$TAGGED" == "yes" ]]; then
    EXTRA="--enable_purge=yes --purge_tag=on"
    SCHEMA="sbth"
  fi

  MYSQL="$M" DURATION=1500 INTERVAL=1 OUT="$OUT/apply.csv" SUMMARY_FORMAT=csv \
    /opt/tools/apply_sample.sh > "$OUT/apply_summary.csv" 2> "$OUT/apply_sample.log" &
  SAMPLE_PID=$!

  sysbench ./tpcc_duckdb.lua $O --mysql-db=$SCHEMA --threads="$THREADS" --analytic_threads="$ANALYTIC_THREADS" --analytic_mode=ON --time=400 --report-interval=10 $EXTRA run > "$OUT/sysbench.out" 2>&1

  # Wait for the applier to catch up: the catch-up time belongs to the run.
  wait_caught_up || echo "$RUN: summary taken without a full catch-up" >&2
  kill "$SAMPLE_PID" 2>/dev/null   # TERM: the sampler prints its summary
  wait "$SAMPLE_PID" 2>/dev/null   # ...and we wait until it has

  # One file for all runs: the header once (blank lines dropped, in case of
  # an older apply_sample.sh).
  grep -v '^$' "$OUT/apply_summary.csv" > "$OUT/apply_summary.clean.csv"
  [ -s "$BASE_OUT/summary.csv" ] || head -1 "$OUT/apply_summary.clean.csv" > "$BASE_OUT/summary.csv"
  tail -n +2 "$OUT/apply_summary.clean.csv" >> "$BASE_OUT/summary.csv"
done

# Every copy against InnoDB, once at the end, per schema.
for s in sbt sbth; do
  sysbench ./tpcc_duckdb.lua $O --mysql-db=$s duckdb_check > "$BASE_OUT/duckdb_check_$s.out" 2>&1
done
