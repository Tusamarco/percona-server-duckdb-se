# DWL#14: Backup, restore and replica provisioning

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

For history tables the DuckDB copy holds the only copy of purged rows, so
it must be backed up with InnoDB, consistently, and a new replica must get
it.

### CURRENT STATE

Documented today: copy `repository.duckdb` and its WAL with mysqld
stopped, or with `duckdb_enable = OFF` (the plugin closes and checkpoints
the file), then ON (the applier resumes from the applied position stored
in the file). No XtraBackup integration; no procedure for a hot backup of
both; a replica built from a backup needs the history too (it cannot be
rebuilt from purged binary logs).

## Requirements

1. A hot backup that keeps InnoDB and the copy consistent: the copy's
   applied position must be at or before the InnoDB backup's position, so
   the applier replays the rest after restore.
2. XtraBackup integration (with the XtraBackup team) or a supported
   procedure: for example a plugin function that checkpoints and copies
   the repository file while the applier is paused, at a recorded
   position, called by the backup tool.
3. Restore: point-in-time recovery with binary logs applied to InnoDB and
   to the copy.
4. Replica provisioning: a clone or backup of the source gives the replica
   its copies with the history; documented for CLONE and XtraBackup.
5. Partial restore of one table's history (from a backup's repository file
   into the live one).

6. **Import from files (Parquet, CSV, JSON), added 2026-12-12** (Marco,
   after reviewers' comments on dropping Parquet: files of other systems
   ease adoption and migration). DuckDB's readers are still built
   (`parquet`, `json` extensions); Parquet was dropped only as the
   storage of the copy (DuckLake, 2026-11-25: scans 2-3x slower). The
   DuckLake library itself was removed on 2026-12-17 (Marco): Parquet
   needs only DuckDB's `parquet` extension; reading or writing DuckLake
   catalogs, if wanted, brings DuckLake back at the head of its branch
   for our DuckDB version. Two
   paths, because the copy must equal InnoDB:
   - **history into a history copy, directly**: rows archived elsewhere
     (a data lake, an old warehouse export) loaded as archived rows of a
     `retain_history` table; InnoDB never holds them, so nothing
     diverges. Also the fast path for 20 years of history (today it goes
     through InnoDB and a tagged purge: hours, see windmills_htap). Every
     column checked against the MySQL definition (type, character set,
     DECIMAL scale, ENUM values, primary key unique against the copy's
     rows) and anything that does not fit exactly refused, row counts
     and checksum reported;
   - **live data, through InnoDB**: the files read by DuckDB, the rows
     inserted into InnoDB in large batches, the copy following through
     the binary log. One command drives both steps. Live rows written
     straight into the copy would make LIVE answers differ from InnoDB
     and would be lost at the next refresh or reload from InnoDB: not
     done (open point if wanted).
7. **Export to files, added 2026-12-12**: a copy (live rows, or the full
   history) written to Parquet (or CSV) with DuckDB's `COPY ... TO`, for
   other tools; privileges as for reading the table (FULL scope needs
   `DUCKDB_HISTORY_READER`).

## Dependent Tasks

- DWL#2 (repository file), DWL#4 (applied position), DWL#5 (history).

## High Level Architecture

- Pause point: the applier commits its batch and stops at a position;
  DuckDB checkpoints; the file is copied (or snapshotted); the applier
  resumes. The InnoDB backup must end after that position.
- CLONE: the clone plugin copies only InnoDB; the repository file needs a
  separate step or a clone extension (to investigate).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Backup during write load and offloaded queries, restore on another
  host, the consistency command (DWL#10) finds no difference, archived
  rows all present.
- A replica built from the backup applies the source's changes, history
  included.

## Open points

- XtraBackup integration in XtraBackup itself or a plugin-side function
  the tool calls.
- CLONE support.
