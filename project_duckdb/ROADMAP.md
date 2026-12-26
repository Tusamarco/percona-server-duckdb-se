# DUCKDB_SE: where we are going

Copyright (c) 2026-present, Marco Tusa. Written with Clio Annali, an
Anthropic Claude model.

DUCKDB_SE puts DuckDB inside MySQL: InnoDB keeps running the
application, a columnar copy in DuckDB answers the reports, and it keeps
the history InnoDB no longer holds. We build it the way one learns to
travel: first something that moves at all, then something faster, each
stage usable on its own.

```
  🛼 Skate ───── 🛹 Skateboard ───── 🚲 Bicycle ───── 🏍️ Motorcycle ───── 🚗 Car ───── 🏎️ Formula One
   done            done               done           ◀ we are here         GA         beyond GA
```

Status on 2026-12-26. "Done" refers to the `duckdb-beta` branch, where work
is integrated after its tests; since 2026-12-21 the main line `9.7-duckdb`
is aligned with it (the proof of concept stays as the tag `duckdb-poc`).
Each line below names the worklog (DWL) that holds the details, in
`project_duckdb/`.

## 🛼 Skate: it moves (done, November 2026)

DuckDB runs inside MySQL, and a table can have a copy in it.

- DuckDB built inside the server, from the official sources (DWL#1)
- The plugin: settings, storage, safe start and stop (DWL#2)
- `SECONDARY_LOAD`: copy a table into DuckDB, and unload it (DWL#3)

## 🛹 Skateboard: it carries you (done, tag `duckdb-poc`, 29 November 2026)

The copy follows InnoDB by itself, keeps the history, and answers
reports: the proof of concept.

- Every change made in InnoDB applied to the copy, in order, through the
  binary log (DWL#4)
- History: a purge in InnoDB archives the rows in DuckDB instead of
  deleting them (DWL#5)
- Reports sent to DuckDB automatically, joins included; same results as
  InnoDB, or InnoDB answers (DWL#6)
- `FULL` scope: queries over live and archived rows together, protected
  by a privilege (DWL#7)
- History maintenance: correct or erase archived rows, with undo (DWL#8)
- TPC-H: all 22 queries in DuckDB with identical results

## 🚲 Bicycle: it takes you somewhere real (done, 21 December 2026)

Real-world SQL, real workloads, and the confidence that nothing is lost.

- Done: wide SQL coverage (DWL#9): window functions, `_ci` collations
  and LIKE, time zones with daylight saving, ROLLUP / CUBE / GROUPING
  SETS, GROUP_CONCAT, intervals and date parsing as MySQL does them
- Done: Percona Server 9.7.4 as the base
- Done: an HTAP benchmark (windmills_htap: writers, live readers and 25
  reports over 20 years of history), all reports identical to InnoDB
- Done: crash safety proven: kill tests at every step, a consistency
  check (`duckdb_check_copy`), a crash loop users can run themselves
  (DWL#10)
- Done: apply throughput (DWL#11): reading without copies, reading
  beside committing, batches that grow with the backlog, refreshes after
  DDL beside the applier and in place, lag per table
- Done: a lighter build: DuckLake and CRoaring removed (2026-12-17);
  Parquet stays through DuckDB's own extension, and lakes of the first
  versions migrate through the tag `duckdb-ducklake-migration`
- Done: a reference manual in the style of the MySQL manual, with the
  architecture explained piece by piece:
  https://tusamarco.github.io/percona-server-duckdb-se/
- Done: a fair comparison with the other DuckDB projects for MySQL and
  MariaDB (DBTrail, AliSQL, MariaDB's engine), in the manual; what we
  learned from it became actions in the worklogs below

## 🏍️ Motorcycle: fast and safe in traffic (in progress, Beta complete)

Ready for production trials: governed, measured, backed up.

- Done: resource governance: memory, threads, concurrent queries under
  control, short queries not stuck behind heavy ones, CPUs counted as a
  container sees them (DWL#12, 2026-12-21)
- Storage space: the repository file managed over time, live and
  archived rows apart (DWL#13)
- Done: backup, restore and provisioning (DWL#14, 2026-12-26): online
  backup with XtraBackup, CLONE and point-in-time recovery procedures,
  restore of one table's history from a backup, export and import of
  tables in Parquet, CSV or JSON (live rows back through InnoDB, archived
  rows into the history copies), a new server provisioned from an export.
  Still to come: a replica started from an export by GTID, and the
  mydumper and XtraBackup integrations with their maintainers
- Runs on upstream MySQL 9.7 too, not only Percona Server (DWL#16)
- Faster selective access: data clustered for the common filters
  (DWL#24)

## 🚗 Car: for everyone, every day (planned, GA)

Complete, secure, packaged, documented.

- History retention complete (DWL#17)
- More tables and types (DWL#18)
- Encryption and a privilege review (DWL#19)
- Full observability: status, metrics, dashboards (DWL#20)
- Continuous integration and quality gates: CI on every supported
  server, a randomized copy checker, replication crash tests, a benchmark
  others can repeat (DWL#15)
- Packages (DWL#21), upgrade policy (DWL#22), operations guide (DWL#23)
- The rest of the SQL: casts from strings, comparisons of mixed types,
  more functions, JSON and recursive queries (DWL#9, GA items)

## 🏎️ Formula One: beyond GA (ideas)

Where the engine can race.

- Vector search in the copy: similarity search with filters and over
  history, portable to Oracle MySQL (DWL#25, proposal)
- Optimizations parked until a measurement asks for them (DWL#26):
  parallel apply for the heaviest write loads (reading is no longer the
  limit; to reconsider if commits get cheaper), indexes in DuckDB for
  needles in very long history, a memory gate for heavy queries
- MySQL 8.4 LTS (DWL#16, if chosen)
