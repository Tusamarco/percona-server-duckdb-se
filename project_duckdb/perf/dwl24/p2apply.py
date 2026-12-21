# Applier cost through the plugin: each batch committed on InnoDB, then the
# time until duckdb_apply_lag_bytes is 0 again. DWL#24 spike phase 2.
# Usage: p2apply.py <round> (round picks disjoint row sets)
import subprocess, sys, time
MYSQL = ["/opt/mysql_source/percona-server-9.7-release/runtime_output_directory/mysql",
         "-S", "/tmp/claude-1000/t49.sock", "-uroot", "spike", "-N", "-B"]
def q(sql):
    return subprocess.run(MYSQL, input=sql, capture_output=True, text=True, check=True).stdout
def lag():
    return int(q("SHOW GLOBAL STATUS LIKE 'duckdb_apply_lag_bytes';").split()[1])
r = int(sys.argv[1])
base = 18_750_000 + r * 7      # live rows: ids 18,750,000 .. 19,999,999
batches = [
 ("insert 100k rows, one transaction",
  f"INSERT INTO hist SELECT 30000000 + {r} * 1000000 + n, '2026-12-31', n % 1000000 + 1, 'new', 1.00 FROM (SELECT a.d + 10*b.d + 100*c.d + 1000*e.d + 10000*f.d AS n FROM digits a, digits b, digits c, digits e, digits f) s;"),
 ("update price of 10k scattered live rows",
  f"UPDATE hist SET price = price + 1 WHERE id >= {base} AND id < 20000000 AND (id - {base}) % 125 = 0;"),
 ("plain delete of 10k scattered live rows",
  f"DELETE FROM hist WHERE id >= {base + 1} AND id < 20000000 AND (id - {base + 1}) % 125 = 0;"),
 ("purge (archive marks) of 10k scattered live rows",
  f"SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge'; DELETE FROM hist WHERE id >= {base + 2} AND id < 20000000 AND (id - {base + 2}) % 125 = 0; SET gtid_next = 'AUTOMATIC';"),
]
for label, sql in batches:
    while lag() != 0: time.sleep(0.05)
    t0 = time.time()
    q(sql)
    t1 = time.time()
    while lag() != 0: time.sleep(0.02)
    t2 = time.time()
    print(f"{label:50s} InnoDB {1000*(t1-t0):8.0f} ms   applied after commit {1000*(t2-t1):8.0f} ms")
