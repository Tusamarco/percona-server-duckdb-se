#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL-12 step 5: the cost of DuckDB's checkpoints in the applier at several
# duckdb_checkpoint_threshold values. Per argument <threshold>[:q] (bytes,
# K / M / G suffix; ":q" runs two TPC-H streams through DuckDB during the
# catch-up): restart mysqld (clean shutdown timed), build a backlog with the
# applier off (sysbench-tpcc, 64 threads, 90 s, as DWL-11's catch-up), set
# the threshold, turn the applier on and time the catch-up while sampling
# every 0.2 s: WAL size, DuckDB memory, and the commit time counter (its
# largest step in one sample is close to the longest single commit, the
# committer being one thread).
# Usage: ./ckpt_bench.sh 16M 256M 1G 1G:q ...   (bench instance clio_bench)
# VAR=<plugin variable> varies another size instead (DWL-12 step 6:
# VAR=duckdb_apply_batch_max_bytes ./ckpt_bench.sh 0 1G 512M 256M).
D=${D:-/opt/mysql_instances/clio_bench}; R=${R:-/opt/mysql_source/percona-server-9.7-release/runtime_output_directory}
SOCK=${SOCK:-/tmp/claude-1000/spike3399.sock}
M="$R/mysql -uroot -S $SOCK -N"
Q=$(dirname "$(readlink -f "$0")")/../../tpch/tpch_queries.sql
stat_of() { $M -e "show global status like '$1'" 2>/dev/null | awk '{print $2}'; }
st() { $M -e "show global status where variable_name in ('duckdb_apply_time_commit_us','duckdb_apply_time_read_us','duckdb_apply_time_write_us','duckdb_apply_transactions_read')" | awk '{printf "%s ", $2}'; }
bytes() { numfmt --from=iec "$1"; }
SPIDS=""
streams() {  # two TPC-H streams, FORCED into DuckDB, until $D/ckpt_q.stop
  for s in 1 2; do
    ( grep -v '^--' "$Q" | grep . > "$D/ckpt_q.$s"
      while [ ! -e "$D/ckpt_q.stop" ]; do
        shuf "$D/ckpt_q.$s" | while IFS= read -r q; do
          [ -e "$D/ckpt_q.stop" ] && break
          $M tpch -e "SET SESSION use_secondary_engine = FORCED; SET SESSION duckdb_offload_wait_applied = OFF; $q" >/dev/null 2>&1
        done
      done ) &
    SPIDS="$SPIDS $!"
  done
}
for arg in "$@"; do
  thr=${arg%%:*}; mode=${arg#*:}; [ "$mode" = "$arg" ] && mode=""
  t0=$(date +%s.%N)
  $R/mysqladmin -uroot -S $SOCK shutdown 2>/dev/null
  while pgrep -f "defaults-file=$D/my.cnf" >/dev/null; do sleep 0.2; done
  shut=$(echo "$(date +%s.%N) - $t0" | bc)
  $R/mysqld --defaults-file=$D/my.cnf >/dev/null 2>&1 &
  for i in $(seq 300); do $M -e "select 1" >/dev/null 2>&1 && break; sleep 1; done
  for i in $(seq 300); do [ "$(stat_of duckdb_apply_reader_state)" = idle ] && break; sleep 1; done
  $M -e "set global ${VAR:-duckdb_checkpoint_threshold} = $(bytes $thr)"
  $M -e "set global duckdb_enable=OFF"
  (cd /opt/sysbench-tpcc/duckdb && timeout $(( ${LOAD:-90} + 20 )) sysbench ./tpcc_duckdb.lua --db-driver=mysql --mysql-socket=$SOCK --mysql-user=root --mysql-db=sbt --tables=2 --scale=2 --duckdb=on --threads=64 --time=${LOAD:-90} run >/dev/null 2>&1)
  $M -e "set global duckdb_enable=ON"
  for i in $(seq 120); do [ "$(stat_of duckdb_apply_reader_state)" != "" ] && break; sleep 0.5; done
  rm -f "$D/ckpt_q.stop"; SPIDS=""; [ "$mode" = q ] && streams
  trace="$D/ckpt_trace_${arg/:/_}_$(date +%H%M%S).txt"
  a=$(st); ts=$(date +%s.%N)
  prev=$(stat_of duckdb_apply_time_commit_us); maxstep=0; maxwal=0; maxmem=0
  while :; do
    sleep 0.2
    c=$(stat_of duckdb_apply_time_commit_us); w=$(stat_of duckdb_wal_bytes); m=$(stat_of duckdb_memory_used_bytes)
    [ -n "$c" ] && [ -n "$prev" ] && [ $((c - prev)) -gt $maxstep ] && maxstep=$((c - prev)); prev=$c
    [ -n "$w" ] && [ "$w" -gt $maxwal ] && maxwal=$w
    [ -n "$m" ] && [ "$m" -gt $maxmem ] && maxmem=$m
    state=$(stat_of duckdb_apply_reader_state)
    echo "$(echo "$(date +%s.%N) - $ts" | bc) $c $w $m ${state// /_}" >> "$trace"
    [ "$state" = idle ] && break
    (( $(echo "$(date +%s.%N) - $ts > 600" | bc) )) && { echo "timeout"; break; }
  done
  t=$(echo "$(date +%s.%N) - $ts" | bc); b=$(st)
  [ "$mode" = q ] && echo "  queries run in DuckDB during the run: $(stat_of duckdb_offload_queries)"
  touch "$D/ckpt_q.stop"; [ -n "$SPIDS" ] && wait $SPIDS
  endwal=$(stat_of duckdb_wal_bytes); endwal=${endwal:-0}
  echo "  batches $(stat_of duckdb_apply_batches), closed by bytes $(stat_of duckdb_apply_batches_closed_by_bytes), largest batch $(( $(stat_of duckdb_apply_batch_memory_max) / 1048576 )) MB, mysqld RSS $(( $(ps -o rss= -p $(pgrep -f "defaults-file=$D/my.cnf")) / 1024 )) MB"
  echo "$arg $t $a $b $maxstep $maxwal $maxmem $endwal $shut" | awk '{n=$10-$6; printf "%-8s %6d trx in %5.1f s = %5.0f trx/s | commit %5.1f s (%4.0f us/trx), longest ~%4.1f s | WAL max %5.0f MB, at end %5.0f MB | memory max %5.0f MB | previous shutdown %4.1f s\n", $1, n, $2, n/$2, ($7-$3)/1e6, ($7-$3)/n, $11/1e6, $12/1048576, $14/1048576, $13/1048576, $15}'
done
# We stop mysqld after the last run: a server left running would answer
# the next session's checks with the old plugin and settings.
$R/mysqladmin -uroot -S $SOCK shutdown 2>/dev/null
while pgrep -f "defaults-file=$D/my.cnf" >/dev/null; do sleep 0.2; done
