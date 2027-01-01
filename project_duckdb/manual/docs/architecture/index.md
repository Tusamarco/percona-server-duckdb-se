# Architecture overview

This chapter describes how DUCKDB_SE is built: which parts it has, how a
write reaches the DuckDB copy, how a query reaches DuckDB and comes back,
and why it is built this way. This page gives the big picture and links to
one page per component.

## The big picture

DUCKDB_SE embeds DuckDB inside `mysqld` as a MySQL secondary engine: the
server framework behind `SECONDARY_ENGINE`, `SECONDARY_LOAD` and
`use_secondary_engine`.

- **InnoDB stays the primary engine.** Every write goes to InnoDB first.
  InnoDB holds the live rows and remains the reference for every table.
- **DuckDB holds a columnar copy** of each table declared with
  `SECONDARY_ENGINE = duckdb` and loaded with `ALTER TABLE ... SECONDARY_LOAD`.
  All copies live in one native DuckDB database file, `repository.duckdb`,
  attached inside DuckDB as `lake`. One DuckDB instance runs in the
  `mysqld` process, in memory, with that file attached.
- **The copies follow the binary log.** A binlog reader inside the plugin
  reads every committed transaction and applies the changes to the copies in
  batches. No replica and no replication channel are needed.
- **Eligible queries run in DuckDB.** The optimizer offers expensive
  queries to the secondary engine; the plugin translates the resolved query
  into DuckDB SQL, DuckDB runs the whole query, and the rows go back to the
  client through MySQL's own result path.
- **History tables keep what InnoDB purges.** For a table with
  `SECONDARY_ENGINE_ATTRIBUTE '{"retain_history": true}'`, deletes made by a
  purge job become archive marks in DuckDB: InnoDB stays small, DuckDB keeps
  the full history, and `duckdb_history_scope` chooses which rows a query
  sees.

Everything is a plugin. The server source code is not changed.

## The library and its plugins

One shared library, `ha_duckdb.so`, loaded with `plugin-load-add`, declares
four plugins:

| Plugin | Type | Role |
|---|---|---|
| `duckdb` | Storage engine (secondary engine) | Load and unload, the binlog applier, query offload, system and status variables |
| `duckdb_guard` | Audit | Keeps queries that read history tables under `duckdb_history_scope = FULL` in DuckDB; refuses writes the binary log would not carry in full; makes the statement after a DDL wait for the copy refresh |
| `DUCKDB_TABLES` | INFORMATION_SCHEMA | `INFORMATION_SCHEMA.DUCKDB_TABLES`: one row per copy in the repository |
| `DUCKDB_HISTORY_REQUESTS` | INFORMATION_SCHEMA | `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`: the history maintenance requests applied on this server |

The `duckdb` plugin also registers loadable functions while it is loaded:
history maintenance (`duckdb_history_delete`, `_update`, `_count`,
`_undo`, `_undo_purge`, `_redact`, `_restore`, `_import`), copy checks and
maintenance (`duckdb_check_copy`, `duckdb_rewrite_copy`,
`duckdb_compact_lake`), backup (`duckdb_backup_begin`, `_end`) and files
(`duckdb_export`, `duckdb_import`); see [Functions](../reference/functions.md). [Plugin structure](plugin.md)
gives the details.

## Components

```mermaid
flowchart TB
    client([Client session])
    subgraph mysqld
        guard[duckdb_guard<br/>audit plugin]
        opt[MySQL optimizer]
        innodb[(InnoDB<br/>live rows)]
        binlog[(Binary log)]
        subgraph plugin [duckdb plugin]
            hooks[Offload hooks<br/>SQL translation]
            reader[Binlog reader thread]
            committer[Committer thread]
            worker[Refresh worker]
            pool[Executor pool<br/>every DuckDB call]
        end
        duck[DuckDB instance<br/>in memory]
    end
    file[(repository.duckdb + WAL<br/>tmp/ spills)]

    client --> guard --> opt
    opt -->|not offloaded| innodb
    opt -->|offloaded| hooks
    innodb -->|commit| binlog
    binlog -->|after_commit notification| reader
    reader -->|batch| committer
    reader -->|DDL rebuild| worker
    hooks --> pool
    committer --> pool
    worker --> pool
    pool --> duck
    duck -->|ATTACH AS lake| file
```

## The two paths

### A write

1. The client writes to an InnoDB table that has a DuckDB copy. The
   `duckdb_guard` plugin refuses the write if the binary log would not carry
   it in full (for example `sql_log_bin = 0` or `binlog_format` not `ROW`).
2. The transaction commits: the binary log is written, then InnoDB commits.
3. The plugin's transaction observer (`Trans_observer::after_commit`) runs
   after the InnoDB commit, in binary log order, and wakes the binlog
   reader with the new end position.
4. The binlog reader reads the binary log files with the server's own
   reader, decodes the row events of loaded tables, and collapses the
   changes per primary key into a batch. A delete in a transaction tagged
   `duckdb_avoid_purge` on a history table becomes an archive mark.
5. The committer thread applies the batch in one DuckDB transaction,
   together with the new applied position, through the executor pool.

[Binlog applier](applier.md) describes this path; [DDL refresh](ddl-refresh.md)
describes what happens when the binary log carries a DDL on a loaded table.

### A query

1. The optimizer plans the query for InnoDB. If the cost is above
   `secondary_engine_cost_threshold`, or the plan scans a large loaded table
   (`duckdb_offload_min_rows`), the plugin's secondary engine hooks are
   called.
2. The plugin translates the resolved query block into DuckDB SQL, or
   refuses it with a reason.
3. DuckDB prepares the SQL and starts it on an executor thread; the first
   chunk of rows is fetched during optimization, so an error there can
   still send the query to InnoDB.
4. The plugin's executor function (`JOIN::override_executor_func`, with the
   `USE_EXTERNAL_EXECUTOR` engine flag) replaces MySQL's executor: it
   fetches the remaining chunks and sends each row to the client, typed like
   the result metadata.

[Query offload](offload.md) describes this path; [Collations and MySQL
functions](collations.md) explains how string semantics stay identical to
InnoDB's.

## Components and pages

| Component | What it does | Page |
|---|---|---|
| Plugin skeleton | Library, plugins, init and deinit, services used, rules | [Plugin structure](plugin.md) |
| Repository | `repository.duckdb`, WAL, checkpoints, spills, internal tables, startup checks | [Storage](storage.md) |
| Executor pool and internal sessions | The threads that run every DuckDB call; server sessions used by the plugin | [Executor pool and sessions](executor.md) |
| Binlog applier | Reader, committer, batches, applied position, purge marks | [Binlog applier](applier.md) |
| DDL refresh | Renames, changes in place, rebuilds on the refresh worker | [DDL refresh](ddl-refresh.md) |
| Query offload | Hooks, SQL generation, streaming of results | [Query offload](offload.md) |
| Collations and MySQL functions | Weight columns, MySQL's own string code inside DuckDB | [Collations and MySQL functions](collations.md) |
| FULL scope guard | The `duckdb_guard` audit plugin | [FULL scope guard](guard.md) |
| Resource governance | Memory, threads, query slots and lanes, out of memory handling | [Resource governance](resources.md) |
| History requests | Changing or deleting archived rows, undo | [History requests](history-requests.md) |
| Observability | Status variables, INFORMATION_SCHEMA, stages, logs | [Observability](observability.md) |

## Key design decisions

| Decision | Reason |
|---|---|
| A secondary engine, not a storage engine | A storage engine passes rows one at a time through the handler API and loses DuckDB's vectorized execution; it also needs its own binary log commit path and full data dictionary integration. Only the secondary engine model supports the split of live rows in InnoDB and full history in DuckDB. |
| No changes to the server code | The whole feature ships as one plugin library and follows upstream Percona Server releases by merge. This rules out handler-level DML hooks. |
| A binlog reader, not commit hooks | Without core changes there is no row-level hook on InnoDB writes. The binary log already carries every committed row change, in commit order; the plugin is woken by `after_commit` and reads it with the server's own event library. |
| One committer and batches | A DuckDB commit is expensive (WAL writes and checkpoints), so many small parallel commits would be slower. Many source transactions go into one DuckDB transaction, written through the DuckDB Appender, while the reader prepares the next batch. |
| Applied position in the same DuckDB transaction | Each batch writes its binary log position and GTID to `lake.__mysql.applied_position` in the transaction that writes its data. After a crash the applier resumes from there: nothing is applied twice or lost. |
| Purge deletes become archive marks | A delete in a transaction whose GTID carries the fixed tag `duckdb_avoid_purge` sets `__archived_at` in DuckDB instead of deleting. The tag is in the binary log, replicates, and needs the `TRANSACTION_GTID_TAG` privilege. Other deletes still delete. |
| Query scope LIVE or FULL | `duckdb_history_scope` (global, session, `SET_VAR` hint) decides whether a history table name means live rows (results equal InnoDB's, fallback to InnoDB is safe) or live and archived rows (DuckDB only, never a fallback). |
| DDL never blocks replication | DDL on a table with a copy is always accepted, locally and from a source. The applier renames the copy, changes it in place, or rebuilds it from InnoDB; history copies keep their archived rows. |

The rule behind all of them: never return a silently different answer.
When a query cannot be answered exactly in DuckDB, it runs on InnoDB in
LIVE scope, or fails with a clear error in FULL scope.
