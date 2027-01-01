# DWL#17: History retention completion

Affects: Percona Server 9.7 — Status: in progress, design note 2026-12-31 (branch `duckdb-beta-dwl17`) — Target: GA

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

Rule for the whole worklog (Marco, 2026-12-31): **no design may lose
history, and retention must be exact from the start.** Where exactness and
keeping the rows conflict, we keep the rows (archived rows too many can be
removed with `duckdb_history_delete`; archived rows lost cannot be brought
back), and we say so in the error log and a status counter.

- Partition DDL arrives as a statement in the binary log, with the GTID
  tag of its transaction (verified 2026-12-31: `ALTER TABLE ... DROP
  PARTITION` and `TRUNCATE PARTITION` after `SET gtid_next =
  'AUTOMATIC:duckdb_avoid_purge'` are logged as
  `<uuid>:duckdb_avoid_purge:N`; today the FULL scope shows none of the
  partition's rows afterwards). We do not evaluate the partitioning
  expression: HASH and KEY need MySQL's hashing, and the partition's
  definition is gone after the DDL. The rows are found by comparison
  (17a below).
- History name: to investigate (data dictionary limits), step 17d.

## Low Level Design

Design note for Marco's review (2026-12-31). Steps:

| Step | What | Kind |
|---|---|---|
| 17a | Tagged row-removing DDL archives the rows it removes (done 2026-12-31) | code, MTR |
| 17b | Durability of history copies enforced, not only checked at load (done 2026-12-31) | code, MTR |
| 17c | Erasure procedure with DWL#8, request log redaction (done 2027-01-01) | code, docs, MTR |
| 17d | Separate history name: investigation, then a design or a recorded decision not to | design note |
| 17e | Point-in-time reads and every row change (requirement 5) | design note, measurement |

Requirement 4 (automatic retention, archived rows removed after N days)
is out of GA: it deletes history automatically, against the rule above.
If it ever comes, it is explicit and opt-in per table.

### 17a: tagged row-removing DDL (done 2026-12-31)

Statements concerned, on a history copy, in a transaction tagged
`duckdb_avoid_purge`: `TRUNCATE TABLE` (every row), `ALTER TABLE ...
DROP PARTITION` and `TRUNCATE PARTITION`. Untagged, they keep the former
behavior: the rows are deleted, as an untagged DELETE deletes.
`EXCHANGE PARTITION` is out: the server refuses it for any table with a
secondary engine (`sql/sql_partition_admin.cc`, ER_SECONDARY_ENGINE_DDL).

1. The parser marks the statements that remove rows
   (`DdlStatement::removes_rows`). When the reader queues the refresh it
   records, with the position of the first statement (`RefreshFrom`),
   whether that statement removed rows, its tag (`m_trx.purge`) and its
   commit time, the archive time. The record is an extra pair in
   `lake.__mysql.tables.pending_from` with an empty database name: a
   version without 17a reads it as a name that matches no table.
2. The refresh rebuilds the copy from InnoDB as before. The old copy
   stopped being applied at the first statement; InnoDB is read as it is
   at the load, so later statements and row changes may be between them
   (the applier behind the source, or the refresh queued).
3. The binary log read of the window (`BinlogReader::purged_rows`, which
   already brings back tagged purges) also replays every row event of the
   table and every removal statement, per primary key (`DdlReplay`):
   - a key's first event is an insert (or an update's after image): its
     old row, if the old copy has it, was removed by a statement before
     (the insert would have failed otherwise);
   - a key present when last seen and written again: a statement in
     between removed that row (its binlog values);
   - a key present at the end of the window and missing from InnoDB at
     the load: a statement after it was last seen removed it;
   - a delete or an update's before image: the row was there until then
     (a tagged purge is archived as before).
   Each candidate carries the range of removal statements that may have
   removed it.
4. Keys no row event touched: old live rows missing from InnoDB were
   removed by one of the statements of the window.
5. A candidate is archived when a statement of its range was tagged, with
   the time of the first tagged one. A range with tagged and untagged
   statements: we keep the row (which statement removed it is unknown),
   log a warning and count the refresh in
   `duckdb_history_ddl_mixed_windows` (Marco, 2026-12-31). LIVE scope
   stays equal to InnoDB (archived rows are hidden there).
6. The rows are written in the load's first transaction, with the rebuilt
   copy (old rows through `copy_archived_rows`, with their types
   converted; binlog values through the applier's appender); the swap
   follows as for every refresh. A crash before it repeats the refresh
   from `pending_from`.
7. The rows are matched by primary key: a key with other columns in the
   same refresh (a reordered key is fine) cannot be matched, so the
   refresh fails and the copy stays as it was, stale, with every archived
   row.

Stopping the refresh at each statement would not separate the rows: a
refresh reads InnoDB as it is now, and an applier behind the source finds
both statements already done in InnoDB. Hence the replay and point 5.

Tests: MTR `history_ddl_archive` (each statement tagged and untagged, one
refresh with several statements and row changes, a mixed refresh, a
primary key change), `history_ddl_archive_rpl` (a replica keeps the same
archived rows); unit tests `DuckdbDdl.RemovesRows`,
`EncodeDecodeRefreshFromRemoval`.

### 17b: durability of history copies (done 2026-12-31)

A history copy holds the only copy of archived rows. A purge committed in
InnoDB but lost from the binary log in a crash (`sync_binlog` other than
1), or a transaction in the binary log that InnoDB lost
(`innodb_flush_log_at_trx_commit` other than 1), makes the history wrong
for good.

- `SECONDARY_LOAD` of a history copy: requires `sync_binlog = 1` (today)
  and `innodb_flush_log_at_trx_commit = 1` (new).
- While history copies exist, `duckdb_guard` refuses `SET GLOBAL` /
  `SET PERSIST` of either variable to another value. The server lets an
  audit plugin stop the statement (`sql/set_var.cc`, the global variable
  set event is checked before the assignment). Only a constant 1 is
  accepted (the event carries the value's text).
- At startup with history copies and either variable not 1 (set in the
  configuration file): the STOP action of `duckdb_binlog_disk_action`
  (the server `super_read_only`, a replica `STOP REPLICA IO_THREAD`) with
  the reason in the error log, until the variables are 1 again (Marco,
  2026-12-31).
- A replica applies a source's purges: the same requirements hold on it.

Done as designed:

- `check_binlog_settings` (duckdb_load.cc) refuses the load of a history
  table unless `innodb_flush_log_at_trx_commit` reads 1. InnoDB's variable
  is read as text through the `mysql_system_variable_reader` service
  (`innodb_flush_log_at_trx_commit()` in ha_duckdb.cc); a value we cannot
  read counts as not durable.
- `duckdb_guard` subscribes to the global variable set event. The event
  carries the text of the value expression, so only the literal `1` is
  accepted: `@one`, `2 - 1` are refused too (we cannot evaluate them
  there; in doubt, the history stays safe). `DEFAULT` raises no event
  (the default is 1); a quoted value is refused by the server first.
  History copies: `Registry::first_history_copy()`, stale ones included.
- The binary log disk watch (duckdb_binlog_disk.cc, 5 s tick) checks both
  values while history copies exist and stops writes with the same
  `run_stop()` as the disk check, whatever `duckdb_binlog_disk_action`
  says. It needs a THD for the service: the watch thread now has one of its
  own (`create_internal_thd`, as the binlog reader). One stop per weak
  period: a DBA who undoes it without fixing the values is not stopped
  again until both have been 1. `duckdb_binlog_disk_stop` is not set by
  it (the disk is not the cause); the error log says what we ran.

Tests: MTR `history_durability` (the load refused, a classic table loads;
the guard's refusals of `SET GLOBAL`, `PERSIST`, `PERSIST_ONLY`, a user
variable and an expression, `1` and `DEFAULT` accepted, other variables
untouched; a restart with `innodb_flush_log_at_trx_commit=2` stops writes
until the DBA fixes it; a restart with `sync_binlog=0` undone without the
fix is not stopped again; no history copy left, the variables change
freely). The replica stop shares `run_stop()` with the disk check, tested
by `binlog_disk_stop_rpl`.

### 17c: erasure requests (done 2027-01-01)

A documented procedure: `SET SESSION duckdb_history_undo = OFF`, then
`duckdb_history_delete` of the subject's rows (live rows deleted in
InnoDB by the application, untagged, so they are not archived), the
request log as the audit trail. MTR: the rows are gone from the copy, no
undo rows kept, the request recorded. Manual: operations page.

Found while testing (the MTR test reads the lake file's bytes): after the
delete and a compaction, the subject's rows were gone, but the request
log kept the value an earlier `duckdb_history_update` had written (its
statement and its DuckDB translation), on both servers and in
`__duckdb.history_requests`. Marco chose (2027-01-01) a redact function
over documenting it or no longer logging values.

Done:

- `duckdb_history_redact(id [, replicated])`: replaces `stmt` and
  `duckdb_sql` of a request in `lake.__mysql.history_requests` with
  `(redacted)`, keeps id, kind, table, rows, state, undo mode, who, when;
  records a request of kind `REDACT` whose statement names only the id.
  Refused while the request can be undone (state `done` with an undo
  window: `duckdb_history_undo_purge` first), for a `REDACT` record, and
  in replicated mode for a local request. Redacting twice records a no-op.
- Replicated: checked on the source first (under the apply mutex, rolled
  back), then one InnoDB transaction by the plugin session: a `REDACT` row
  in `__duckdb.history_requests` carrying only the target's
  `REQUEST_KEY` (in `sets_sql`), and an UPDATE that empties the target's
  row there (`stmt`, `rowid_sql`, `sets_sql`, `columns_sql`). Each applier
  redacts its record with that key (`redact_apply_replicated`); a server
  where it is still undoable records `failed: ...` and goes on. The reader
  ignores the UPDATE (it reads only new rows of that table).
- The procedure, manual `operations/erasure.md`: live rows, archived rows
  without undo (replicated), pending requests final on every server, the
  log redacted, a check, `duckdb_compact_lake` on every server (the
  deleted rows keep their bytes in the file until then; a rewrite leaves
  the old blocks as free space, not measured), and what the plugin cannot erase (binary and
  relay logs, backups, exports; a restore or import from them needs the
  erasure again; the redaction's own UPDATE puts one more before-image in
  the binary log).

Tests: MTR `history_erasure_rpl` (source and replica: the procedure; the
redaction refused while undoable and for a local request in replicated
mode; local redaction; the lake files hold each value before the
compaction and none after it, the log and the InnoDB table redacted).

### 17d, 17e

Design notes when we reach them.

## Test Plan

- MTR `history_ddl_archive`, `history_ddl_archive_rpl` (17a),
  `history_durability` (17b), `history_erasure_rpl` (17c).

- MTR: tagged DROP PARTITION archives the rows; FULL scope shows them.
- Erasure procedure: the rows are gone from the copy, no marked rows kept,
  the request recorded.

## Open points

- Whether a separate history name is worth a design at all (17d).
