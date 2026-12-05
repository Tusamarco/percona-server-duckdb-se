# Writes apply1.sql: the applier-style writes on h_noidx (100M rows, HDD)
# with no index, then one ART on cust (non-unique), then one ART on id
# (unique, the primary key case). DWL#24 spike, 2026-12-05.
import random
random.seed(1)
N = 100_000_000
L = ["SET threads = 4;", "SET memory_limit = '6GB';",
     "SET temp_directory = '/opt/duckdb_tmp/dwl24/tmp';"]
nxt = [300_000_000]
def writes(tag):
    for r in range(2):
        lo = nxt[0]; nxt[0] += 10_000
        L.append(f"-- {tag}: insert 10k rows (run {r + 1})")
        L.append(f"INSERT INTO h_noidx SELECT i, DATE '2026-12-31', CAST(i % 1000000 + 1 AS INTEGER), 0, 0, 0, 0, 1.00, 'new', 'x', NULL, NULL FROM range({lo}, {lo + 10000}) t(i);")
    for r in range(2):
        k = random.sample(range(N), 1000)
        L.append(f"CREATE OR REPLACE TEMP TABLE k AS SELECT unnest([{','.join(map(str, k))}]::BIGINT[]) AS id;")
        L.append(f"-- {tag}: archive marks 1000 random keys, join (run {r + 1})")
        L.append("UPDATE h_noidx AS t SET __archived_mix = TIMESTAMP '2026-12-05' FROM k WHERE t.id = k.id AND t.__archived_mix IS NULL;")
    for r in range(2):
        k = random.sample(range(N), 1000)
        L.append(f"CREATE OR REPLACE TEMP TABLE k AS SELECT unnest([{','.join(map(str, k))}]::BIGINT[]) AS id;")
        L.append(f"-- {tag}: delete 1000 random keys, join (run {r + 1})")
        L.append("DELETE FROM h_noidx AS t WHERE EXISTS (SELECT 1 FROM k WHERE k.id = t.id);")
    L.append(f"-- {tag}: checkpoint")
    L.append("CHECKPOINT;")
writes("no index")
L += ["-- build ART on cust", "CREATE INDEX hn_cust ON h_noidx(cust);", "CHECKPOINT;"]
writes("ART cust")
L += ["DROP INDEX hn_cust;", "CHECKPOINT;", "-- build ART on id", "CREATE INDEX hn_id ON h_noidx(id);", "CHECKPOINT;"]
writes("ART id")
L += ["DROP INDEX hn_id;", "CHECKPOINT;"]
open("apply1.sql", "w").write("\n".join(L) + "\n")
