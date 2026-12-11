SET threads = 4;
SET memory_limit = '6GB';
SET temp_directory = '/opt/duckdb_tmp/dwl24/tmp';
-- h_time: 100M rows in time order (auto-increment primary key), 1995-2026
CREATE TABLE h_time AS SELECT i AS id, DATE '1995-01-01' + CAST(i * 11688 // 100000000 AS INTEGER) AS d, CAST((i * 7919) % 1000000 + 1 AS INTEGER) AS cust, CAST((i * 31) % 10000 AS INTEGER) AS m10k, CAST((i * 31) % 1000 AS INTEGER) AS m1k, CAST(i % 100 AS INTEGER) AS m100, CAST(i % 10 AS INTEGER) AS m10, CAST(((i * 2654435761) % 100000) / 100.0 AS DECIMAL(10,2)) AS price, ['new','paid','shipped','returned'][1 + CAST((i * 13) % 4 AS INTEGER)] AS status, 'customer ' || ((i * 7919) % 1000000 + 1) AS name, CASE WHEN DATE '1995-01-01' + CAST(i * 11688 // 100000000 AS INTEGER) < DATE '2025-01-01' THEN TIMESTAMP '2025-06-01' END AS __archived_at, CASE WHEN (i * 2654435761) % 10 < 3 THEN TIMESTAMP '2025-06-01' END AS __archived_mix FROM range(100000000) t(i);
SELECT count(*), min(d), max(d), count(__archived_at), count(__archived_mix) FROM h_time;
