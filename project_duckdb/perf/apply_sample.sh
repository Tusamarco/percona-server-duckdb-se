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
# DWL#11 step 11a: samples the binlog applier every INTERVAL seconds while a
# write load runs, writes one CSV line per sample, and at the end (DURATION
# reached, or Ctrl-C) prints a summary: lag (max, p50, p95, p99), applied
# transactions and rows per second, batches, and where the applier's time
# went (reading and decoding, writing in DuckDB, COMMIT, refresh after DDL),
# and the waits of the queries offloaded meanwhile: to run in DuckDB, for
# an executor thread, for the applier (read your writes).
#
# usage: MYSQL="mysql -h host -P 3306 -u dba -pSECRET" \
#        DURATION=600 INTERVAL=1 OUT=apply-run1.csv ./apply_sample.sh
#        ./apply_sample.sh --summary apply-run1.csv   (the summary again)
# SUMMARY_FORMAT=csv prints the summary as a CSV header and one row (RUN,
# if set, fills its first column), to collect several runs in one file;
# the default is text.
# The user needs to read performance_schema.global_status.
INTERVAL=${INTERVAL:-1}
DURATION=${DURATION:-0}   # 0: until Ctrl-C
OUT=${OUT:-apply-$(date +%Y%m%d-%H%M%S).csv}

VARS="duckdb_apply_lag_seconds duckdb_apply_lag_bytes duckdb_apply_transactions_read
duckdb_apply_rows_written duckdb_apply_batches duckdb_apply_time_read_us
duckdb_apply_time_write_us duckdb_apply_time_commit_us duckdb_apply_time_refresh_us
duckdb_apply_reader_state_code duckdb_memory_used_bytes duckdb_apply_last_batch
duckdb_offload_queries duckdb_offload_waits duckdb_query_waits
duckdb_query_wait_us duckdb_executor_queue_waits duckdb_executor_queue_wait_us
duckdb_apply_time_wait_commit_us duckdb_apply_batch_memory_max"
IN=$(for v in $VARS; do printf "'%s'," "$v"; done | sed 's/,$//')
# One query per sample, the values in the order of VARS.
ORDER=$(for v in $VARS; do printf "'%s'," "$v"; done | sed 's/,$//')
# duckdb_apply_last_batch is empty until the first batch: three empty
# columns, so that every CSV row has the same columns.
# Builds before DWL-12 (2026-12-18) name the query waits
# duckdb_query_slot_waits / _wait_us: same columns.
QUERY="SELECT GROUP_CONCAT(IF(VARIABLE_NAME = 'duckdb_apply_last_batch' AND VARIABLE_VALUE = '', ',,', VARIABLE_VALUE)
         ORDER BY FIELD(REPLACE(VARIABLE_NAME, 'duckdb_query_slot_wait', 'duckdb_query_wait'), $ORDER) SEPARATOR '|')
       FROM performance_schema.global_status
       WHERE VARIABLE_NAME IN ($IN, 'duckdb_query_slot_waits', 'duckdb_query_slot_wait_us')"


summary() {
  awk -F, -v fmt="${SUMMARY_FORMAT:-text}" -v run="${RUN:-}" 'NR == 2 { first = $0 }
           NR > 1  { n++; lag[n] = $2; if ($2 > max) max = $2; last = $0
                     if (n == 1) t0 = $1
                     if ($2 > 0 || $3 > 0) behind = $1 - t0
                     if ($12 > mem) mem = $12 }
           END {
             if (n < 2) { print "not enough samples"; exit }
             split(first, a, ","); split(last, b, ",")
             secs = b[1] - a[1]; if (secs <= 0) secs = 1
             # Sort the lag samples for the percentiles.
             for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++)
               if (lag[j] < lag[i]) { t = lag[i]; lag[i] = lag[j]; lag[j] = t }
             p50 = lag[int(n * 0.50 + 0.5) > 0 ? int(n * 0.50 + 0.5) : 1]
             p95 = lag[int(n * 0.95 + 0.5) > 0 ? int(n * 0.95 + 0.5) : 1]
             p99 = lag[int(n * 0.99 + 0.5) > 0 ? int(n * 0.99 + 0.5) : 1]
             trx = b[4] - a[4]; rows = b[5] - a[5]; batches = b[6] - a[6]
             rd = b[7] - a[7]; wr = b[8] - a[8]; cm = b[9] - a[9]; rf = b[10] - a[10]
             busy = rd + wr + cm + rf; if (busy <= 0) busy = 1
             # Queries offloaded and their waits (columns 16-21; a CSV of an
             # older version has none: zeros). The slot wait belongs to the
             # queries; the executor queue wait counts every DuckDB task that
             # waited over 1 ms, applier tasks included, divided per query.
             q = b[16] - a[16]; ryw = b[17] - a[17]
             sw = b[18] - a[18]; swus = b[19] - a[19]
             qw = b[20] - a[20]; qwus = b[21] - a[21]
             qd = (q > 0 ? q : 1)
             # DWL-11 11h (columns 22-23; empty in older CSVs): the committer
             # writes and commits beside the reader, so busy can pass 100%;
             # reader = reading + waiting for the committer, committer =
             # write + commit, each as a share of the wall time.
             wt = b[22] - a[22]; bmem = b[23] + 0
             rdr = 100 * (rd + wt) / (secs * 1e6); cmt = 100 * (wr + cm) / (secs * 1e6)
             if (fmt == "csv") {
               print "run,samples,seconds,lag_max,lag_p50,lag_p95,lag_p99,trx_per_s,rows_per_s,batches,trx_per_batch,busy_pct,read_pct,write_pct,commit_pct,refresh_pct,write_ms_per_batch,commit_ms_per_batch,behind_until_s,memory_max_mb,queries_per_s,slot_waited_pct,slot_wait_ms_per_query,queue_waits,queue_wait_ms_per_query,ryw_waits,reader_pct,reader_wait_commit_pct,committer_pct,batch_memory_max_mb"
               printf "%s,%d,%d,%.3f,%.3f,%.3f,%.3f,%.0f,%.0f,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.0f,%.1f,%.1f,%.2f,%d,%.2f,%d,%.1f,%.1f,%.1f,%.0f\n",
                      run, n, secs, max, p50, p95, p99, trx / secs, rows / secs, batches,
                      (batches > 0 ? trx / batches : 0), 100 * busy / (secs * 1e6),
                      100 * rd / busy, 100 * wr / busy, 100 * cm / busy, 100 * rf / busy,
                      (batches > 0 ? wr / batches / 1000 : 0), (batches > 0 ? cm / batches / 1000 : 0),
                      behind, mem / 1048576, q / secs, 100 * sw / qd, swus / qd / 1000,
                      qw, qwus / qd / 1000, ryw, rdr, 100 * wt / (secs * 1e6), cmt, bmem / 1048576
               exit
             }
             printf "samples %d over %d s\n", n, secs
             printf "lag seconds: max %.3f  p50 %.3f  p95 %.3f  p99 %.3f\n", max, p50, p95, p99
             printf "applied: %.0f transactions/s, %.0f rows/s, %d batches (%.1f transactions per batch)\n",
                    trx / secs, rows / secs, batches, (batches > 0 ? trx / batches : 0)
             printf "applier busy %.1f%% of the time: read %.1f%%  write %.1f%%  commit %.1f%%  refresh %.1f%%\n",
                    100 * busy / (secs * 1e6), 100 * rd / busy, 100 * wr / busy, 100 * cm / busy, 100 * rf / busy
             if (batches > 0)
               printf "per batch: write %.1f ms, commit %.1f ms\n", wr / batches / 1000, cm / batches / 1000
             printf "last sample behind (lag > 0): %d s after the start; DuckDB memory max %.0f MB\n", behind, mem / 1048576
             printf "since DWL-11 11h: reader %.1f%% of the time (of it waiting for the committer %.1f%%), committer %.1f%%; largest batch %.0f MB\n",
                    rdr, 100 * wt / (secs * 1e6), cmt, bmem / 1048576
             printf "queries offloaded: %.1f/s; %.1f%% waited for a slot (%.2f ms per query); %d executor queue waits (%.2f ms per query, applier tasks included); %d read-your-writes waits\n",
                    q / secs, 100 * sw / qd, swus / qd / 1000, qw, qwus / qd / 1000, ryw
           }' "$OUT"
}
if [ "${1:-}" = "--summary" ]; then
  OUT=${2:?the CSV file}
  summary
  exit 0
fi
: "${MYSQL:?set MYSQL to the mysql command with connection options}"
trap 'echo >&2; summary; exit 0' INT TERM
echo "time,lag_seconds,lag_bytes,transactions_read,rows_written,batches,time_read_us,time_write_us,time_commit_us,time_refresh_us,state_code,memory_used_bytes,last_batch_trx,last_batch_rows,last_batch_ms,offload_queries,offload_waits,slot_waits,slot_wait_us,queue_waits,queue_wait_us,wait_commit_us,batch_memory_max" > "$OUT"

# On stderr: stdout carries only the summary (SUMMARY_FORMAT=csv: one row).
echo "sampling every ${INTERVAL}s into $OUT$( [ "$DURATION" -gt 0 ] && echo " for ${DURATION}s"), Ctrl-C to stop" >&2
start=$(date +%s)
while :; do
  now=$(date +%s)
  if [ "$DURATION" -gt 0 ] && [ $((now - start)) -ge "$DURATION" ]; then break; fi
  row=$($MYSQL -N -B -e "$QUERY" 2>/dev/null)
  if [ -n "$row" ]; then
    # last_batch is "trx,rows,ms": three CSV columns.
    echo "$now,$(echo "$row" | tr '|' ',')" >> "$OUT"
  fi
  sleep "$INTERVAL"
done
summary
