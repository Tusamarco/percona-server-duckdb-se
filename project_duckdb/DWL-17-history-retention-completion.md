# DWL#17: History retention completion

Affects: Percona Server 9.7 — Status: 17a-17d done, 17e parked 2027-01-02 (DWL#26 item 7); full suite passed 2027-01-02 (121 tests, 126 runs; unit tests 56), merge into `duckdb-beta` left (branch `duckdb-beta-dwl17`) — Target: GA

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
- History name: a history view with a marker function (17d, 17d-2 done
  2027-01-01), with the archived time as a column (17d-3 done 2027-01-01).

## Low Level Design

Design note for Marco's review (2026-12-31). Steps:

| Step | What | Kind |
|---|---|---|
| 17a | Tagged row-removing DDL archives the rows it removes (done 2026-12-31) | code, MTR |
| 17b | Durability of history copies enforced, not only checked at load (done 2026-12-31) | code, MTR |
| 17c | Erasure procedure with DWL#8, request log redaction (done 2027-01-01) | code, docs, MTR |
| 17d | Separate history name: investigation (note 2027-01-01; Marco chose option C). 17d-2 history views and 17d-3 `archived_at` column done 2027-01-01 | design note, code, docs, MTR |
| 17e | Point-in-time reads and every row change (requirement 5) | measured and designed, **parked** 2027-01-02 (DWL#26 item 7) |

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

### 17d: a separate history name (design note, 2027-01-01)

Today the full history is reached by the table's own name under
`duckdb_history_scope = FULL` (session, or a `SET_VAR` hint). What a
separate name such as `orders_history` would add:

1. Live rows and history in one query (`orders` live joined with
   `orders_history`): impossible today, the scope holds for the whole
   statement.
2. Per-object grants (`GRANT SELECT ON shop.orders_history`) instead of
   the global `DUCKDB_HISTORY_READER`.
3. Tools that cannot send `SET` or hints (BI tools, reporting users) read
   the history by name.
4. `__archived_at` visible as a column (an open question of the design
   doc).

Options, with what the spike on a throwaway server measured (2027-01-01,
debug build, `udf_example.so` standing in for a plugin function):

| Option | What it is | Verdict |
|---|---|---|
| A. A view with a hint | `CREATE VIEW orders_history AS SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ ...` | **Does not work.** MySQL drops the hint from the stored view without a warning; the view returns live rows. |
| B. An alias table | An empty InnoDB table `orders_history` with the same columns (plus `__archived_at`), with a secondary engine attribute naming `orders`; the offload maps the name to the copy, the guard forces DuckDB | **Unsafe.** Whenever the guard is not there (not loaded, started without it) a query reads the empty InnoDB table: a silently empty answer. Its columns must also be changed by hand after every DDL on `orders`. |
| C. A view with a marker function | `CREATE VIEW orders_history AS SELECT ... FROM orders WHERE duckdb_history(orders.id) WITH CHECK OPTION`; `duckdb_history()` is a plugin function that marks this table instance as full history | **Recommended.** Safe in every failure case measured, see below. |
| D. Nothing | FULL scope stays the only way | Keeps items 1-4 out. |

Option C, what the spike showed:

- The view is merged into the query (EXPLAIN: a table scan of `orders`),
  and the offload translator sees the function (today it refuses it:
  `unsupported_function:myfunc_int`).
- On InnoDB the condition is kept and evaluated (`Filter: (myfunc_int(o.id)
  = 0)`), so our function raises an error there: a query the optimizer
  leaves in InnoDB, or a fallback, fails instead of returning live rows.
  The condition must not be foldable: `IS NOT NULL` on a function declared
  never-NULL was removed by the optimizer (with it a fallback would
  silently return live rows). We declare the function nullable and compare
  it, or use it bare.
- Without the plugin: `CREATE VIEW` naming a missing function fails (1305),
  and once the function is gone, querying the view fails (1584). No silent
  answer.
- Writes: the view is updatable. Without `WITH CHECK OPTION` an `INSERT`
  through it added a live row to the base table; with it the insert is
  checked against the condition (refused). `UPDATE` / `DELETE` through the
  view evaluate the condition in InnoDB: refused by our function's error.
  The guard refuses them first, with a clear message.

Design sketch (option C):

- `duckdb_history(<column of the table>)`: a plugin function. In DuckDB it
  is never run: the translator finds it as a top-level `AND` term of the
  `WHERE` (or of the `ON` of that table), marks the table instance of the
  column as full history (no `__archived_at IS NULL` filter for it, the
  other instances keep the session scope) and drops the term. Anywhere
  else it is refused. Run by MySQL, it raises "shop.orders_history can be
  read only in DuckDB".
- `duckdb_archived_at(<column>)`: in the view's select list, `CAST(... AS
  DATETIME(6)) AS archived_at`, translated to the instance's
  `__archived_at` (a loadable function cannot return a DATETIME itself).
- The guard marks a statement that reads such a view secondary-only, as
  under FULL; the FULL rules hold (refused in a transaction that wrote to
  a history table, with the plugin off, with the copy stale).
- Privileges, as MySQL checks views: the history is readable through the
  view only if the view's definer has `DUCKDB_HISTORY_READER` (for `SQL
  SECURITY INVOKER` views, the invoker). Otherwise a user with `SELECT` on
  `orders` and `CREATE VIEW` could write their own history view without the
  privilege. The merged table keeps its view (`Table_ref::referencing_view`,
  with `definer` and `view_suid`), so the check is made per table instance.
- `duckdb_history_view('shop.orders', 'orders_history')`: a helper that
  creates (or replaces) the view with the right definition (since the
  fix of 2027-01-01, the marker without argument), `WITH CHECK OPTION`. A view lists
  its columns when it is created: after `ADD COLUMN` on `orders` the view
  lacks the new column until it is created again; after `DROP COLUMN` of a
  listed column the view fails. Neither gives a wrong answer.
- Residual risk: on a server without the plugin, a stored function with
  the same name in the view's schema would be used instead. The names are
  reserved in the documentation.

Decided (Marco, 2027-01-01): option C, built now in DWL-17 (step 17d-2);
the history is readable through the view only if its definer (invoker for
`SQL SECURITY INVOKER`) has `DUCKDB_HISTORY_READER`.

Work: the two functions, the translator (instance
scope instead of statement scope: the `__archived_at` filter is already
added per table), the guard (secondary-only, write refusal, definer
privilege), the helper, MTR (join of live and history, grants through a
definer view, a user's own view refused, fallback refused, writes refused,
DDL on the base table, the plugin unloaded, a replica), docs.

17d-2 done (2027-01-01): `duckdb_history_view.cc` (the marker
`duckdb_history` and the helper `duckdb_history_view`), the translator
(`find_history_markers` before translation: marker conjuncts of WHERE and
ON become `TRUE`, their table instance loses the archived filter; the
marker elsewhere is refused), the guard (a statement reading a history
view is forced to DuckDB under LIVE with the FULL checks; INSERT, REPLACE,
UPDATE, DELETE through the view and reading it in a write are stopped).
Found while testing: `STRING_WITH_LEN` on a `const char *` took 7
characters of the privilege name (fixed: an array); an INSERT through the
view crashed a debug server, because `view_check_option()` ignores a
pending error (the comparison counts as true and the row is written): the
guard now stops INSERT into a history view, and the marker returns 0
without an error inside INSERT / REPLACE / LOAD, so the CHECK OPTION
refuses the row should the guard be bypassed. The helper requires the
guard active, as FULL does. Not covered by MTR: the plugin unloaded
(checked on a throwaway: `DROP FUNCTION` makes the view fail with 1584,
a missing function at `CREATE VIEW` fails with 1305).

Bug fix found while designing 17d-3 (2027-01-01, its own commit): read
with its archived rows (FULL scope since DWL#5, and history views), a
history table's primary key is not unique (a purged row and a later row
with its key). A column MySQL accepts as dependent on the grouped key was
translated as `any_value()`: an arbitrary row's value, silently. Now
refused (`history_key_not_unique`); the choices by key (ANY_VALUE mode,
grouped spelling, padded MIN / MAX, GROUP_CONCAT order) break ties on
`__archived_at`. MySQL also pulls a table out of a semi-join when the
subquery compares its key (`x IN (SELECT id FROM orders_history)` became a
plain join, repeating rows): a statement that reads archived rows now runs
without semi-joins. MTR `history_duplicate_key`.

Bug fix in 17d-2, found the same day: the history instance was taken from
the marker's argument, but MySQL substitutes equal columns in conditions
(a numeric column also inside a function): in `o AS l JOIN
orders_history AS h ON l.id = h.id` the view's `duckdb_history(h.id)`
arrived as `duckdb_history(l.id)`, and the live instance read the history
(a wrong answer, silently). With a constant (`WHERE id = 1`) the call
became constant and MySQL evaluated it while optimizing. Now a view's
marker has no argument (`duckdb_history() = 1`, which stays
non-deterministic) and the instance is the view's one table, found from
`referencing_view` (a view that calls the marker must read one table,
`history_view_shape`); a marker written in a query keeps its column,
refused when an equality links it to another table
(`history_marker_ambiguous`), and every such marker must be found.

17d-3 done (2027-01-01): a history view has the column `archived_at`
(the third argument of `duckdb_history_view` names it; `''` leaves it
out): `CAST(duckdb_archived_at() AS DATETIME(6))` in the view. The
function has no argument (the same lesson as the marker: MySQL moves a
column argument), and MySQL never runs it: it errors there. The
translator finds the cast, takes the instance from the view the column
comes from (`Item_view_ref`; the statement's one history view when MySQL
has lost the reference) and writes `__archived_at` as MySQL shows a
TIMESTAMP in the session time zone (a fixed offset as an interval, a
named zone through `mysql_local_time`). NULL for live rows. A DATETIME(6)
value, not TIMESTAMP: MySQL's CAST has no TIMESTAMP type (measured), and
DATETIME in the session zone shows the same text. Refused:
the function outside that cast or with other decimals
(`history_archived_at_cast`), a column the translator cannot tie to one
view (`history_archived_at_view`), and the column after GROUP BY outside
an aggregate or a grouped expression (`ungrouped_column:archived_at`).

Regression from the key-not-unique fix, fixed in 17d-3: in a block that
reads archived rows, a grouped expression shown in the select list
(`SELECT c DIV 10 ... GROUP BY c DIV 10`) reached the dependency check
and was refused `history_key_not_unique`. Now a select-list expression
equal to a GROUP BY key is written `any_value(<expression>)` (the group
has one value of it by definition).

### 17e (parked)

**Parked, not planned (Marco, 2027-01-02).** In a well-designed schema the
history is already there: a value that matters is stored when it is
inserted, and linked to the rest by a join (the price on the order line, a
tariff table with validity dates, a status table). That history is
explicit, uses business dates instead of commit times, and works in
InnoDB. What a schema cannot give, the rows after they are purged from
InnoDB, is what the history copy does already. The item, with the signal
that would reopen it, is DWL#26 item 7. The design note below stays as the
record; nothing of it is built, and its decisions were not taken.

Design note (2027-01-02, no code). Direction chosen by Marco before the
item was parked: the versions stay **in the table** of the copy, not in a
side table.

**What it gives.** For a history copy that asks for it:

- `AS OF`: a query reads the tables as they were at a past time;
- row history: every committed version of a row, with when it began, when
  it ended and why (update, delete, purge).

Undo SQL (requirement 5 names it as a DBTrail feature) is not in 17e: with
the row history the old values can be read, and writing them back is the
user's own statement.

#### Measurements

`perf/results-2027-01-02-dwl17-17e-versions.txt`. 2M rows, 2M updates in
400 batches, DuckDB v2.0.1:

| | Today | Versions in the table | Side table |
|---|---|---|---|
| CPU, whole run | 98 s | 156 s (1.6x) | 429-449 s (4.5x) |
| File before / after compaction | 411 / 194 MB | 411 / 398 MB | 557 / 389-422 MB |

Reads on 2M live rows and 2M closed versions, 4 threads, median of 41:

| Copy | LIVE `SUM` | AS OF `SUM` |
|---|---|---|
| No versions | 2.5 ms | n/a |
| Versions mixed with live rows | 8.3 ms | 14.1 ms |
| Rewritten, closed versions last, by end time | 3.2 ms | 7.6 ms |
| The same after 10% more updates | 4.9 ms | 11.2 ms |

- Space grows with the updates, not with the table: one full row per
  update, about twice the file when every row was updated once.
- Not measured: a hot row. Today a batch keeps only the last image of a
  key; with versions, 1000 transactions on one row write 1000 rows.

#### Storage: one end time, not two

The measurement used a new column `__valid_to`. We propose to use
`__archived_at` as the end time of every closed row instead:

| Column | Live row | Closed row |
|---|---|---|
| `__valid_from` (new) | commit time of the insert or update that wrote it; NULL = already there when versions began | the same |
| `__archived_at` (exists) | NULL | commit time of what ended it |
| `__ended_by` (new) | not read | `1` purge, `2` update, `3` delete |

Why: about 30 places in the code say "live" as `__archived_at IS NULL`
(LIVE scope, applier, load, resync, import, rewrite). They stay right
without a change. With `__valid_to`, one place forgotten would return old
versions as live rows, silently. Here a forgotten place can only show a
version among the archived rows; those places are fewer and listed below.
`duckdb_rewrite_copy` already writes the closed rows last, ordered by
`__archived_at`: the fastest layout of the table above, without a change
(a `cluster_by` copy orders them by that column).

Cost of this layout: closing a row updates two columns instead of one.
1M rows, 500,000 updates: 8.1 s of apply time against 6.0 s with
`__valid_to`, and 4.0 s today (two rounds, within 5%). To avoid it, a row
can be inserted with `__ended_by = 2` already set (it has no meaning while
`__archived_at` is NULL), so an update closes it with one column, as an
archive mark does today. To measure in 17e-1.

Places that mean "archived" and must now say which closed rows they want:
the FULL filter and history views, history requests (count, delete,
update, undo), `duckdb_export` / `duckdb_history_import` /
`duckdb_history_restore` (a manifest field and two columns more), the
archived-row counters, the resync report.

#### Turning it on

Per table, off by default, only with `retain_history`:

```sql
SECONDARY_ENGINE_ATTRIBUTE '{"retain_history": true, "retain_versions": true}'
```

Off, nothing changes: no new columns, no cost. The registry keeps
`versions_from`, the commit time where the versions of this copy begin.
Nothing earlier can be rebuilt: an `AS OF` before it is an error. Turning
it off stops new versions and keeps the closed ones; turning it on again
records a gap (below).

#### Applier

- Inside one transaction the changes of a key collapse, as today: the
  states in between were never committed. Across the transactions of a
  batch they no longer do (`TableChanges::merge`): each removal closes the
  row and keeps it.
- UPDATE: the row is closed (`2`), the new image appended. Plain DELETE:
  closed (`3`) instead of removed. Tagged purge: closed (`1`), as today.
  An UPDATE that changes the key closes the old key and starts the new.
- A transaction applied in pieces must not keep its own intermediate rows:
  a row whose `__valid_from` is the current transaction's time is deleted,
  not closed.

**Time.** We use the original commit time, as `__archived_at` does: source
and replicas give the same answer, and `mysqlbinlog` keeps it in a
point-in-time recovery. Two things need care:

- It can go back (a clock step, a failover to a server with another
  clock) or be equal for two transactions. Versions need a strict order,
  so the applier uses `max(commit time, last time used + 1 microsecond)`
  for copies with versions, and stores the last time used with the applied
  position. After a step back the recorded times run ahead of the clock
  until it catches up; the order is always right. A warning and a status
  counter say so.
- A source that does not write the time (before MySQL 8.0.1) gives the
  time the applier read the event: not reproducible. Loading such a stream
  into a copy with versions is refused.

#### Gaps

The rule of this worklog is exactness. When the copy misses changes, the
versions in between are unknown and we must not answer as if nothing
happened. `lake.__mysql.version_gaps` records `(table, from, to)`, and an
`AS OF` inside a gap is refused. A gap is recorded by a resync or reattach
that had to replace rows, by binary logs skipped or purged before they
were applied, and by versions turned off and on.

#### DDL

A refresh reads InnoDB as it is now, so row changes between the DDL and
the load would be lost as versions. 17a already reads that part of the
binary log for purges, and replays it per key when a statement removed
rows (`DdlReplay`). With versions that replay runs for every refresh and
keeps every image, and the rebuilt live rows take their `__valid_from`
from the old copy, or from the replay when they changed in the window.
This is the largest piece of work in 17e. If the window cannot be read, a
gap is recorded.

- `AS OF` always shows today's columns: a dropped column is gone from old
  versions too, and an added one is NULL in them. A live row not changed
  since shows the value the DDL gave it, also before the DDL.
- Untagged `TRUNCATE` / `DROP PARTITION` close the rows as deleted (`3`).
- A changed primary key is refused, as for history copies today.

#### AS OF

A session variable, as `duckdb_history_scope` (MySQL's parser has no `AS
OF`, and we do not change it):

```sql
SET SESSION duckdb_as_of = '2027-01-01 18:00:00';   -- '' = now (default)
SELECT /*+ SET_VAR(duckdb_as_of = '2027-01-01 18:00:00') */ ...;  -- Percona Server
```

- The time is read in the session `time_zone`, or with its own offset
  (`'...+00:00'`). A local time that a DST change makes ambiguous is
  refused: we ask for the offset.
- Filter: `(__valid_from IS NULL OR __valid_from <= t) AND (__archived_at
  IS NULL OR __archived_at > t)`.
- With `LIVE`: the rows InnoDB had at `t`; the key is unique. With `FULL`:
  those, plus the rows purged up to `t`; the key may repeat, as in FULL
  today.
- **Every** table of the query must keep versions, or the query is refused
  and names the table: past orders joined with today's prices would be a
  silently wrong answer. History views are refused too.
- Never on InnoDB: the guard forces DuckDB or stops the statement, writes
  included, as under FULL.
- Refused: `t` before `versions_from`, in a gap, or in the future. If `t`
  is later than the last applied change, the query waits for the applier,
  as `duckdb_offload_wait_applied` does. **To verify:** the server takes
  the commit time before the event is in the binary log, so for a `t` of a
  moment ago "applied to the end of the log" may miss a transaction just
  being written.
- Privilege: `DUCKDB_HISTORY_READER`, also with `LIVE`: it shows values
  that were since changed or deleted.

#### Row history

`duckdb_versions_view('shop.orders', 'orders_versions')`, built on the
history views of 17d: every version, with `valid_from`, `valid_to` and
`ended_by` (`'update'`, `'delete'`, `'purge'`, NULL for the live row).

```sql
SELECT status, valid_from, valid_to, ended_by
  FROM orders_versions WHERE id = 4242 ORDER BY valid_from;
```

FULL scope and the existing history views keep their meaning (live and
purged rows) and **do not** show versions: otherwise turning versions on
would change the sums of every FULL report.

#### Erasure and space

This changes a promise we make today: a plain `DELETE` removes the row
from DuckDB too. With versions it stays, closed, and every value an
`UPDATE` replaced stays as well.

- `duckdb_history_delete` and `_count` match versions too, with a way to
  select them only. The erasure page gets a step for copies with versions,
  and `history_erasure_rpl` a case that checks the files byte by byte.
- `duckdb_history_update` keeps changing purged rows only.
- Space: `duckdb_versions_purge('db.table', '<time>')`, run by hand,
  removes the versions (`2`, `3`) that ended before a time and moves
  `versions_from` there. Purged rows are never touched. Nothing is removed
  automatically (requirement 4 stays out).

#### Steps

| Step | What |
|---|---|
| 17e-1 | Attribute, columns, registry, applier, time order; FULL, views, requests and resync separate purged rows from versions; apply cost measured again, hot row included |
| 17e-2 | DDL refresh and gaps |
| 17e-3 | `duckdb_as_of`: translator, guard, waiting, refusals |
| 17e-4 | `duckdb_versions_view`, `duckdb_versions_purge`, erasure |
| 17e-5 | Export, import, restore with versions; manual and tutorial |

Until 17e-2 is done, a DDL on a copy with versions records a gap.
Tests: besides the usual MTR, a comparison that saves the InnoDB table at
several times under load and checks that `AS OF` returns exactly those
rows, also after DDL, a crash and a replica.

#### Decisions left open (to take if the item is reopened)

| # | Question | Proposal |
|---|---|---|
| 1 | End time in `__archived_at` + `__ended_by`, or a new `__valid_to` | `__archived_at`: LIVE stays safe by construction |
| 2 | Plain `DELETE` with versions on: keep the row as a closed version, or remove it and its versions | Keep: without it `AS OF` is wrong before the delete. Erasure is its own procedure |
| 3 | FULL scope shows versions | No, only the versions view |
| 4 | `AS OF` with a table that has no versions | Refuse |
| 5 | Commit time made strictly increasing, with a warning when the clock went back | Yes |
| 6 | Release | After the GA items that protect data, since it is new function: 17e-1 to 17e-5 in a worklog of their own, and DWL-17 closes with this note |

## Test Plan

- MTR `history_ddl_archive`, `history_ddl_archive_rpl` (17a),
  `history_durability` (17b), `history_erasure_rpl` (17c), `history_view`,
  `history_view_rpl` (17d-2), `history_duplicate_key` (bug fix),
  `history_view` section 6 (17d-3).

- MTR: tagged DROP PARTITION archives the rows; FULL scope shows them.
- Erasure procedure: the rows are gone from the copy, no marked rows kept,
  the request recorded.

## Open points

- None (17e is parked; its open decisions are at the end of its design note).
