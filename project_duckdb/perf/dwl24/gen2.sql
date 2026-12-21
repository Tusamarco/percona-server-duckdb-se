SET threads = 4;
SET memory_limit = '6GB';
SET temp_directory = '/opt/duckdb_tmp/dwl24/tmp';
-- h_rand: same rows, random order (dates scattered over row groups, like a composite PK)
CREATE TABLE h_rand AS SELECT * FROM h_time ORDER BY hash(id);
-- h_cust: same rows clustered by customer
CREATE TABLE h_cust AS SELECT * FROM h_time ORDER BY cust, id;
CHECKPOINT;
