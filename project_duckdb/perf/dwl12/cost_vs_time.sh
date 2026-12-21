#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL-12 step 1: per TPC-H query, MySQL's cost estimate (Last_query_cost,
# that is thd->m_current_query_cost, the value the offload decision reads)
# and DuckDB's time alone (best of 3, use_secondary_engine = FORCED).
# Usage: SOCK=<socket> ./cost_vs_time.sh
R=${R:-/opt/mysql_source/percona-server-9.7-release/runtime_output_directory}
M="$R/mysql -uroot -S ${SOCK:-/tmp/claude-1000/spike3399.sock} -N tpch"
Q=$(dirname "$0")/../../tpch/tpch_queries.sql
n=0
grep -v '^--' "$Q" | grep . | while IFS= read -r q; do
  n=$((n+1))
  cost=$($M -e "SET SESSION use_secondary_engine = OFF; EXPLAIN $q; SHOW SESSION STATUS LIKE 'Last_query_cost'" | tail -1 | awk '{printf "%.0f", $2}')
  best=""
  for r in 1 2 3; do
    s=$(date +%s.%N)
    $M -e "SET SESSION use_secondary_engine = FORCED; $q" >/dev/null || { best="ERR"; break; }
    t=$(echo "$(date +%s.%N) - $s" | bc)
    if [ -z "$best" ] || (( $(echo "$t < $best" | bc) )); then best=$t; fi
  done
  printf "Q%-3d cost %12s  duckdb %8s s\n" $n "$cost" "$best"
done
