# Comparison with other implementations

Four projects bring DuckDB's columnar engine to MySQL-family servers, and
none is best everywhere. This page compares them with the same questions for
all four: where the data lives, how a query reaches DuckDB, whether answers
can differ from the server's, how commits stay safe after a crash, how fast
they are and how mature each one is. It is meant to help choose, not to sell: one author of
this manual also builds DUCKDB_SE, so its limits are listed as plainly as the
others'.

!!! note "As of 2026-12-21"
    Everything here comes from each project's public documentation and a
    reading of its source code on 2026-12-21 (see
    [Sources and method](#sources-and-method)). The projects move fast and
    this page will age; corrections from their authors are welcome.

In short:

- **DBTrail** wins on reach (any MySQL, MariaDB, PostgreSQL, managed cloud)
  and on time travel.
- **AliSQL** is the most proven, as a whole analytic replica on Alibaba
  Cloud.
- **MariaDB's DuckDB engine** is the simplest way to put an analytic table
  next to live InnoDB tables, and the only one that joins them in one query.
- **DUCKDB_SE** gives answers identical to InnoDB's, with history kept
  beyond purges, but is the youngest.

## The four approaches

**[DBTrail](https://github.com/dbtrail/dbtrail)** is a separate service, not
part of the server. It reads the binary log like a replica, keeps a columnar
copy as Parquet on disk or S3, and answers through a MySQL-protocol proxy
that sends writes and cheap reads to MySQL and expensive SELECTs to DuckDB.
It adds time travel (`AS OF`), row history and undo SQL. Apache-2.0, written
in Go, with a paid managed service.

**[AliSQL DuckDB engine](https://github.com/alibaba/AliSQL)** is part of
Alibaba's fork of MySQL 8.0.44. `ENGINE=DuckDB` tables hold their data only
in DuckDB; typically a whole instance runs in DuckDB mode as an analytic
replica of an InnoDB primary. Queries on DuckDB tables bypass MySQL's
optimizer and run entirely in DuckDB. It ships in Alibaba Cloud RDS as a
"DuckDB analysis instance". GPL v2; MySQL and DuckDB are both modified.

**[MariaDB DuckDB engine](https://mariadb.com/docs/server/server-usage/storage-engines/duckdb-storage-engine)**
is a storage engine plugin for MariaDB 11.4 to 13.2. `ENGINE=DuckDB` tables
live only in DuckDB; SELECTs are pushed down to DuckDB, and DuckDB tables can
be joined with InnoDB tables in the same query. Declared stable with plugin
2.0.1 (December 2026), drawing on AliSQL's design. GPL v2, upstream DuckDB.

**DUCKDB_SE** (this manual) is a secondary engine plugin for MySQL-family
servers, built today on Percona Server 9.7. InnoDB stays the primary copy; a binlog applier inside the server keeps
a DuckDB copy, and MySQL's optimizer offloads eligible queries, refusing
anything it cannot translate exactly. Rows deleted by tagged purges stay in
DuckDB as history. Beta, GPL v2, no changes to the server code.

## Architecture

DuckDB runs beside the server, in a replica, or inside it:

```mermaid
flowchart TB
    subgraph S[DUCKDB_SE: a secondary engine plugin]
      direction TB
      S1[(InnoDB tables<br/>source of truth)] -->|binlog applier| S2[(DuckDB copy<br/>plus purged history)]
    end
    subgraph M[MariaDB DuckDB: a storage engine]
      direction TB
      M1[(InnoDB tables)] <-->|joined in one query| M2[(DuckDB tables, only copy)]
    end
    subgraph A[AliSQL: a forked analytic replica]
      direction TB
      A1[(MySQL primary<br/>InnoDB tables)] -->|binlog| A2[(AliSQL replica<br/>DuckDB tables, only copy)]
    end
    subgraph T[DBTrail: a service beside the server]
      direction TB
      T1[(MySQL server<br/>InnoDB tables)] -->|binlog| T2[(DBTrail service<br/>Parquet copy, DuckDB queries<br/>clients via its proxy)]
    end
```

DBTrail and AliSQL keep DuckDB out of the primary server: one in a separate
service, the other in an analytic replica. MariaDB's engine and DUCKDB_SE run
DuckDB inside the server; MariaDB stores some tables only in DuckDB, while
DUCKDB_SE keeps InnoDB as the source of truth and a DuckDB copy beside it.

## At a glance

| | DBTrail | AliSQL | MariaDB DuckDB | DUCKDB_SE |
|---|---|---|---|---|
| Runs with | MySQL 8.0 to 9.7, Percona, MariaDB, RDS, Aurora, PostgreSQL | AliSQL 8.0.44 (own fork) | MariaDB 11.4 to 13.2 | Percona Server 9.7 today; the interfaces it needs are in MySQL and Percona Server 8.4 and later (port planned). Not MariaDB |
| Managed cloud | Yes (RDS, Aurora) | Alibaba Cloud RDS | Not documented | No (custom plugin) |
| Where data lives | InnoDB plus a Parquet copy outside | DuckDB only, for DuckDB tables | DuckDB only, for DuckDB tables | InnoDB plus a DuckDB copy inside the server |
| How a query reaches DuckDB | Proxy: cost from MySQL's EXPLAIN, text rules | Whole query text, no MySQL optimizer | Whole query text, guarded; rejected ones run in MariaDB | MySQL optimizer on the resolved query |
| Unsupported query | Sent to MySQL | DuckDB error | Error if DuckDB fails; lexical mismatch runs in MariaDB | Runs on InnoDB (LIVE), error (FULL) |
| Answers identical to the server | Not guaranteed; expensive queries may differ by design | Not guaranteed; collations approximated | Not guaranteed; collations approximated, gaps documented | Refuses rather than differ; MySQL's collation code inside DuckDB |
| Freshness | Snapshot plus indexed changes; seconds behind | Replica lag; primary is immediate | Immediate (data lives there) | Applied at each commit; own writes waited for |
| Uniqueness enforced | By MySQL | No | No | By InnoDB |
| Joins with InnoDB tables | Via MySQL only | No (one engine per query) | Yes | No (all tables need a copy) |
| History beyond deletes | Every change, time travel, undo; 48 h without S3 | No | No | Rows purged from InnoDB kept and queryable |
| Crash and commit safety | At-least-once with clean-up | Binlog position in DuckDB, binlog truncated to it | No real two-phase commit with the binlog | Applied position in the same DuckDB transaction |
| Risk to the server | None (separate process) | DuckDB inside mysqld | DuckDB inside mariadbd | DuckDB inside mysqld |
| DuckDB | 1.5.6, upstream | 1.5.1 snapshot, patched | 2.0.1, upstream | 2.0.1, upstream |
| Maturity | Active, with a managed service | Releases since January 2026, in Alibaba Cloud production | Stable since December 2026 | Beta, started November 2026, one developer |
| Tests | Real MySQL 8.0, 8.4, 9.7 in CI; randomized copy checker | MTR tests, replication crash tests included | MTR tests, part of them disabled | MTR and unit tests; no CI yet (planned for GA) |
| License | Apache-2.0 | GPL v2 | GPL v2 | GPL v2 |

## Who is better when

| Situation | Best fit | Why |
|---|---|---|
| Managed cloud (RDS, Aurora), or nothing may be installed in the server | DBTrail | The only one that runs beside any server without a plugin |
| Several database families (MySQL, MariaDB, PostgreSQL) | DBTrail | One tool for all of them |
| Recover a wrong change, see a row as it was at a time | DBTrail | Time travel and undo SQL; the others have nothing equivalent |
| A whole analytic replica in production today, on Alibaba Cloud | AliSQL | In Alibaba Cloud RDS, batched replica apply with crash tests |
| MariaDB users wanting analytic tables now | MariaDB DuckDB | Packaged for MariaDB 11.4 to 13.2, simplest setup |
| Analytic tables joined with live InnoDB tables in one query | MariaDB DuckDB | The only one that joins the two engines inside a query |
| Data loaded in bulk or append-only, where DuckDB can be the only copy | AliSQL or MariaDB DuckDB | Storing data once in DuckDB is the simplest and smallest |
| Reports must return exactly what InnoDB returns (finance, audit, regulated data) | DUCKDB_SE | Refuses whatever it cannot translate exactly; InnoDB answers instead |
| Reports must see a commit made a moment ago | DUCKDB_SE, or a DuckDB-only table (AliSQL, MariaDB) | Applied at each commit, the session's own writes waited for |
| Keep years of history that OLTP purges, queryable with SQL | DUCKDB_SE | Purged rows stay in the copy; FULL scope reads them |
| MySQL / Percona Server shops wanting HTAP in the same instance, keeping InnoDB as the source of truth | DUCKDB_SE | Plugin only, no server fork, InnoDB unchanged |
| Production today, with vendor support and a track record | AliSQL (Alibaba Cloud) or DBTrail (managed service) | DUCKDB_SE is beta; MariaDB's engine is newly stable |

Where a team cannot accept any risk to the OLTP server, an external service
(DBTrail) or a separate analytic replica (AliSQL, or DUCKDB_SE on a
[replica](../config/replicas.md)) keeps DuckDB's memory use and crashes away
from the primary.

## Speed

We measured three of the four on the same machine on 2026-11-28: HammerDB
TPROC-H at scale factor 100 (about 600 million LINEITEM rows), release
builds, the same workload for all three. DBTrail was not measured. Sum of
the mean query times in seconds (21 queries, Q15 left out because AliSQL
and MariaDB returned no valid time for it; lower is better):

| VUsers | DUCKDB_SE | AliSQL | MariaDB DuckDB |
|---|---|---|---|
| 1 | 21.7 | **20.6** | 25.7 |
| 2 | **37.3** | 38.5 | 43.1 |
| 4 | 69.1 | **67.7** | 75.9 |
| 8 | 134.7 | **125.3** | 153.6 |
| 16 | 279.7 | **246.5** | 275.9 |

The three are close: AliSQL is ahead by up to 13%, DUCKDB_SE is ahead of
MariaDB's engine up to 8 VUsers and level at 16, and each is the fastest
on some of the queries. The run is old: DUCKDB_SE was then the proof of
concept, before DuckDB v2.0.1 and before its later SQL and applier work,
and the other two may have changed as well. The per-query results and the
method are in the
[repository README](https://github.com/Tusamarco/percona-server-duckdb-se/blob/duckdb-beta/.github/README.md#performance).
A new run, DBTrail included, is planned.

## Known limits of each

Only behavior that a project documents, or that we confirmed in its source
code, is listed here; each point links to where it can be checked.

### DBTrail

- Expensive queries may answer differently from MySQL by design: a recorded
  product decision accepts differences in collations, LIKE escapes, NULL in
  `CONCAT`/`GREATEST` and unsigned arithmetic for them
  ([routing and SQL on the copy](https://github.com/dbtrail/dbtrail/blob/main/docs/time-travel-sql.md)).
- String comparisons on the copy use DuckDB's `nocase` collation, not
  MySQL's collations.
- The copy is cut at event time, not at transaction ends: very large or long
  transactions can become visible in parts.
- Without S3, history is kept for 48 hours.

### AliSQL

- Collations are mapped to DuckDB's NOCASE / NOACCENT; ENUM and SET are
  stored as text; DECIMAL above 38 digits is stored as DOUBLE by default
  ([DuckDB engine guide](https://github.com/alibaba/AliSQL/blob/master/wiki/duckdb/duckdb-en.md)).
- PRIMARY KEY and UNIQUE are not enforced on DuckDB tables.
- It runs only on the AliSQL fork of MySQL 8.0, and its DuckDB is a patched
  development snapshot, so following new MySQL and DuckDB releases is work
  for the project.

### MariaDB DuckDB

- Collations are mapped to DuckDB's NOCASE / NOACCENT; DECIMAL above 38
  digits is stored as DOUBLE; ENUM and SET are stored as text
  ([documentation](https://mariadb.com/docs/server/server-usage/storage-engines/duckdb-storage-engine)).
- No real two-phase commit with the binary log; PRIMARY KEY and UNIQUE are
  not enforced; replica apply is not crash-safe (documented).
- A pushed-down query that DuckDB fails returns the DuckDB error to the
  client.

### DUCKDB_SE

- Young: beta since late 2026, one developer working with an AI assistant,
  no production use yet, no CI, no sanitizer or randomized query testing
  (planned for GA, DWL#15).
- XtraBackup does not copy the DuckDB copy itself: an online backup takes
  two plugin functions around XtraBackup (the copy, then the binary log
  written meanwhile, replayed at restore), and the same functions around
  `CLONE INSTANCE` with the copy moved by hand; a logical backup of
  history tables is not available yet
  (see [Backup and restore](../operations/backup.md)). The file
  format follows the embedded DuckDB version (see
  [Upgrading](../install/upgrading.md)), and the file does not shrink by
  itself.
- With history retention the DuckDB copy is the only copy of purged rows,
  so it must be backed up like primary data, and it needs `sync_binlog = 1`
  and `innodb_flush_log_at_trx_commit = 1` (enforced while history copies
  exist).
- A session waits only for its own writes; there is a single applier; binary
  logs are kept while the applier is behind, so a stuck applier grows binlog
  disk use.
- Coverage gaps fall back to InnoDB (for example UPPER/LOWER, REGEXP, JSON
  functions, recursive CTEs, see [SQL support](../using/sql-support.md));
  nothing is offloaded inside a multi-statement transaction; it is built
  and tested only on Percona Server 9.7 so far (MySQL and 8.4 are planned;
  MariaDB is not supported).

The full list is on the [Limitations](../operations/limitations.md) page.

## Sources and method

Everything here comes from each project's public documentation and a reading
of its source code on 2026-12-21, and, for speed, from our HammerDB run of
2026-11-28 (see [Speed](#speed)). DBTrail was not installed or run. Speed
figures published by each project come from different workloads and
hardware and are not comparable, so they are left out.

- DBTrail: [repository](https://github.com/dbtrail/dbtrail),
  [SQL on the copy and routing](https://github.com/dbtrail/dbtrail/blob/main/docs/time-travel-sql.md)
- AliSQL: [repository](https://github.com/alibaba/AliSQL),
  [DuckDB engine guide](https://github.com/alibaba/AliSQL/blob/master/wiki/duckdb/duckdb-en.md),
  [Alibaba Cloud DuckDB analysis instance](https://help.aliyun.com/en/rds/apsaradb-rds-for-mysql/duckdb-analysis-instance)
- MariaDB DuckDB: [documentation](https://mariadb.com/docs/server/server-usage/storage-engines/duckdb-storage-engine),
  [upstream repository](https://github.com/drrtuy/duckdb-engine),
  [in-tree code](https://github.com/MariaDB/server/tree/main/storage/duckdb),
  [announcement](https://mariadb.org/duckdb-storage-engine-for-mariadb-when-the-sea-lion-learns-to-quack/)
- DUCKDB_SE: this manual and its
  [repository](https://github.com/Tusamarco/percona-server-duckdb-se)

Prepared by Marco Tusa with Clio Annali, an Anthropic Claude model.
