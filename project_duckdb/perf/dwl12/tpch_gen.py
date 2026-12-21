# Copyright (c) 2026-present, Marco Tusa.
# Generate TPC-H SF10 with DuckDB's dbgen (pip package duckdb, run with python -I) and write one CSV per table.
import duckdb, sys, time
out = sys.argv[1]
c = duckdb.connect(out + '/gen.duckdb')
c.sql("SET memory_limit='6GB'; SET threads=4; SET temp_directory='" + out + "/tmp'")
c.sql("LOAD tpch")
t = time.time(); c.sql("CALL dbgen(sf=10)"); print("dbgen", round(time.time()-t), "s", flush=True)
for tb in ["region","nation","supplier","customer","part","partsupp","orders","lineitem"]:
    t = time.time()
    c.sql(f"COPY {tb} TO '{out}/{tb}.csv' (HEADER false, DELIMITER '|')")
    cols = [r[0] for r in c.sql(f"DESCRIBE {tb}").fetchall()]
    open(f"{out}/{tb}.cols", "w").write(",".join(cols))
    print(tb, round(time.time()-t), "s", flush=True)
