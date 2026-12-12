# DWL#25: Vector search in the DuckDB copy

Affects: Percona Server 9.7, MySQL 9.x — Status: proposal (created
2026-12-11) — Target: to decide (Marco to discuss with the engineer who
wrote Percona's HNSW index)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Store embeddings (VECTOR columns) in the DuckDB copy and answer similarity
searches there: nearest neighbours, filtered by other columns
("closest products with price < 20 in category X sold last year"), and
over history ("what was similar to this in 2024": `retain_history` keeps
every version of an embedding). DuckDB's columnar storage and vectorized
array functions make an exact scan much faster than InnoDB's row by row
scan, and filtered searches are where approximate indexes are weakest.

### CURRENT STATE

- MySQL 9.0+ (Community and Percona): the VECTOR type; Community has no
  distance function and no vector index (Oracle keeps them for HeatWave
  and MySQL AI, Enterprise).
- Percona Server: `DISTANCE(v1, v2, metric)` since 9.7.2-2; HNSW vector
  indexes (`VECTOR INDEX ... TYPE hnsw`) as a tech preview in 9.7.4-4.
  Confirmed 2026-12-11 (Percona docs, `vector-index.md`, and 9.7.4 release
  notes): implemented inside InnoDB with HNSW, following InnoDB's
  transaction rules; graphs in memory (`innodb_hnsw_max_memory`, default
  1 GiB; `Innodb_hnsw_memory_used`), recall tuned by
  `innodb_hnsw_ef_search` (default 40, the larger of it and LIMIT). A
  DuckDB copy cannot use it: the search there needs its own method.
  From the design document in the 9.7.4-4 tag (`Docs/percona-hnsw.md`,
  read 2026-12-11): the graph is an in-memory cache; its truth is an
  InnoDB aux table per index (`percona_vec_hnsw_<table_id>_<index_id>`,
  one row per node, hidden from SHOW TABLES); a hidden column
  `percona_vec_aux_id` on the base table (the `FTS_DOC_ID` device) ties a
  row version to its node; candidates from the shared graph are checked
  against the session's MVCC read view by reading the base row
  (`ha_innobase::vec_*`). "The aux table is engine-internal and never
  binlogged"; "the same approximate ORDER BY DISTANCE(...) LIMIT k can
  return different rows on the source and on a replica" (each builds its
  own random graph). Limits: one vector index per table, BIGINT UNSIGNED
  primary key, VECTOR NOT NULL, no INSTANT / LOCK=NONE while it exists,
  CASCADE foreign keys refused.
- For the applier (to verify after merging 9.7.4-4): the aux tables are
  not in the binary log and the hidden column is InnoDB-internal, so row
  events of a vector-indexed table should look as before; a test with
  such a table next to loaded tables checks it.
- DUCKDB_SE: a VECTOR column makes `SECONDARY_LOAD` fail (HOWTO, type
  table). DuckDB has `FLOAT[n]` arrays, `array_distance`,
  `array_cosine_distance`, `array_inner_product`, and the `vss` extension
  (HNSW through usearch; persistence experimental, WAL recovery limited;
  not built in the plugin).

## Requirements

1. **Portability (Marco, 2026-12-11): no dependency on Percona-only
   features.** The plugin must give the same capability on Oracle MySQL
   Community 9.x and on Percona Server. Hence:
   - the search must not rely on Percona's `DISTANCE()` or its HNSW index;
   - the plugin provides its own vector distance functions (loadable
     functions registered by the plugin, names to decide, for example
     `duckdb_vector_distance(v1, v2, 'COSINE')`), computed by the plugin's
     own code on InnoDB (exact, brute force) and in DuckDB when offloaded,
     with identical values;
   - on Percona Server, `DISTANCE()` queries are also offloaded (same
     metrics, same values), as an addition, not a requirement;
   - built and tested on upstream MySQL 9.7 too (with DWL#16).
2. VECTOR(n) columns loaded and applied as DuckDB `FLOAT[n]` (load, binlog
   applier, DDL refresh, history), the bytes exactly MySQL's (32-bit
   floats).
3. Exact nearest-neighbour search offloaded: `ORDER BY distance LIMIT k`
   with filters, joins, history scope. Results and distance values
   identical to InnoDB's exact computation (the same function code run in
   DuckDB, as for collations: floating-point sums in another order differ
   in the last digits).
4. Measured against InnoDB brute force and against Percona's HNSW index
   (speed and recall) on realistic sizes (100 K to 10 M vectors, 384 to
   1536 dimensions), filtered and unfiltered.

## Points to decide (Marco)

1. **Approximate against exact.** An HNSW search is approximate: InnoDB's
   index may return another top k than an exact scan. The rule "never a
   silently different answer" has no single answer to match here.
   Proposal: offload exact searches; a query InnoDB would answer through
   its HNSW index is either left to InnoDB, or answered exactly by DuckDB
   (better results, different from the index's), under a session
   variable. To decide. Note: Percona's own design accepts that the
   approximate answer differs between a source and its replicas (each
   builds its own random graph), so an approximate answer is not unique
   anyway.
2. **An index in DuckDB.** The `vss` HNSW index: experimental persistence
   and limited WAL recovery conflict with DWL#10 (crash safety).
   Proposal: start without an index (exact columnar scan, measured); an
   index only if the measurements ask for it, rebuilt at start if needed.
3. **Function names and signatures** of the plugin's distance functions
   (metrics: EUCLIDEAN, COSINE, DOT as Percona's; argument forms: VECTOR,
   string, binary).
4. Priority against DWL#10 (crash safety, must-have for Beta) and the
   demo.

## Dependent Tasks

- DWL#16 (portability: upstream MySQL build), DWL#10 (crash safety, if an
  index is kept in DuckDB), DWL#3 / DWL#4 (load and applier types).

## High Level Architecture (draft for the discussion, 2026-12-12; nothing implemented)

Five parts, each one a step with its own tests. Nothing here depends on
Percona-only code; the Percona-only parts are marked as such.

1. **Type: VECTOR(n) as DuckDB `FLOAT[n]`.** MySQL stores a VECTOR as n
   little-endian 32-bit floats; DuckDB's fixed-size array of FLOAT holds
   the same bytes. Load (Appender) and applier write the child vector of
   the array directly (`duckdb_create_array_type`,
   `duckdb_array_vector_get_child`): a copy of bytes, no conversion, so
   the values are exactly MySQL's. Results: a VECTOR column read back as
   its bytes (as MySQL sends it). Size: a 1536-dimension vector is 6 KB a
   row and floats compress poorly (10 M rows: about 60 GB in the
   repository); to measure, and a point for DWL#13 (storage space).
2. **The plugin's own distance functions (portable).** Registered by the
   plugin at init as loadable functions through MySQL's component service
   `udf_registration` (in MySQL Community too), for example
   `duckdb_vector_distance(v1, v2, 'EUCLIDEAN' | 'COSINE' | 'DOT')`. One
   C++ kernel computes them:
   - on InnoDB, as the loadable function's own code (exact, row by row);
   - in DuckDB, the same kernel registered as a DuckDB scalar function
     (`mysql_vector_distance`, `duckdb_mysql_functions`, as `mysql_weight`
     and `mysql_local_time`).
   Same code, same summation order, same machine: identical values by
   construction, whatever SIMD path the kernel takes. The metric
   definitions (what COSINE and DOT return exactly) follow Percona's
   `DISTANCE()` so the two agree where both exist; to verify against
   Percona's kernels.
3. **Percona's `DISTANCE()` (Percona only, optional).** On Percona Server
   the generator may also translate `DISTANCE(v, q, metric)`: through the
   server's own kernel called from DuckDB (the same pattern: MySQL's code
   run in DuckDB) or through the plugin's kernel if its values are shown
   identical. Built only when the server has `DISTANCE()`; the plugin
   still builds and runs on Oracle MySQL without it.
4. **Offload of nearest-neighbour queries.** `ORDER BY <distance> LIMIT k`
   with WHERE filters, joins, GROUP BY around it, history scope: the
   generator already translates ORDER BY / LIMIT; the distance is one more
   function. DuckDB runs a top-k (heap) over a columnar scan, filters
   first. Exact, so identical to InnoDB's exact answer. A query that
   InnoDB would answer through its HNSW index (Percona only): left to
   InnoDB by default; answered exactly by DuckDB only under a session
   variable (decision point 1).
5. **An index in DuckDB (later, only if measured necessary).** DuckDB's
   `vss` extension (HNSW, usearch) is not built today; its persistence is
   experimental and its WAL recovery limited (DWL#10). If exact scans are
   too slow at the sizes that matter, options to compare then: the
   index rebuilt in memory at start from the copy (never persisted, so
   crash safety unaffected), or a partitioned scan (IVF-style clusters
   stored as a column, computed at load).

Measurement plan before deciding part 5: exact top-k in DuckDB on 100 K,
1 M, 10 M vectors of 384 and 1536 dimensions, filtered and unfiltered,
against InnoDB brute force and Percona's HNSW (speed and recall), release
build, the Amazon ESCI products of Percona's vector post.

Order proposed: 1, 2, 4 (exact search end to end, portable), then the
measurements, then 3 and 5 as the measurements and the discussion with
the HNSW developer decide.

## Test Plan

To write after the decisions: MTR on VECTOR load / apply / history,
distance values against InnoDB bit for bit, top-k against InnoDB exact,
the same tests on an upstream MySQL 9.7 build; a benchmark with a public
embedding set (the Amazon ESCI products used in Percona's vector post).
