# Logical backup of DuckDB history tables with mydumper / myloader

Proposal for discussion with the mydumper maintainers (DWL#14 step 14h,
2026-12-23, draft). Authors: Marco Tusa and Clio Annali, an Anthropic
Claude model.

Copyright (c) 2026-present, Marco Tusa.

> **Note (2026-12-26).** Since this draft the plugin has the two
> functions the load side needs (DWL#14 14g, merged 2026-12-26):
> `duckdb_export('{"dir", "tables", "format", "scope"}')` writes a batch
> of files (Parquet, CSV or JSON, scope LIVE or FULL) with a
> `manifest.json`, at one applied position, under `duckdb_files_path`;
> `duckdb_history_import('{"dir", "tables", "mode", "archived_from",
> "archived_to", "replicate"}')` reads such a batch and puts its archived
> rows into the history copies. A1 (3.3) and the load (3.2) use them as
> they are; the dump calls of 3.1 (`duckdb_dump_prepare`, `_snapshot`,
> `_end`) and A2 are still a proposal. Manual: Import and export,
> <https://tusamarco.github.io/percona-server-duckdb-se/operations/import-export/>.

## 1. Context

DUCKDB_SE is a secondary engine plugin for Percona Server 9.7 that embeds
DuckDB inside mysqld (<https://github.com/Tusamarco/percona-server-duckdb-se>,
manual: <https://tusamarco.github.io/percona-server-duckdb-se/>).

- InnoDB stays the primary engine; every write goes to InnoDB.
- A table declared with `SECONDARY_ENGINE = duckdb` gets a columnar copy
  in DuckDB, kept current by an applier inside the plugin that reads the
  server's binary log. Analytical queries run in DuckDB.
- All copies live in one DuckDB database file, `repository.duckdb`, owned
  by mysqld.
- **History tables** (`SECONDARY_ENGINE_ATTRIBUTE '{"retain_history":
  true}'`): a delete in a transaction tagged `duckdb_avoid_purge` (a GTID
  tag) removes the row from InnoDB, but the copy keeps it, marked with
  the time it was archived (`__archived_at`). InnoDB holds the live rows;
  **the archived rows exist only in DuckDB**.

What this means for a logical backup:

- mydumper dumps InnoDB, so it dumps the live rows of a history table and
  never its archived rows: today a mydumper backup loses the history.
- myloader restores into InnoDB. If archived rows were dumped as ordinary
  rows, myloader would insert them as live rows: wrong data.
- Classic tables (copies without history) need nothing: after the restore
  the copy is rebuilt from InnoDB with `ALTER TABLE ... SECONDARY_LOAD`.

So the archived rows need their own path: **out of DuckDB at dump time,
back into DuckDB at load time**, never through InnoDB.

## 2. The one hard rule: the archived rows at mydumper's point

mydumper's dump is a consistent snapshot of InnoDB at a point X (a binary
log position and GTID set). The archived rows must be those of the same
point X:

- archived rows taken **before** X: rows purged between them and X are
  missing from both InnoDB's dump (already deleted) and the export: lost;
- archived rows taken **after** X: rows purged after X are in the dump as
  live rows and in the export as archived rows: duplicated.

The copy follows InnoDB through the binary log, a few milliseconds
behind. The plugin can place the copy exactly at X if it knows X while
the applier has not passed it, which needs one call from mydumper at the
moment it fixes its snapshot (section 3.1).

## 3. Option A: mydumper and myloader call plugin functions (proposed first)

mydumper and myloader keep talking SQL to mysqld only. The plugin does
every DuckDB access; mydumper gets an option (for example `--duckdb`)
that adds a few calls.

### 3.1 Dump

1. **Before the snapshot**, mydumper calls

    ```sql
    SELECT duckdb_dump_prepare();
    ```

    The applier commits its current batch and pauses. InnoDB writes go
    on; the binary log is held against purge. Returns at once.

2. mydumper fixes its snapshot as it does today and knows X.

    - If writes are blocked at that moment (FTWRL or `LOCK_ALL` mode), X
      is the end of the binary log.
    - If they are not (consistent snapshot without a global lock, Percona
      Server's `Binlog_snapshot_file` / `Binlog_snapshot_position` /
      `Binlog_snapshot_gtid_executed`), mydumper passes X explicitly.

3. **While still at its snapshot**, mydumper calls

    ```sql
    SELECT duckdb_dump_snapshot('<X: GTID set or file:position>');
    ```

    The applier applies exactly up to X (the plugin already does this
    when it restores an online backup), the plugin opens a DuckDB read
    transaction there and keeps it, and the applier resumes. The copy is
    paused only between steps 1 and 3 (seconds); the read transaction
    keeps the archived rows at X for as long as the export needs
    (DuckDB's MVCC), while the applier goes on.

    Refused if the applier is already past X (step 1 was not called, or
    called after the snapshot): the dump then has no consistent history
    and mydumper should fail rather than go on.

4. mydumper dumps InnoDB as usual, LIVE scope (the default: reads of a
   history table return the live rows only, equal to InnoDB).

5. mydumper fetches the archived rows of each history table from the
   snapshot (3.3 says how), and stores them in its dump directory next to
   the table's files, for example `db.orders.duckdb-archived.parquet`, with
   a small manifest: X, the table's column list and types, row count,
   checksum.

6. mydumper calls `SELECT duckdb_dump_end();`: the read transaction ends.

`duckdb_dump_tables()` (or `INFORMATION_SCHEMA.DUCKDB_TABLES`, which
exists) lists the history tables, so mydumper knows which tables need
step 5.

### 3.2 Load

1. myloader restores schemas and InnoDB data as usual. The `CREATE TABLE`
   statements keep `SECONDARY_ENGINE = duckdb` and the
   `SECONDARY_ENGINE_ATTRIBUTE`.
2. For each table with a copy, myloader runs
   `ALTER TABLE db.t SECONDARY_LOAD` after its data is loaded: the copy is
   built from InnoDB (live rows).
3. For each history table, myloader sends its archived rows (3.3) to

    ```sql
    SELECT duckdb_history_import('{"dir": "<batch directory>", "tables": ["db.orders"]}');
    ```

    which adds them to the copy as archived rows, with their
    `__archived_at`. The batch is a directory under `duckdb_files_path`
    with a `manifest.json` and one file per table (as `duckdb_export`
    writes it with scope FULL). Checks, before anything is written: every
    value against its MySQL column (one value MySQL would round,
    truncate, convert or refuse refuses the whole batch, the first 10 rows
    per table in `SHOW WARNINGS`), a primary key and archive time twice in
    a file, and each file's `rows` and `sha256` against the manifest. Rows
    are matched on primary key and `__archived_at`: missing rows are
    added, rows present with the same values left alone, rows that differ
    reported (`"mode": "missing"`, the default) or replaced (`"mode":
    "replace"`); `"archived_from"` / `"archived_to"` limit the archive
    times; `duckdb_history_check_only` only counts; the request can be
    undone within the table's `history_undo_days`. Live rows in the file
    are counted, not imported. Nothing goes through InnoDB. Privileges:
    `DUCKDB_HISTORY_ADMIN` and `FILE`.

Replicas: a local import is not in the binary log; a replica gets the rows
by its own import (myloader run on it too), or the import runs with
`"replicate": true`: each table becomes a request in the binary log, and
every server's applier reads the same batch from its own
`duckdb_files_path` and must find the source's counts (a server without
the file stops its applier until the file is there).

### 3.3 Moving the rows: two ways, to choose with the maintainers

- **A1, server-side files.** `duckdb_dump_snapshot` takes a directory;
  the plugin writes one Parquet file per history table with DuckDB's
  `COPY ... TO` from the snapshot; `duckdb_history_import` reads them.
  Simple and fast, but the files are written on the **database host**
  (inside `secure_file_priv`, privilege `FILE`), while mydumper often runs
  on another host: it would have to fetch them (scp, shared storage).
- **A2, rows through the connection.** A function returns the export in
  chunks, for example

    ```sql
    SELECT duckdb_history_export_chunk('db.orders', <n>);  -- Parquet bytes, or NULL at the end
    ```

    and `duckdb_history_import_chunk('db.orders', <bytes>)` takes them
    back. Works for a remote mydumper with no extra file transfer; chunk
    size bounded by `max_allowed_packet`. mydumper writes the bytes into
    its dump directory unchanged.

We lean to **A2** (mydumper is usually remote), with A1 as the faster
path for a local dump.

### 3.4 What each side builds

| Side | Work |
|---|---|
| Plugin (DUCKDB_SE) | `duckdb_dump_prepare`, `duckdb_dump_snapshot`, `duckdb_dump_end`, the export at the snapshot (A1 builds on `duckdb_export`, A2 is new; `duckdb_history_import` exists since 2026-12-24), their checks, MTR tests; documented manual procedure without mydumper (the same calls by hand around a normal mydumper run) |
| mydumper | `--duckdb`: the calls of 3.1 around its snapshot, fetch and store the archived rows of each history table, record them in its metadata |
| myloader | `--duckdb`: after loading a table with a copy, `SECONDARY_LOAD`; for a history table, send the archived rows to `duckdb_history_import` |

Privileges of the dump user: `DUCKDB_HISTORY_READER` (reads archived
rows) and `BACKUP_ADMIN`; of the load user: `DUCKDB_HISTORY_ADMIN`
(writes history), plus `FILE` for A1.

## 4. Option B: mydumper embeds DuckDB and reads/writes DuckDB files itself

mydumper links the DuckDB library (it has a C API, which fits mydumper's
C code base) and handles DuckDB data directly.

### 4.1 What is not possible: opening the live repository

mysqld keeps `repository.duckdb` open for writing, and DuckDB allows one
writing process per file: **no other process can open it, not even read
only**. Checked with DuckDB 2.0.1 (the version the plugin embeds): a
second process gets `IO Error: Could not set lock on file ...: Conflicting
lock is held`, for read-only and read-write opens alike. mydumper cannot
connect to the live copy, and it would also need to be on the database
host.

### 4.2 What is possible: DuckDB exchange files

The plugin writes, at X, a separate **DuckDB file** holding the archived
rows (one table per history table, plus a metadata table: X, column
definitions, counts, checksums); mydumper opens that file with its own
DuckDB library and does what it wants with it:

- store it as is in the dump directory (it is already compressed and
  columnar), or
- read it and write its own formats (SQL inserts are wrong for archived
  rows, but CSV / Parquet for other tools are fine), or
- run queries on it (filters, a subset of tables or a time range of
  `__archived_at`).

At load time myloader builds the same kind of file (or passes the dumped
one), and the plugin attaches it read-only and imports it
(`duckdb_history_import` reads Parquet, CSV and JSON batches today; a
DuckDB file as the batch format would be new), with the checks of 3.2.

The steps around the snapshot (3.1) do not change: only the plugin can
read the copy at exactly X. The file moves like A1 (server-side) or A2
(bytes through the connection).

### 4.3 Why not the repository file itself (from a backup copy)

A copy of `repository.duckdb` (for example the one `duckdb_backup_begin`
writes for XtraBackup) could be opened by mydumper, but its layout is the
plugin's internal one, not an interface:

- hidden columns: `__w_<column>` (sort keys for collations), `__n_<column>`
  (ENUM and SET indexes), `__archived_at`;
- type mapping: ENUM and SET as numbers or text plus indexes, BIT as an
  unsigned 64-bit value, unsigned integers as DuckDB unsigned types, JSON
  as DuckDB JSON text;
- the plugin's own schema `__mysql` (registry, applied position, backup
  marker), and build tables during refreshes.

mydumper would have to follow every change of that layout, and any
mismatch gives wrong data silently. An exchange file with a documented,
versioned layout keeps the two projects independent.

### 4.4 Cost and limits of option B

- mydumper gains a dependency on libduckdb, a large library (for scale:
  the stripped DuckDB 2.0.1 Python module, which embeds it, is 69 MB),
  and the file format follows the DuckDB version: a file written
  by a newer DuckDB cannot be read by an older one. The exchange file
  should be written with an explicit storage version the oldest supported
  mydumper build can read.
- Only the archived rows go through DuckDB; live rows stay with InnoDB's
  dump, as in option A.

## 5. Recommendation

1. Start with **option A**, rows moved as Parquet (A2 through the
   connection, A1 for local dumps): Parquet is readable by every tool,
   mydumper needs no new dependency, and the plugin functions work by
   hand before mydumper supports them.
2. Keep **option B (exchange file)** as the evolution if the maintainers
   want DuckDB inside mydumper for other reasons (queries on dumps, other
   sources): the plugin side is almost the same (the export writes a
   DuckDB file instead of Parquet), and the steps of 3.1 do not change.
3. Never read or write the live repository or its internal layout from
   outside the plugin.

## 6. Questions for the mydumper maintainers

1. Where in mydumper's flow can it call a function before and at its
   snapshot (3.1 steps 1 and 3), in each lock mode
   (`--sync-thread-lock-mode` and similar), and how does it learn X
   (binary log file / position, GTID set)?
2. Does mydumper keep X in its `metadata` file in a form we can rely on?
3. Files of another kind in the dump directory: does myloader ignore them
   today, and where should their names and checksums be recorded?
4. A1 or A2 (or both) for moving the archived rows?
5. Interest in option B (libduckdb in mydumper)?
6. Version gating: how does mydumper detect that the server has the
   plugin (`SHOW PLUGINS`, the functions' presence) and refuse `--duckdb`
   otherwise?

## 7. To verify on our side before building

- The pause and the exact advance to X with a snapshot taken without a
  global lock (Percona Server's consistent snapshot status variables).
- A long DuckDB read transaction during a long dump: DuckDB cannot
  checkpoint past an open transaction, so the WAL grows until
  `duckdb_dump_end`; to measure, and to bound with a timeout.
- Chunked export (A2): chunk size against `max_allowed_packet`, and the
  cost of Parquet encoding per chunk.
- A purged row whose primary key was used again by a later live row: the
  import must keep both (archived and live), as the copy does today.
