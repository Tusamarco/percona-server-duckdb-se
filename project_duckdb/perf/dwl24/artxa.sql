SET threads = 4;
-- S1 cust=42 (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
-- S1 cust=42 (LIVE, as the plugin writes it)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
-- S1 cust=42 (LIVE, rewrite rowid IN)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE rowid IN (SELECT rowid FROM h_time WHERE cust = 42) AND __archived_at IS NULL;
-- S1 cust=42 (LIVE, rewrite: index first, filter after)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM (SELECT price, __archived_at FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_at IS NULL;
-- S5 cust=42 AND status='paid' (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE cust = 42 AND status = 'paid';
-- S2 cust IN (42,77,1003) (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE cust IN (42, 77, 1003);
-- S3 cust BETWEEN 42 AND 51, 1000 rows (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE cust BETWEEN 42 AND 51;
-- S9 id = 12345678 (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
-- sel 10k rows m10k=7 (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
-- sel 100k rows m1k=7 (FULL)
EXPLAIN ANALYZE SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
