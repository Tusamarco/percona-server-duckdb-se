SET threads = 4;
SET memory_limit = '6GB';
SET temp_directory = '/opt/duckdb_tmp/dwl24/tmp';
-- build ART: cust (100 rows per value)
CREATE INDEX h_time_cust ON h_time(cust);
-- build ART: id (unique)
CREATE INDEX h_time_id ON h_time(id);
-- build ART: m10k (10k rows per value)
CREATE INDEX h_time_m10k ON h_time(m10k);
-- build ART: m1k (100k rows per value)
CREATE INDEX h_time_m1k ON h_time(m1k);
CHECKPOINT;
SELECT database_size, memory_usage FROM pragma_database_size();
