SET threads = 4;
SET memory_limit = '6GB';
-- ===== h_time
-- U1 range 1 month (FULL)
SELECT count(*), sum(price) FROM h_time WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_time WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_time WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
-- U1 YEAR()=1997 AND MONTH()=9 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_time WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_time WHERE year(d) = 1997 AND month(d) = 9;
-- S1 cust=42, 100 rows (FULL)
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
SELECT count(*), sum(price) FROM h_time WHERE cust = 42;
-- S1 cust=42 (LIVE, clustered archive)
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x WHERE cust = 42;
-- S9 id = 12345678 (FULL)
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_time WHERE id = 12345678;
-- sel 10k rows 0.01% (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10k = 7;
-- sel 100k rows 0.1% (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_time WHERE m1k = 7;
-- sel 1M rows 1% (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_time WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_time WHERE m100 = 7;
-- sel 10M rows 10% (FULL)
SELECT count(*), sum(price) FROM h_time WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_time WHERE m10 = 7;
-- S3 price range 0.1% (FULL)
SELECT count(*), sum(price) FROM h_time WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_time WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_time WHERE price >= 100 AND price < 101;
-- I0 all rows (FULL)
SELECT count(*), sum(price) FROM h_time;
SELECT count(*), sum(price) FROM h_time;
SELECT count(*), sum(price) FROM h_time;
-- I0 live rows, archive clustered (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_at IS NULL) x;
-- I0 live rows, archive scattered 30% (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_time WHERE __archived_mix IS NULL) x;
-- ===== h_rand
-- U1 range 1 month (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_rand WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_rand WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
-- U1 YEAR()=1997 AND MONTH()=9 (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_rand WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_rand WHERE year(d) = 1997 AND month(d) = 9;
-- S1 cust=42, 100 rows (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE cust = 42;
SELECT count(*), sum(price) FROM h_rand WHERE cust = 42;
SELECT count(*), sum(price) FROM h_rand WHERE cust = 42;
-- S1 cust=42 (LIVE, clustered archive)
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x WHERE cust = 42;
-- S9 id = 12345678 (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_rand WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_rand WHERE id = 12345678;
-- sel 10k rows 0.01% (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m10k = 7;
-- sel 100k rows 0.1% (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m1k = 7;
-- sel 1M rows 1% (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m100 = 7;
-- sel 10M rows 10% (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_rand WHERE m10 = 7;
-- S3 price range 0.1% (FULL)
SELECT count(*), sum(price) FROM h_rand WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_rand WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_rand WHERE price >= 100 AND price < 101;
-- I0 all rows (FULL)
SELECT count(*), sum(price) FROM h_rand;
SELECT count(*), sum(price) FROM h_rand;
SELECT count(*), sum(price) FROM h_rand;
-- I0 live rows, archive clustered (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_at IS NULL) x;
-- I0 live rows, archive scattered 30% (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_rand WHERE __archived_mix IS NULL) x;
-- ===== h_cust
-- U1 range 1 month (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_cust WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
SELECT count(*), sum(price) FROM h_cust WHERE d BETWEEN DATE '1997-09-01' AND DATE '1997-09-30';
-- U1 YEAR()=1997 AND MONTH()=9 (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_cust WHERE year(d) = 1997 AND month(d) = 9;
SELECT count(*), sum(price) FROM h_cust WHERE year(d) = 1997 AND month(d) = 9;
-- S1 cust=42, 100 rows (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE cust = 42;
SELECT count(*), sum(price) FROM h_cust WHERE cust = 42;
SELECT count(*), sum(price) FROM h_cust WHERE cust = 42;
-- S1 cust=42 (LIVE, clustered archive)
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x WHERE cust = 42;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x WHERE cust = 42;
-- S9 id = 12345678 (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_cust WHERE id = 12345678;
SELECT count(*), sum(price) FROM h_cust WHERE id = 12345678;
-- sel 10k rows 0.01% (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m10k = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m10k = 7;
-- sel 100k rows 0.1% (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m1k = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m1k = 7;
-- sel 1M rows 1% (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m100 = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m100 = 7;
-- sel 10M rows 10% (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m10 = 7;
SELECT count(*), sum(price) FROM h_cust WHERE m10 = 7;
-- S3 price range 0.1% (FULL)
SELECT count(*), sum(price) FROM h_cust WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_cust WHERE price >= 100 AND price < 101;
SELECT count(*), sum(price) FROM h_cust WHERE price >= 100 AND price < 101;
-- I0 all rows (FULL)
SELECT count(*), sum(price) FROM h_cust;
SELECT count(*), sum(price) FROM h_cust;
SELECT count(*), sum(price) FROM h_cust;
-- I0 live rows, archive clustered (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_at IS NULL) x;
-- I0 live rows, archive scattered 30% (LIVE)
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_mix IS NULL) x;
SELECT count(*), sum(price) FROM (SELECT * FROM h_cust WHERE __archived_mix IS NULL) x;
