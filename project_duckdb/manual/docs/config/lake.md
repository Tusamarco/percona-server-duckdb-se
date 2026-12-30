# The lake on disk

This page describes where DUCKDB_SE keeps its data (the lake), what the lake
directory contains, where DuckDB spills temporary data, which locations
are refused or warned about, and how to move and back up the lake.

## The lake directory

The lake directory is set by
[`duckdb_data_path`](../reference/variables.md#duckdb_data_path), a
read-only variable (set it in `my.cnf`):

- Empty (the default): `<datadir>/duckdb_data`.
- A relative path is resolved against the datadir.

The directory is created at startup if it is missing, with mode 0750
(owner all, group read and execute), and so is the repository file. The
status variable
[`duckdb_lake_path`](../reference/status.md#duckdb_lake_path) shows the
directory in use.

It holds:

| File or directory | Content |
|---|---|
| `repository.duckdb` | A native DuckDB database file with every copy, their hidden columns, and the plugin's own schema `__mysql` (registry of copies, applied position). Attached inside the plugin as `lake`. |
| `repository.duckdb.wal` | DuckDB's write-ahead log. It grows up to about [`duckdb_checkpoint_threshold`](../reference/variables.md#duckdb_checkpoint_threshold) and is emptied at each checkpoint (see [Resources](resources.md#checkpoints)). |
| `tmp/` | DuckDB's temporary data (spills), unless `duckdb_tmp_path` is set. |
| `repository.duckdb.compact`, `.old`, `.failed` | Only during [`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake): the new file, then the file it replaces. A leftover after a crash is handled at the next start; `.failed` is kept when a compacted file did not open. |

How copies are stored in the file (names, hidden columns, values) is
described in [Storage](../architecture/storage.md).

The file grows when the copies grow and never shrinks by itself: space freed
by deletes, unloads and rebuilds is reused inside it
([`duckdb_lake_free_bytes`](../reference/status.md#duckdb_lake_free_bytes)).
[`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake)
gives it back to the file system;
[`duckdb_rewrite_copy`](../reference/functions.md#duckdb_rewrite_copy)
puts one copy back in load order.

## Temporary data (spills)

DuckDB writes temporary data to disk when large joins, aggregations and
sorts do not fit in
[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit).
The directory is set by
[`duckdb_tmp_path`](../reference/variables.md#duckdb_tmp_path), also
read-only:

- Empty (the default): `<duckdb_data_path>/tmp`.
- A relative path is resolved against the datadir.

A directory on another disk than the repository's keeps spills from
slowing the repository's reads.

Spill files left by a crash or a killed server (`duckdb_temp_*`) are
removed at startup; only DuckDB's own temporary files are removed. The
error log says how many and how large:

```text
DuckDB repository: removed N leftover spill file(s) in ... (M MB)
```

The status variable
[`duckdb_temp_spill_bytes`](../reference/status.md#duckdb_temp_spill_bytes)
shows the data spilled now.

## Location checks

At startup the plugin checks both directories. It refuses only clear
mistakes; everything else gives a warning in the error log.

The plugin refuses to start when:

- the path contains a single quote;
- `duckdb_data_path` is the datadir itself;
- `duckdb_data_path` is inside a directory of the datadir (a schema or
  engine directory);
- `duckdb_data_path` is a directory directly in the datadir that already
  exists, is not empty and is not a DuckDB repository (it may be a database
  directory);
- `duckdb_tmp_path` is the datadir or inside a directory of the datadir
  (other than inside the lake directory);
- a directory is world-writable.

It writes a warning when:

- a directory is world-readable;
- a directory is group-writable;
- a directory is not owned by the user mysqld runs as;
- [`secure_file_priv`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_secure_file_priv)
  is empty, or the lake directory is inside it: users with the `FILE`
  privilege can then read and write the repository files.

## Move the lake

The lake file stores no path. After moving or restoring the lake directory
to another place, set `duckdb_data_path` to the new place and start the
server: the lake opens as it is.

When moving a whole instance, remember that the binary log index files
(`*.index`) list absolute paths too: fix `my.cnf` and the `*.index` files.

## Back up the lake

The lake is one file plus its WAL. Copy `repository.duckdb` and
`repository.duckdb.wal` (if present) in one of two ways:

- With mysqld stopped.
- With the plugin disabled, while mysqld runs:

    ```sql
    SET GLOBAL duckdb_enable = OFF;  -- closes the lake; DuckDB writes its WAL into the file
    -- copy repository.duckdb (and repository.duckdb.wal, if present)
    SET GLOBAL duckdb_enable = ON;   -- the applier resumes from the applied position
    ```

    Meanwhile queries run on InnoDB, and queries in FULL history scope
    fail.

The applied position is stored inside the file, in the same DuckDB
transaction as the data, so a copy of the file and its position always
match. After a restore, the applier resumes from that position; the binary
logs from that position on must still exist (see
[`binlog_expire_logs_seconds`](server.md#required-server-settings)). This
holds on the same server only: restored next to an InnoDB backup of
another point, the applier refuses to start (see
[Backup and restore](../operations/backup.md#file-copy)).

!!! warning "History tables"
    For tables with `retain_history`, the lake holds the only copy of the
    archived rows: they are no longer in InnoDB. Include the lake in every
    backup of a server with history tables
    ([Backup and restore](../operations/backup.md)).

To export the copies to Parquet, CSV or JSON while mysqld runs, see
[Import and export](../operations/import-export.md); to read the file with
DuckDB itself while mysqld is stopped, see
[Troubleshooting](../operations/troubleshooting.md#reading-the-lake).
