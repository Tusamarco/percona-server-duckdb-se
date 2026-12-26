# DUCKDB_SE Reference Manual

DUCKDB_SE is a secondary engine for Percona Server for MySQL that embeds
[DuckDB](https://duckdb.org/) inside `mysqld`. InnoDB stays the primary
engine and receives every write; tables declared with
`SECONDARY_ENGINE = duckdb` get a columnar copy in DuckDB, kept current from
the binary log, and analytical queries run there. Tables with history
retention keep in DuckDB the rows that InnoDB has purged.

The whole feature is a plugin: no change to the server's core code and no
fork of DuckDB.

!!! note "Status"
    Beta, on Percona Server for MySQL 9.7 with DuckDB v2.0.1. The source is
    on GitHub: [Tusamarco/percona-server-duckdb-se](https://github.com/Tusamarco/percona-server-duckdb-se),
    branch `duckdb-beta`.

## Where to start

| To | Read |
|---|---|
| Understand what it does and when it helps | [Introduction](introduction.md) |
| Try it step by step on a test server | [Tutorial](tutorial.md) |
| Build it and configure a server | [Building](install/building.md), [Server configuration](config/server.md) |
| Use it: copies, queries, history | [Using DUCKDB_SE](using/tables.md) |
| Learn how each part works | [Architecture](architecture/index.md) |
| Look up a variable, a status variable, a function | [Reference](reference/variables.md) |
| Watch it and solve problems | [Monitoring](operations/monitoring.md), [Troubleshooting](operations/troubleshooting.md) |
| Back up, restore, import and export | [Backup and restore](operations/backup.md), [Import and export](operations/import-export.md) |

## The idea in one picture

```mermaid
flowchart LR
    C[Client] -->|INSERT / UPDATE / DELETE| I[(InnoDB)]
    I --> B[Binary log]
    B -->|binlog applier| D[(DuckDB copy<br/>repository.duckdb)]
    C -->|analytical SELECT| O{Optimizer}
    O -->|cheap or not supported| I
    O -->|offloaded| D
```

## Conventions

System variables link to their entry in [System variables](reference/variables.md),
status variables to [Status variables](reference/status.md). Settings of
the server itself link to the
[MySQL 9.7 Reference Manual](https://dev.mysql.com/doc/refman/9.7/en/),
DuckDB settings to the [DuckDB documentation](https://duckdb.org/docs/stable/configuration/overview.html).
