# Copyright (c) 2026-present, Marco Tusa.
# DWL#12 memory probe: 4 TPC-H streams on SF10 (DuckDB's dbgen) in plain DuckDB, duckdb_memory() sampled by tag every 0.5 s.
# Usage: python -I memory_probe.py <data dir> [seconds, default 90]
import duckdb, sys, time, threading, collections
D = sys.argv[1]
db = duckdb.connect(D + '/tpch10.duckdb')
db.execute(f"SET memory_limit='4GB'; SET threads=4; SET temp_directory='{D}/tmp'")
if not db.execute("SELECT count(*) FROM duckdb_tables() WHERE table_name='lineitem'").fetchone()[0]:
    db.execute("LOAD tpch"); t=time.time(); db.execute("CALL dbgen(sf=10)"); print("dbgen", round(time.time()-t), "s", flush=True)
db.execute("LOAD tpch")
queries = {n: db.execute(f"SELECT query FROM tpch_queries() WHERE query_nr={n}").fetchone()[0] for n in range(1,23)}
print(db.execute("SELECT * FROM duckdb_memory() LIMIT 0").description and [d[0] for d in db.execute("SELECT * FROM duckdb_memory() LIMIT 0").description], flush=True)
stop = threading.Event(); done = collections.Counter()
def stream(k):
    c = db.cursor(); i = k
    while not stop.is_set():
        n = (i % 22) + 1; i += 1
        try: c.execute(queries[n]).fetchall(); done[n]+=1
        except Exception as e: print("Q", n, str(e)[:80], flush=True)
samples = []; costs = []
def sampler():
    c = db.cursor()
    while not stop.is_set():
        t = time.perf_counter()
        rows = c.execute("SELECT tag, memory_usage_bytes FROM duckdb_memory()").fetchall()
        costs.append(time.perf_counter() - t)
        samples.append(dict(rows)); time.sleep(0.5)
ths = [threading.Thread(target=stream, args=(k*5,)) for k in range(4)] + [threading.Thread(target=sampler)]
for t in ths: t.start()
time.sleep(float(sys.argv[2]) if len(sys.argv) > 2 else 90)
stop.set()
for t in ths: t.join()
tags = sorted({k for s in samples for k in s})
MB = 1 << 20
print(f"{len(samples)} samples, queries done {sum(done.values())}")
print(f"{'tag':22} {'avg MB':>8} {'max MB':>8}")
for tag in tags:
    v = [s.get(tag, 0) for s in samples]
    if max(v) > 0: print(f"{tag:22} {sum(v)/len(v)/MB:8.0f} {max(v)/MB:8.0f}")
tot = [sum(s.values()) for s in samples]
print(f"{'TOTAL':22} {sum(tot)/len(tot)/MB:8.0f} {max(tot)/MB:8.0f}")
costs.sort(); print(f"duckdb_memory() read: median {costs[len(costs)//2]*1e3:.2f} ms, p95 {costs[int(len(costs)*.95)]*1e3:.2f} ms (Python, includes its overhead)")
