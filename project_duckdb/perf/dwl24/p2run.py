# Runs each query 3 times in one mysql session and prints the times (ms),
# measured with NOW(6) around each statement. DWL#24 spike phase 2.
import subprocess, sys
MYSQL = ["/opt/mysql_source/percona-server-9.7-release/runtime_output_directory/mysql",
         "-S", "/tmp/claude-1000/t49.sock", "-uroot", "spike", "-N", "-B"]
Q = [
 ("FULL cust = 42 (100 rows in 20M)", "FULL", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist WHERE cust = 42"),
 ("LIVE cust = 42", "LIVE", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist WHERE cust = 42"),
 ("LIVE cust = 42 on InnoDB (no InnoDB index on cust)", "LIVE", "OFF", "SELECT COUNT(*), SUM(price) FROM hist WHERE cust = 42"),
 ("FULL cust IN (42, 77, 1003)", "FULL", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist WHERE cust IN (42, 77, 1003)"),
 ("FULL a month of 1997, range", "FULL", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist WHERE d >= '1997-09-01' AND d < '1997-10-01'"),
 ("FULL a month of 1997, YEAR() AND MONTH()", "FULL", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist WHERE YEAR(d) = 1997 AND MONTH(d) = 9"),
 ("FULL all rows", "FULL", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist"),
 ("LIVE all rows (archive by age)", "LIVE", "FORCED", "SELECT COUNT(*), SUM(price) FROM hist"),
 ("LIVE all rows on InnoDB", "LIVE", "OFF", "SELECT COUNT(*), SUM(price) FROM hist"),
]
sql = []
for label, scope, mode, q in Q:
    sql.append(f"SET SESSION duckdb_history_scope = {scope}, use_secondary_engine = {mode};")
    for r in range(3):
        sql.append("SET @t = NOW(6);")
        sql.append(q + ";")
        sql.append(f"SELECT CONCAT('T|{label}|', TIMESTAMPDIFF(MICROSECOND, @t, NOW(6)) / 1000);")
out = subprocess.run(MYSQL, input="\n".join(sql), capture_output=True, text=True)
res = {}
last = {}
lines = out.stdout.splitlines()
for i, l in enumerate(lines):
    if l.startswith("T|"):
        _, label, ms = l.split("|")
        res.setdefault(label, []).append(float(ms))
        last[label] = lines[i - 1]
for label, *_ in Q:
    t = res.get(label, [])
    print(f"{label:55s} " + "  ".join(f"{x:8.1f}" for x in t) + f"   result: {last.get(label)}")
if out.stderr: print(out.stderr[:500])
