# DWL#17: History retention completion

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

The history features left out of the POC: archiving by partition, a
separate history name, and compliance with erasure requests.

### CURRENT STATE

Purges tagged `duckdb_avoid_purge` become archive marks (DWL#5); FULL and
LIVE scopes work; DWL#8 (POC) adds delete / update of archived rows.
`DROP PARTITION` / `TRUNCATE PARTITION` of a history table do not archive
(the copy is refreshed and the partition's rows are gone; workaround in
the HOWTO). The separate name `orders_history` cannot be exposed without a
data dictionary entry. An erasure request run in a tagged purge keeps the
personal data in the copy.

## Requirements

1. DROP / TRUNCATE PARTITION as archiving when tagged: the partition's rows
   archived in the copy instead of deleted.
2. A separate history name (for example `orders_history`) if a way without
   core changes exists (a view over a helper table, a second secondary
   table, ...), or a documented decision not to.
3. Erasure requests: a documented procedure with DWL#8
   (`duckdb_history_delete` with `SET SESSION duckdb_history_undo = OFF`,
   so no marked rows are kept) and the request log as its audit trail;
   guidance in the operations guide.
4. Retention policies (optional): archived rows older than N days removed
   automatically, by table attribute.
5. From the comparison with other implementations (2026-12-21):
   point-in-time reads and the history of every row change, not only of
   purged rows (DBTrail offers `AS OF`, row history and undo SQL). Design
   note first: every version of a row in the history copy (for example
   valid-from and valid-to columns set by the applier), the `AS OF`
   syntax without core changes (a session variable or a hint, as
   `duckdb_history_scope`), privileges as FULL scope, and the cost in
   file size and apply time measured before deciding.

## Dependent Tasks

- DWL#5 (history), DWL#8 (history maintenance), DWL#3 (copies).

## High Level Architecture

- Partition DDL arrives as a statement in the binary log: the applier
  knows the table and partition; archiving needs the partition's rows,
  which InnoDB no longer has after the DDL: the copy must select them by
  the partitioning expression.
- History name: to investigate (data dictionary limits).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- MTR: tagged DROP PARTITION archives the rows; FULL scope shows them.
- Erasure procedure: the rows are gone from the copy, no marked rows kept,
  the request recorded.

## Open points

- Whether a separate history name is worth a design at all.
- Automatic retention policies: in GA or later.
- From the comparison (2026-12-21), for Marco: history tables with
  `sync_binlog` other than 1 are only warned about today, while the copy
  holds the only copy of purged rows. Refuse `SECONDARY_LOAD` of a history
  table (and warn at startup), or keep the warning?
