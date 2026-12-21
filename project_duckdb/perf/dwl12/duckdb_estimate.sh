#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# DWL-12 step 1b: per TPC-H query, DuckDB's own estimate (sum of the
# estimated rows of every operator in DuckDB's plan, from the plugin's
# EXPLAIN notes) and what getting it costs: EXPLAIN with FORCED (MySQL,
# translation, DuckDB planning) minus EXPLAIN with OFF (MySQL planning
# only), best of 5 each.
# Usage: SOCK=<socket> ./duckdb_estimate.sh
R=${R:-/opt/mysql_source/percona-server-9.7-release/runtime_output_directory}
M="$R/mysql -uroot -S ${SOCK:-/tmp/claude-1000/spike3399.sock} -N tpch"
Q=$(dirname "$0")/../../tpch/tpch_queries.sql
best() {  # best of 5 runs of statement $2 with use_secondary_engine=$1, in ms
  local b=""
  for r in 1 2 3 4 5; do
    s=$(date +%s%N)
    $M -e "SET SESSION use_secondary_engine = $1; $2" >/dev/null
    t=$(( ($(date +%s%N) - s) / 1000 ))
    if [ -z "$b" ] || [ $t -lt $b ]; then b=$t; fi
  done
  echo "scale=1; $b / 1000" | bc
}
n=0
grep -v '^--' "$Q" | grep . | while IFS= read -r q; do
  n=$((n+1))
  est=$($M -e "SET SESSION use_secondary_engine = FORCED; EXPLAIN $q; SHOW WARNINGS" |
        grep -o '~[0-9,]* rows\?' | tr -d '~,a-z ' | awk '{s+=$1} END {printf "%.0f", s}')
  f=$(best FORCED "EXPLAIN $q"); o=$(best OFF "EXPLAIN $q")
  printf "Q%-3d duckdb_estimate %14s  explain_duckdb_ms %7s  explain_innodb_ms %7s\n" $n "$est" "$f" "$o"
done
