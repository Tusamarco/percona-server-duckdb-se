# Writes apply.sql: applier-style writes (inserts, archive marks, deletes by
# key) on a copy without indexes (h_noidx) and on h_time with 4 ART indexes.
# DWL#24 spike, 2026-12-05. Run: python3 apply_gen.py; duckbench <db> apply.sql
import random
random.seed(24)
N = 100_000_000
def ids(kind, n, off):
    if kind == "rand":
        return random.sample(range(N), n)
    return list(range(N - off - n, N - off))  # recent ids
lines = ["SET threads = 4;", "SET memory_limit = '6GB';",
         "SET temp_directory = '/opt/duckdb_tmp/dwl24/tmp';",
         "-- copy without indexes",
         "CREATE TABLE IF NOT EXISTS h_noidx AS SELECT * FROM h_time;", "CHECKPOINT;"]
gen = lambda lo, n: (f"SELECT i AS id, DATE '2026-12-31' AS d, CAST(i % 1000000 + 1 AS INTEGER) AS cust, "
                     f"CAST(i % 10000 AS INTEGER), CAST(i % 1000 AS INTEGER), CAST(i % 100 AS INTEGER), "
                     f"CAST(i % 10 AS INTEGER), CAST(1.00 AS DECIMAL(10,2)), 'new', 'x', NULL::TIMESTAMP, "
                     f"NULL::TIMESTAMP FROM range({lo}, {lo + n}) t(i)")
off = 0
for t in ("h_noidx", "h_time"):
    lines.append(f"-- ===== {t} ({'no index' if t == 'h_noidx' else '4 ART: id, cust, m10k, m1k'})")
    for r in range(3):
        lo = 200_000_000 + (0 if t == 'h_noidx' else 1_000_000) + r * 10_000
        lines.append(f"-- insert 10k rows (run {r + 1})")
        lines.append(f"INSERT INTO {t} {gen(lo, 10000)};")
    for kind in ("rand", "recent"):
        for n in (100, 1000):
            for form in ("join", "inlist"):
                for r in range(2):
                    k = ids(kind, n, off); off += n
                    lines.append(f"-- archive marks {n} {kind} keys, {form} (run {r + 1})")
                    if form == "join":
                        lines.append(f"CREATE OR REPLACE TEMP TABLE k AS SELECT unnest([{','.join(map(str, k))}]::BIGINT[]) AS id;")
                        lines.append(f"UPDATE {t} AS t SET __archived_mix = TIMESTAMP '2026-12-05' FROM k WHERE t.id = k.id AND t.__archived_mix IS NULL;")
                    else:
                        lines.append(f"UPDATE {t} SET __archived_mix = TIMESTAMP '2026-12-05' WHERE id IN ({','.join(map(str, k))}) AND __archived_mix IS NULL;")
    for kind in ("rand", "recent"):
        for form in ("join", "inlist"):
            for r in range(2):
                k = ids(kind, 1000, off); off += 1000
                lines.append(f"-- delete 1000 {kind} keys, {form} (run {r + 1})")
                if form == "join":
                    lines.append(f"CREATE OR REPLACE TEMP TABLE k AS SELECT unnest([{','.join(map(str, k))}]::BIGINT[]) AS id;")
                    lines.append(f"DELETE FROM {t} AS t WHERE EXISTS (SELECT 1 FROM k WHERE k.id = t.id);")
                else:
                    lines.append(f"DELETE FROM {t} WHERE id IN ({','.join(map(str, k))});")
    lines.append(f"-- checkpoint after the writes ({t})")
    lines.append("CHECKPOINT;")
open("apply.sql", "w").write("\n".join(lines) + "\n")
