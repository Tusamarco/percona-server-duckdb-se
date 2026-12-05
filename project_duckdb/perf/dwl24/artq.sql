SET threads = 4;
SET memory_limit = '6GB';
-- S1 cust=42 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
-- S1 cust=42 (LIVE, as the plugin writes it)
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
-- S1 cust=42 (LIVE, rewrite rowid IN)
SELECT count(*), sum(price) FROM h_time WHERE rowid IN (SELECT rowid FROM h_time WHERE cust = 42) AND __archived_at IS NULL;
SELECT count(*), sum(price) FROM h_time WHERE rowid IN (SELECT rowid FROM h_time WHERE cust = 42) AND __archived_at IS NULL;
SELECT count(*), sum(price) FROM h_time WHERE rowid IN (SELECT rowid FROM h_time WHERE cust = 42) AND __archived_at IS NULL;
-- S1 cust=42 (LIVE, rewrite: index first, filter after)
SELECT count(*), sum(price) FROM (SELECT price, __archived_at FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_at IS NULL;
SELECT count(*), sum(price) FROM (SELECT price, __archived_at FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_at IS NULL;
SELECT count(*), sum(price) FROM (SELECT price, __archived_at FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_at IS NULL;
-- S5 cust=42 AND status='paid' (FULL)
SELECT count(*), sum(price) FROM h_time WHERE cust = 42 AND status = 'paid';
SELECT count(*), sum(price) FROM h_time WHERE cust = 42 AND status = 'paid';
SELECT count(*), sum(price) FROM h_time WHERE cust = 42 AND status = 'paid';
-- S2 cust IN (42,77,1003) (FULL)
SELECT count(*), sum(price) FROM h_time WHERE cust IN (42, 77, 1003);
SELECT count(*), sum(price) FROM h_time WHERE cust IN (42, 77, 1003);
SELECT count(*), sum(price) FROM h_time WHERE cust IN (42, 77, 1003);
-- S3 cust BETWEEN 42 AND 51, 1000 rows (FULL)
SELECT count(*), sum(price) FROM h_time WHERE cust BETWEEN 42 AND 51;
SELECT count(*), sum(price) FROM h_time WHERE cust BETWEEN 42 AND 51;
SELECT count(*), sum(price) FROM h_time WHERE cust BETWEEN 42 AND 51;
-- S9 id = 12345678 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
-- sel 10k rows m10k=7 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
-- sel 100k rows m1k=7 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
