# EXPLAIN

This page describes how we check whether a query runs in DuckDB, which SQL
the plugin sends to DuckDB, and which plan DuckDB uses for it: with
`EXPLAIN`, the optimizer trace and a status counter.

## EXPLAIN FORMAT=TREE

```sql
SET SESSION secondary_engine_cost_threshold = 1000;
EXPLAIN FORMAT=TREE SELECT grp, SUM(amount) FROM g GROUP BY grp;
-- -> ... in secondary engine DUCKDB          runs in DuckDB
SHOW WARNINGS;
-- Note 1003  Query is executed in secondary engine; the actual query plan may diverge ...
-- Note 3877  DuckDB SQL: SELECT CAST(t0."grp" AS BIGINT), ... FROM lake."db"."g" AS t0 GROUP BY t0."grp"
-- Note 3877  DuckDB plan (1/4): ╭─ Hash Group By ...   (DuckDB's own plan, the one that runs)

EXPLAIN FORMAT=TREE SELECT UPPER(ci), COUNT(*) FROM g GROUP BY UPPER(ci);
-- an InnoDB plan (no DUCKDB): refused (unsupported_function:upper), runs on InnoDB
-- with FORCED: EXPLAIN fails with the reason (error 3877)
```

- `in secondary engine DUCKDB` in the plan means that the query runs in
  DuckDB.
- The plan lines are MySQL's. DuckDB makes its own plan from the generated
  SQL; that plan, the one that runs, is shown in the notes returned by
  `SHOW WARNINGS`. Long text is split into numbered notes
  (`DuckDB plan (1/4)`, ...).
- A refused query shows an InnoDB plan, without `DUCKDB`. With
  `use_secondary_engine = FORCED` the `EXPLAIN` fails with the reason
  (error 3877). The reasons are listed in
  [Refusal reasons](../reference/refusals.md).
- Below `secondary_engine_cost_threshold` MySQL does not try the secondary
  engine at all; the example lowers it so that a small test table is
  offloaded (see [Queries in DuckDB](queries.md)).
- `EXPLAIN ANALYZE` is not available for secondary engines (error 1235).

The status variable
[`duckdb_offload_explained`](../reference/status.md#duckdb_offload_explained)
counts the `EXPLAIN` statements whose query would run in DuckDB.

## Optimizer trace

The generated SQL, or the reason for refusing the query, is also in the
optimizer trace:

```sql
SET optimizer_trace = 'enabled=on';
SELECT grp, SUM(amount) FROM g GROUP BY grp;
SELECT TRACE FROM information_schema.OPTIMIZER_TRACE\G   -- "duckdb_offload": {"sql": ...}
```

The trace also shows the query lane chosen for the statement and why
(`duckdb_lane`; see [Resources](../config/resources.md)).

## Counting offloaded queries

The session status variable `Secondary_engine_execution_count` (a MySQL
counter) also counts the queries sent to the secondary engine. The plugin's
own counters, [`duckdb_offload_queries`](../reference/status.md#duckdb_offload_queries)
and [`duckdb_offload_refused`](../reference/status.md#duckdb_offload_refused),
are described in [Status variables](../reference/status.md).
