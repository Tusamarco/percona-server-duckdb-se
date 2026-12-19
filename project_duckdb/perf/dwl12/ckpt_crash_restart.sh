#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL-12 step 5: restart time after a crash with a large DuckDB WAL. With
# duckdb_checkpoint_threshold at <threshold>, build a backlog (sysbench-tpcc
# 64 threads, <seconds>), let the applier catch up, record the WAL size,
# kill -9 mysqld, start it again and time: until the plugin reports the
# repository open (DuckDB replayed the WAL), and until the applier is idle.
# Usage: ./ckpt_crash_restart.sh <threshold> [seconds of load, default 90]
D=${D:-/opt/mysql_instances/clio_bench}; R=${R:-/opt/mysql_source/percona-server-9.7-release/runtime_output_directory}
SOCK=${SOCK:-/tmp/claude-1000/spike3399.sock}
M="$R/mysql -uroot -S $SOCK -N"
stat_of() { $M -e "show global status like '$1'" 2>/dev/null | awk '{print $2}'; }
thr=$1; secs=${2:-90}
pgrep -f "defaults-file=$D/my.cnf" >/dev/null || { $R/mysqld --defaults-file=$D/my.cnf >/dev/null 2>&1 & }
for i in $(seq 300); do $M -e "select 1" >/dev/null 2>&1 && break; sleep 1; done
for i in $(seq 300); do [ "$(stat_of duckdb_apply_reader_state)" = idle ] && break; sleep 1; done
# The threshold in my.cnf would be cleaner; SET PERSIST keeps it across the
# restart without editing the file.
$M -e "set persist duckdb_checkpoint_threshold = $(numfmt --from=iec $thr)"
(cd /opt/sysbench-tpcc/duckdb && timeout $((secs + 20)) sysbench ./tpcc_duckdb.lua --db-driver=mysql --mysql-socket=$SOCK --mysql-user=root --mysql-db=sbt --tables=2 --scale=2 --duckdb=on --threads=64 --time=$secs run >/dev/null 2>&1)
for i in $(seq 600); do [ "$(stat_of duckdb_apply_reader_state)" = idle ] && break; sleep 1; done
wal=$(stat_of duckdb_wal_bytes)
pid=$(pgrep -f "defaults-file=$D/my.cnf"); kill -9 $pid
while kill -0 $pid 2>/dev/null; do sleep 0.1; done
lines=$(wc -l < $D/error.log)
t0=$(date +%s.%N)
$R/mysqld --defaults-file=$D/my.cnf >/dev/null 2>&1 &
until tail -n +$((lines + 1)) $D/error.log | grep -q "DuckDB repository: file="; do sleep 0.1; done
t_open=$(echo "$(date +%s.%N) - $t0" | bc)
for i in $(seq 3000); do [ "$(stat_of duckdb_apply_reader_state)" = idle ] && break; sleep 0.2; done
t_idle=$(echo "$(date +%s.%N) - $t0" | bc)
$M -e "set persist duckdb_checkpoint_threshold = 16777216; reset persist duckdb_checkpoint_threshold"
printf "%-6s WAL at the crash %6.0f MB | repository open after %5.1f s, applier idle after %5.1f s (mysqld start included)\n" \
  $thr $(echo "$wal / 1048576" | bc) $t_open $t_idle
