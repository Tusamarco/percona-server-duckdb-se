# Upgrading

This page describes what to know when moving to a new version of the
DUCKDB_SE plugin: the format of the lake file, the one-time upgrade path
from a lake stored as DuckLake, and the upgrade notes of earlier versions.

## The lake format

All copies live in one native DuckDB database file, `repository.duckdb`,
with its write-ahead log `repository.duckdb.wal`, in the lake directory
(`duckdb_data_path`, by default `<datadir>/duckdb_data`; see
[The lake on disk](../config/lake.md)). The file uses DuckDB's own storage
format, so it is tied to the DuckDB version the plugin is built with. This
version embeds DuckDB v2.0.1, pinned as the `extra/duckdb/duckdb` submodule.

The plugin keeps its own tables (registry of copies, applied position) in
the schema `__mysql` of the same file.

!!! warning "Open the lake only with a matching DuckDB version"
    Other DuckDB clients (the DuckDB CLI, the Python package) can read the
    lake while mysqld is stopped only if their DuckDB version matches the
    plugin's. A different version may refuse the file or, worse, upgrade
    it. Always attach the file
    with `READ_ONLY`. See
    [Troubleshooting](../operations/troubleshooting.md) for reading the lake
    while MySQL is down.

### Upgrading the plugin

There is no general upgrade procedure yet: the plugin's schema `__mysql`
carries no version stamp, and DuckDB storage format changes between
DuckDB releases are not migrated automatically. An upgrade policy (version
stamp, migrations at open, DuckDB format changes, downgrades) is planned
for the GA release. Until then, before replacing `ha_duckdb.so` with a
build that embeds another DuckDB version, back up the lake (see
[Back up the lake](../config/lake.md#back-up-the-lake)).

## Upgrade from a DuckLake lake

Versions before 2026-11-25 stored the lake as DuckLake: a catalog file
`catalog.ducklake` and Parquet files under `data/`. This version cannot
read such a lake: the DuckLake library is no longer part of the build.

At startup, when `repository.duckdb` does not exist and `catalog.ducklake`
does, the plugin refuses to start and leaves the old files as they are. The
error log says:

```text
... is a DuckLake lake of a version before 2026-11-25, which this version
cannot read: start once with a version up to the tag duckdb-ducklake-migration ...
```

To upgrade:

1. Build the tag `duckdb-ducklake-migration` (see [Building](building.md))
   and start it once on the lake. It copies the lake into
   `repository.duckdb.migrating`, compares every table's row count, then
   renames the file to `repository.duckdb` and the old catalog to
   `catalog.ducklake.migrated`. The error log shows
   `DuckDB repository migrated from DuckLake to ...: N tables, M rows checked`.
   A lake that was moved or restored elsewhere needs
   `duckdb_lake_relocate = ON` on that version (its default there).
2. Stop that server and start this version on the same `duckdb_data_path`.
3. After a check, delete `catalog.ducklake.migrated` (and its `.wal`) and
   the old `data/` directory.

!!! warning "`duckdb_lake_relocate` no longer exists"
    The variable `duckdb_lake_relocate` was removed with the migration. A
    `my.cnf` that still sets it must use the `loose-` prefix
    (`loose-duckdb_lake_relocate`), or the server does not start.

### Other cases handled at startup

- A repository named `lake.duckdb` (its name on 2026-11-25) and its WAL
  are renamed to `repository.duckdb` and `repository.duckdb.wal`; the error
  log says `DuckDB repository: ... renamed to ...`.
- If both `repository.duckdb` and `catalog.ducklake` are missing but
  `data/` contains files, the DuckLake catalog was lost: the plugin refuses
  to open the lake until the catalog is restored. A new empty lake would
  hide the only copy of archived rows.

## Upgrade notes of earlier versions

### CHAR values stored with trailing spaces (2026-11-26)

Since 2026-11-26 CHAR columns are compared without `rtrim()`, which needs
CHAR values stored without trailing spaces. A table loaded by an earlier
version from a session whose `sql_mode` contained `PAD_CHAR_TO_FULL_LENGTH`
may hold padded CHAR values. Reload it:

```sql
ALTER TABLE t SECONDARY_UNLOAD;
ALTER TABLE t SECONDARY_LOAD;
```

For a history table, `SECONDARY_LOAD` again resyncs the live rows. Archived
rows loaded that way keep their padding, and an equality on such a CHAR
value then misses them.

### History copies without a recorded primary key

History copies loaded by versions that did not yet record the primary key
of the copy have no recorded primary key until their first change after
the upgrade. Until then a takeover of the copy (reattach, resync,
`adopt_history_from`) is refused with
`primary key: unknown for the history copy`. See
[Detach and reattach](../using/detach-reattach.md).
