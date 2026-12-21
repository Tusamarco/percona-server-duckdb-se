SET threads = 4;
SET memory_limit = '6GB';
-- LIVE scattered archive (30%), cust=42, as the plugin writes it
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x WHERE cust = 42;
-- LIVE scattered archive, rewrite index first
SELECT count(*), sum(price) FROM (SELECT price, __archived_mix FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_mix IS NULL;
SELECT count(*), sum(price) FROM (SELECT price, __archived_mix FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_mix IS NULL;
SELECT count(*), sum(price) FROM (SELECT price, __archived_mix FROM h_time WHERE cust = 42 OFFSET 0) x WHERE __archived_mix IS NULL;
-- one-sided range cust > 999990 (~1000 rows)
EXPLAIN ANALYZE SELECT count(*) FROM h_time WHERE cust > 999990;
-- range on id (clustered) 1000 rows
EXPLAIN ANALYZE SELECT count(*) FROM h_time WHERE id >= 5000000 AND id < 5001000;
