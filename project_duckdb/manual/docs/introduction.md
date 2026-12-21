# Introduction

This page explains what DUCKDB_SE is, the problem it solves, how it works in
short, and when it helps.

## The problem

InnoDB is built for transactions: many small reads and writes by primary
key, with row locks and crash safety. Analytical queries (scans of millions
of rows, aggregations, large joins) are slow on it, and running them on the
production server competes with the transactional load. The usual answer is
a second system (a data warehouse, a column store) fed by an ETL pipeline or
by replication, with its own operations, its own SQL dialect and a delay.

A second need is history. Production tables are often purged to keep them
small, but the purged rows are still wanted for reporting and audits. Keeping
them in InnoDB makes the tables large again; moving them elsewhere is another
pipeline.

## What DUCKDB_SE does

DUCKDB_SE adds DuckDB, an embedded analytical database, to the server as a
[secondary engine](https://dev.mysql.com/doc/refman/9.7/en/create-table-secondary-engine.html):

- **InnoDB stays the primary engine.** Every write goes to InnoDB as usual;
  the application does not change.
- **A columnar copy in DuckDB.** A table declared with
  `SECONDARY_ENGINE = duckdb` and loaded with `ALTER TABLE ... SECONDARY_LOAD`
  gets a copy in DuckDB, stored column by column and compressed, in one
  native DuckDB file.
- **Kept current from the binary log.** A binlog applier inside the plugin
  reads the server's binary log and applies each committed transaction to
  the copy, in binary log order, in batches. The applied position is stored
  in DuckDB in the same transaction as the data, so after a crash nothing is
  lost or applied twice.
- **Queries run where they are faster.** The optimizer offers a query to the
  plugin; when its tables have copies and the query is expensive enough, the
  plugin translates it into DuckDB SQL and DuckDB runs it, vectorized and in
  parallel. A query the plugin cannot run with exactly InnoDB's result is
  refused and runs on InnoDB: the plugin never returns a different answer.
- **History retention.** For a table with
  `SECONDARY_ENGINE_ATTRIBUTE '{"retain_history": true}'`, rows deleted by a
  purge (a transaction tagged with the GTID tag `duckdb_avoid_purge`) are
  kept in DuckDB as archived rows. InnoDB keeps only live data; queries see
  the live rows by default (`duckdb_history_scope = LIVE`) or live and
  archived rows (`FULL`).

Everything is one plugin library: no change to the server's core code and no
fork of DuckDB.

## How it works, in short

```mermaid
flowchart TB
    subgraph mysqld
      direction TB
      SQL[SQL layer and optimizer] -->|writes| INNO[(InnoDB)]
      INNO --> BL[Binary log]
      BL -->|after commit| AP[Binlog applier]
      SQL -->|offloaded query| OFF[Query offload]
      AP --> EX[Executor pool]
      OFF --> EX
      EX --> DDB[(DuckDB<br/>repository.duckdb)]
    end
```

The [Architecture](architecture/index.md) chapter describes each component:
the [binlog applier](architecture/applier.md), the
[query offload](architecture/offload.md), the
[collation handling](architecture/collations.md) that keeps results
identical to InnoDB, the [FULL scope guard](architecture/guard.md),
[resource governance](architecture/resources.md) and the others.

## When it helps

- Reporting and analytical queries on tables of millions of rows:
  aggregations, GROUP BY, joins, window functions, ROLLUP.
- Dashboards that read recent data from the production server without a
  separate warehouse: the copy follows InnoDB within about a second under
  normal load, and a session can wait for its own last write
  (`duckdb_offload_wait_applied`).
- Keeping the full history of purged tables queryable, without keeping it in
  InnoDB.

It does not help short queries by primary key or small result sets: those
stay on InnoDB, which the optimizer chooses by cost.

## Results so far

- **TPC-H**: all 22 queries are offloaded with results identical to InnoDB.
- **A sensor workload** of 10.5 million readings (release build, November
  2026): the offloaded queries ran 55 to 584 times faster than on InnoDB,
  with identical results (for example 31.9 s on InnoDB, 0.055 s in DuckDB).

Every offloaded query is checked against InnoDB in the test suite: each query
runs with `use_secondary_engine` OFF and FORCED and the results are compared.

## What it requires

- Percona Server for MySQL 9.7 built with the plugin (see
  [Building](install/building.md)).
- Row-based binary logging with GTIDs: `log_bin`, `binlog_format = ROW`,
  `binlog_row_image = FULL`, `binlog_row_metadata = FULL`,
  `gtid_mode = ON`, `binlog_order_commits = ON` (see
  [Server configuration](config/server.md)).
- Tables with a primary key.

## Limitations

The [Limitations](operations/limitations.md) page lists what this version
does not do.

## Other implementations

Other projects bring DuckDB to MySQL-family servers in different ways: a
service beside the server, a forked analytic replica, a storage engine.
[Comparison with other implementations](about/comparison.md) compares them
and says which fits best when.
