#!/bin/bash
# Copyright (c) 2026-present, Marco Tusa.
# Load the SF10 CSV files into the tpch schema of the bench instance, then
# load the DuckDB copies. No binary log for the bulk load: the copies are
# made by SECONDARY_LOAD afterwards.
set -e
D=/opt/mysql_instances/clio_bench/tpch_sf10
R=/opt/mysql_source/percona-server-9.7-release/runtime_output_directory
M="$R/mysql -uroot -S /tmp/claude-1000/spike3399.sock --local-infile=1"
T=/opt/mysql_source/percona-server/project_duckdb/tpch
$M -e "SET GLOBAL local_infile = ON"
$M < $T/tpch_schema.sql
for tb in region nation supplier customer part partsupp orders lineitem; do
  s=$(date +%s)
  cols=$(tr 'a-z' 'A-Z' < $D/$tb.cols)
  $M tpch -e "SET SESSION sql_log_bin = 0, foreign_key_checks = 0, unique_checks = 0, sql_mode = '';
    LOAD DATA LOCAL INFILE '$D/$tb.csv' INTO TABLE ${tb^^} FIELDS TERMINATED BY '|' OPTIONALLY ENCLOSED BY '\"' ($cols)"
  echo "$tb $(( $(date +%s) - s )) s"
done
$M tpch -e "ANALYZE TABLE REGION, NATION, SUPPLIER, CUSTOMER, PART, PARTSUPP, ORDERS, LINEITEM" >/dev/null
for tb in REGION NATION SUPPLIER CUSTOMER PART PARTSUPP ORDERS LINEITEM; do
  s=$(date +%s); $M tpch -e "ALTER TABLE $tb SECONDARY_LOAD"; echo "load $tb $(( $(date +%s) - s )) s"
done
sed -n '/^-- Q15/,/GROUP BY l_suppkey;/p' $T/tpch_data.sql | $M tpch
$M -e "SET GLOBAL local_infile = OFF"
$M tpch -e "SELECT 'LINEITEM', COUNT(*) FROM LINEITEM UNION ALL SELECT 'ORDERS', COUNT(*) FROM ORDERS"
