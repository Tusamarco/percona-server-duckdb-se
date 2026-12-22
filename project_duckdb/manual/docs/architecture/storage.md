# Storage

This page describes where and how DUCKDB_SE stores its data: the
repository file and its WAL, checkpoints, the spill directory, the startup
sequence with its location and permission checks, the plugin's internal
tables, the former DuckLake format, and what a backup must include.
[The lake on disk](../config/lake.md) covers the related configuration
tasks.

## Layout

One DuckDB instance runs inside `mysqld`, in memory. It attaches one native
DuckDB database file, `repository.duckdb`, under the name `lake`:

```text
<duckdb_data_path>/                 default <datadir>/duckdb_data, mode 0750
  repository.duckdb                 every copy, the registry, the applied position
  repository.duckdb.wal             DuckDB's write-ahead log (when not empty)
  tmp/                              spills of large joins, aggregations and sorts
                                    (duckdb_tmp_path puts them elsewhere)
```

Inside the file:

```text
lake.<mysql_schema>.<table>         one table per loaded MySQL table
lake.__mysql.tables                 the registry of copies
lake.__mysql.applied_position       the binary log position applied, with its GTID
lake.__mysql.backup_cut             in a backup copy only: its cut and replay state
lake.__mysql.history_requests       the history maintenance requests
lake.__mysql.undo_<id>              undo data of a history update request
```

- Each MySQL database maps to a DuckDB schema with the same name, each
  table to a DuckDB table with the same name.
- A copy has the table's columns plus hidden columns where needed:
  `__archived_at` (TIMESTAMP) on history tables, NULL for live rows;
  `__w_<column>` (BLOB), MySQL's sort weight of a string column whose
  collation DuckDB cannot compare ([Collations and MySQL
  functions](collations.md)); `__n_<column>`, the index of an ENUM or the
  bitmask of a SET.
- `mysqld` is the only process that writes the file, so DuckDB's
  single-writer limit does not matter.
- The file stores no path: a repository directory that was moved or
  restored opens as it is, once
  [`duckdb_data_path`](../reference/variables.md#duckdb_data_path) points to
  it.

The status variable
[`duckdb_lake_path`](../reference/status.md#duckdb_lake_path) shows the
resolved directory while the repository is open.

## Internal tables

| Table | Content |
|---|---|
| `lake.__mysql.tables` | One row per copy: database and table name, `retain_history`, state (for example `loaded`, `stale`, `refreshing`, `diverged`), the GTID set and binary log position at load, the primary key columns, the columns with a weight column, the column definitions at load, the history undo window, and the data of a pending refresh. The plugin keeps an in-memory cache of it, read when the repository opens. |
| `lake.__mysql.applied_position` | One row: the binary log file and position, the GTID of the last applied transaction, and the time of the commit. The applier writes it in the same DuckDB transaction as each batch's data. |
| `lake.__mysql.backup_cut` | Empty, except in the copy written by [`duckdb_backup_begin`](../reference/functions.md#duckdb_backup_begin): one row with the applied position and the GTID set of the copy, its time, and the replay state (`cut`, or `replaying` with the replay's end and the file where the applier goes on). In a restored copy it makes the applier replay the backup's binary log segment; the applier removes it when the replay is done ([Backup and restore](../operations/backup.md#restore-rule)). |
| `lake.__mysql.history_requests` | The log of history maintenance requests ([History requests](history-requests.md)), shown by `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`. |
| `lake.__mysql.undo_<id>` | The old values of an undoable history update request, until its undo window ends. |

`INFORMATION_SCHEMA.DUCKDB_TABLES` shows the registry with the live state of
each copy ([INFORMATION_SCHEMA tables](../reference/information-schema.md)).

When the repository opens, the plugin creates the schema `__mysql` and its
tables if they are missing, and adds columns introduced by later versions.
It also drops tables left by a load or refresh interrupted by a crash
(names ending in `__duckdb_build` or `__duckdb_refresh`): the registry never
refers to them.

## WAL and checkpoints

DuckDB writes each commit to its write-ahead log, `repository.duckdb.wal`.
A checkpoint writes the changed data into `repository.duckdb` and empties
the WAL. DuckDB checkpoints inside the commit that finds the WAL larger than
its `checkpoint_threshold` setting; in DUCKDB_SE that commit is usually a
batch of the binlog applier.

[`duckdb_checkpoint_threshold`](../reference/variables.md#duckdb_checkpoint_threshold)
sets that threshold. The default is 256 MiB, where DuckDB's own default is
16 MiB. A checkpoint costs seconds almost whatever the WAL size, so with
16 MiB the applier paid one every few seconds inside its commits; at
256 MiB the commit time per applied transaction nearly halved in our
measurements. The cost of a larger value:

- a larger WAL on disk;
- more DuckDB memory held by changes not yet checkpointed;
- a longer WAL replay when the repository opens after a crash (with
  256 MiB, a few seconds: replay was measured at about 60 MB/s).

The variable is dynamic, from 1 MiB to 64 GiB, and applied to DuckDB at
once. The status variable
[`duckdb_wal_bytes`](../reference/status.md#duckdb_wal_bytes) shows the
current WAL size. [Resources](../config/resources.md) explains how to
choose the value.

DuckDB reuses the space of deleted rows at checkpoints; the file does not
shrink by itself.

## Spills: tmp/ and duckdb_tmp_path

When a query needs more memory than
[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit)
allows, DuckDB writes intermediate data (hash tables, sort runs) to its
temporary directory. The plugin sets DuckDB's `temp_directory` to
`<duckdb_data_path>/tmp`, or to
[`duckdb_tmp_path`](../reference/variables.md#duckdb_tmp_path) when it is
set. A path on another disk than the repository's keeps spills from slowing
the reads of the copies.

At startup the plugin removes DuckDB's leftover spill files
(`duckdb_temp_*`) from that directory, for example after a crash, and logs
how many and how large. Other files there are left alone. The status
variable [`duckdb_temp_spill_bytes`](../reference/status.md#duckdb_temp_spill_bytes)
shows the current spill size.

## Startup sequence

The repository opens at plugin initialization when `duckdb_enable = ON`, and
when `duckdb_enable` is set to `ON` at run time:

1. **Resolve the path.** `duckdb_data_path`, or `<datadir>/duckdb_data`
   when it is empty; a relative value is resolved against the datadir; the
   result is canonicalized, so the checks apply to the real location.
2. **Location checks** (below).
3. **Rename an old file name.** A repository named `lake.duckdb` (its name
   in an early version) is renamed to `repository.duckdb`, with its WAL.
4. **Refuse a former DuckLake lake.** If `repository.duckdb` is missing and
   `catalog.ducklake` exists, the start is refused (see
   [DuckLake](#the-former-ducklake-format)).
5. **Resolve and check the spill directory** (`duckdb_tmp_path`, or
   `tmp/`): it must not be the datadir or inside a schema directory.
6. **Create what is missing**: the repository directory and the spill
   directory, with mode 0750.
7. **Permission checks** on the repository directory, and on the spill
   directory when it is elsewhere.
8. **Remove leftover spill files.**
9. **Refuse lost DuckLake data.** If `repository.duckdb` is missing and a
   `data/` directory with files exists, the start is refused: creating an
   empty repository would hide the only copy of archived rows.
10. **Start the executor pool** ([Executor pool and sessions](executor.md)).
11. **Open DuckDB** on an executor thread: register the static extensions,
    create the in-memory instance with `memory_limit`, `threads` and
    `checkpoint_threshold` from the `duckdb_*` variables and automatic
    extension loading and installing turned off; register MySQL's
    functions inside DuckDB; `ATTACH '<path>/repository.duckdb' AS lake`
    (DuckDB creates the file if it does not exist, and replays its WAL);
    set `temp_directory`; create or upgrade the internal tables.
12. **Harden DuckDB.** `allowed_directories` is set to the repository
    directory (and the spill directory when it is elsewhere), then
    `enable_external_access = false`: from then on DuckDB SQL cannot read or
    write files outside those directories and cannot reach the network.
13. **Load the registry** cache, the history request marks, and drop
    leftover build tables.
14. Log `DuckDB repository: file=..., created=yes|no, executor threads=N`.
15. **Start the binlog reader**, which resumes from the applied position
    ([Binlog applier](applier.md)).

If any step fails, everything opened so far is closed again; at plugin
initialization the plugin is then not loaded, at run time the `SET` fails.

A table that the data dictionary marks as loaded but that has no usable
copy in the registry (missing, stale, or waiting for a refresh) is treated
as not loaded: its queries run on InnoDB.

See the DuckDB documentation for the
[settings](https://duckdb.org/docs/stable/configuration/overview.html)
named above.

### Location and permission checks

The checks refuse only clear mistakes and warn otherwise.

| Condition | Action |
|---|---|
| The path contains a single quote | Refuse |
| The path is the datadir itself | Refuse |
| The path is inside a directory of the datadir (a schema or engine directory) | Refuse |
| The path is a directory directly in the datadir, not empty, and holds no repository | Refuse (it may be a database directory) |
| The directory is world-writable | Refuse |
| The directory is world-readable | Warning |
| The directory is group-writable | Warning |
| The directory is not owned by the user `mysqld` runs as | Warning |
| `secure_file_priv` is empty | Warning: users with the `FILE` privilege can read and write the repository files |
| The directory is inside the `secure_file_priv` directory | Warning, for the same reason |

With the default location, the name `duckdb_data` is taken in the datadir:
a MySQL database with that name cannot be created.

## The former DuckLake format

Versions before 2026-11-25 stored the copies as a DuckLake lake: a
`catalog.ducklake` catalog and Parquet files under `data/`. Native DuckDB
storage replaced it because DuckLake scans measured two to three times
slower and its own features (snapshots, open Parquet files) were not used.
The DuckLake library is no longer part of the build.

A repository directory that still holds a DuckLake lake (`catalog.ducklake`
and no `repository.duckdb`) refuses to start, names the upgrade path and
leaves the files untouched: start once with a version up to the tag
`duckdb-ducklake-migration`, which migrates the lake to
`repository.duckdb`, then start this version. [Upgrading](../install/upgrading.md)
gives the steps.

## Backups

For tables without history the copy can always be rebuilt from InnoDB with
`SECONDARY_LOAD`. For history tables the repository holds the only copy of
the archived rows: it must be backed up like primary data.

A backup must include `repository.duckdb`, and `repository.duckdb.wal` if
it exists. The applied position is inside the file, so the copies and their
position always match. The spill directory holds nothing to back up.

A restored server starts with InnoDB at the backup's point and a new binary
log, so the copy must reach exactly that point.
[`duckdb_backup_begin`](../reference/functions.md#duckdb_backup_begin)
copies the checkpointed file with a cut marker (its applied position and
GTID set) in `lake.__mysql.backup_cut`;
[`duckdb_backup_end`](../reference/functions.md#duckdb_backup_end), after
the InnoDB backup, copies the binary log written meanwhile. At the first
start after a restore the applier replays that binary log segment up to
InnoDB's point, then goes on at the binary log file of the restored server
that begins there. The procedures, with XtraBackup or a plain file copy,
are in [Backup and restore](../operations/backup.md).
