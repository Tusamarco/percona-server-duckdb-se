<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-14: every backup, restore, export and import procedure

What we want to learn: that each procedure of the manual's
[Backup and restore](../manual/docs/operations/backup.md) and
[Import and export](../manual/docs/operations/import-export.md) pages works
as written, on a release build, **under a real write load with history
tables and tagged purges**, and that each documented error appears when it
should. Manual tests 53 to 58g ran each procedure once, with a small table
and a shell loop; this plan runs them all on one bench with sysbench-tpcc,
including the step never run (test 53 step 15), the crash and restart
cases and the failure paths, and measures how long each one takes.

The commands are the manual's; when a step here and the manual disagree,
the manual is checked first (a difference is a documentation or code bug,
fixed first).

## 0. Setup

### Servers

All on the same release build of `duckdb-beta` (or the DWL branch under
test), Percona Server 9.7.4, DuckDB v2.0.1, Percona XtraBackup 9.7
(9.7.2-3 tested before), on the bench machine:

| Name | Role | Created in |
|---|---|---|
| **S** | the source: the data, the load, every backup | 0 |
| **R** | restores of S's backups (its own datadir, port and socket; recreated for each restore) | 2 |
| **C** | CLONE recipient, then a replica of S | 4 |
| **N** | a new server provisioned from an export, then a replica of S | 7 |

Below, `$S`, `$R`, `$C`, `$N` are `mysql -N -B` with each server's options,
and `ERR_<x>` is each server's error log.

### Settings (S, and the same on R, C, N)

```ini
[mysqld]
gtid_mode = ON
enforce_gtid_consistency = ON
sync_binlog = 1                         # history tables need it
innodb_flush_log_at_trx_commit = 1
secure_file_priv = /backups             # the online backup writes there
loose-duckdb_files_path = /data/duckdb-files    # exports and imports
loose-duckdb_restore_path = /backups            # history restore reads backups there
binlog_expire_logs_seconds = 604800     # PITR and replicas need S's binary logs
# + the bench's usual duckdb_memory_limit, duckdb_threads, lake location
```

`/data/duckdb-files` apart from the datadir, the lake and the spill
directory; `/backups` on a disk with room for several backups. The test
user has `BACKUP_ADMIN`, `FILE`, `TRANSACTION_GTID_TAG`,
`SYSTEM_VARIABLES_ADMIN`, `DUCKDB_HISTORY_READER`, `DUCKDB_HISTORY_ADMIN`,
`CLONE_ADMIN`, `REPLICATION SLAVE` (or root for the whole test, as in the
manual tests).

### Data and load

1. **sysbench-tpcc with history tables**, schema `sbth`, as DWL-11 R6:
   `--tables=4 --scale=10 --duckdb=on
   --duckdb_history=orders,order_line,history`, prepared, `duckdb_load`,
   then **aged** (DWL-13 plan, `age()`: new_orders1 past o_id 3050), so the
   purges delete.
2. **`shop.orders` and `shop.purge_log`** of manual test 53 (1000 rows,
   `retain_history`), for exact counts: `FULL - LIVE = PURGED` at any
   applied point. `shop.orders` gets `"history_undo_days": 1` for section
   5.
3. **The load**, used wherever a step says "under load":
   - **L1**: `sysbench ./tpcc_duckdb.lua $O --threads=16 --enable_purge=yes
     --purge_tag=on --time=<long> run` on `sbth`;
   - **L2**: the shell loop of manual test 53 on `shop.orders` (an insert
     every 0.2 s, a tagged purge logged in `purge_log` every tenth).

### Checks

- **CHECK_SB `<server>`**: `sysbench ./tpcc_duckdb.lua $O
  --mysql-port=<its port> --threads=1 duckdb_check`, must end with
  `duckdb_check PASSED` (live tables identical, archived rows equal to the
  purge log).
- **CHECK_SHOP `<server>`**: with the applier idle, `LIVE` = `SELECT
  COUNT(*) FROM shop.orders`, `FULL` = the same with `/*+
  SET_VAR(duckdb_history_scope = FULL) */`, `PURGED` = `SELECT
  COALESCE(SUM(purged), 0) FROM shop.purge_log`: `FULL - LIVE = PURGED`;
  and `SELECT duckdb_check_copy('shop.orders')`: identical.

Every section ends with the checks on the servers it touched. A check that
fails stops the test: it is a bug, fixed first.

## 1. File copy of the repository, same server

| Step | Command | Expected |
|---|---|---|
| 1.1 | under L1 and L2: `SET GLOBAL duckdb_enable = OFF`; `rsync -av <lake>/repository.duckdb* /backups/f1/`; `SET GLOBAL duckdb_enable = ON` | queries on InnoDB while OFF (FULL scope queries fail); the applier catches up after ON; note the time OFF |
| 1.2 | the lake's disk lost: stop the load, stop S, `mv <lake> <lake>.lost`, `mkdir <lake>`, `rsync -av /backups/f1/ <lake>/`, owner and mode as the manual says, start S | the applier resumes from the position stored in the file (S's binary logs are there) and catches up; CHECK_SB S, CHECK_SHOP S pass |
| 1.3 | (after section 2) restore `/backups/f1` next to an InnoDB backup from another point (on R, with the InnoDB of backup b1 of section 2) | refused: `the applied position ... is after the end of the binary log`, or a gap (manual: use the online backup for this) |
| 1.4 | `rm -rf <lake>.lost` after 1.2 passed | |

## 2. Online backup with XtraBackup (test 53, at scale)

### 2.1 The backup under load (test 53 step 15)

With L1 and L2 running:

| Step | Command | Expected |
|---|---|---|
| 1 | `mkdir -p /backups/b1/duckdb`; `SELECT duckdb_backup_begin('/backups/b1/duckdb')` (time it) | `backup begun at <file>:<pos>: ...repository.duckdb (N bytes) ...`; `duckdb_backup_state` shows it; writes and queries go on; the applier lags for the time of the copy, then catches up |
| 2 | `xtrabackup --backup --target-dir=/backups/b1/innodb ...` (time it) | completes; `xtrabackup_binlog_info` has X; no `duckdb_data` in the target |
| 3 | `SELECT duckdb_backup_end('/backups/b1/duckdb')` (time it) | `binary log segment ... (n files, N bytes): .../binlog_segment ...`; `duckdb_backup_state` empty |
| 4 | keep L1 and L2 running (they are needed in section 3) | |

### 2.2 The restore

| Step | Command | Expected |
|---|---|---|
| 1 | R: `xtrabackup --prepare`, `--copy-back` into an empty datadir; the repository and `binlog_segment` into R's lake with `rsync -av`, owner and mode; start R (no replication) | error log: `restored backup: replaying its binary log segment from <P> to <S>, then going on at binlog.<n>` then `... replayed up to <S> ...`; note the replay time |
| 2 | R: `duckdb_apply_reader_state` | `idle` |
| 3 | CHECK_SB R, CHECK_SHOP R | pass: the copies are at InnoDB's point X exactly |
| 4 | R: writes (L2 against R for 30 s), CHECK_SHOP R | pass |
| 5 | `rm -r <R lake>/binlog_segment` | |

### 2.3 Stopped during the replay

The segment must be long enough to stop R in the middle: a backup b2 taken
like 2.1 but with XtraBackup started 5 minutes after `duckdb_backup_begin`
(L1 running meanwhile).

| Step | Command | Expected |
|---|---|---|
| 1 | restore b2 on a fresh R as in 2.2.1; while `duckdb_apply_reader_state` shows `restoring backup: ...`, `kill -9` R's mysqld (its pid file) | |
| 2 | start R again | the replay resumes from the last committed batch (error log), ends, `idle` |
| 3 | CHECK_SB R, CHECK_SHOP R | pass |
| 4 | the same with a clean `shutdown` of R during the replay | resumes and passes |

### 2.4 The documented errors

| Step | Command | Expected |
|---|---|---|
| 1 | S: `duckdb_backup_begin` into `/backups/e1/duckdb`, then the same again | `... holds a backup already` |
| 2 | S: `duckdb_backup_end('/backups/e1/duckdb')`, then again | the second: `no backup begun: run duckdb_backup_begin first ...` |
| 3 | S: begin into `/backups/e3/duckdb`; `ALTER TABLE shop.orders ADD COLUMN note INT`; end | refused: `a table with a DuckDB copy was changed by DDL ...` or `DDL on a table with a DuckDB copy during the backup: ...`; the hold released (`duckdb_backup_state` empty). Then `ALTER TABLE shop.orders DROP COLUMN note` |
| 4 | S: begin into `/backups/e4/duckdb`; restart S; end | `no backup begun ...` (a backup begun before a restart cannot be restored) |
| 5 | S: an `ALTER TABLE sbth.order_line1 ADD COLUMN x INT` (a refresh of a large copy), and while `DUCKDB_TABLES` shows it `REFRESHING`: begin | `the copy of sbth.order_line1 is being refreshed after a DDL: try again ...`; begin again when `LOADED` works (end it; then drop the column, and wait for the refresh) |
| 6 | wrong order: begin into `/backups/e6/duckdb`, end at once, 20 s of L1, then XtraBackup into `/backups/e6/innodb`; restore on R | applier `error: ... its binary log segment reaches no binary log of this server exactly (...: the segment ends before that set ...)` |
| 7 | restore b1's InnoDB and repository without `binlog_segment` on R | applier `error: the DuckDB copy is a backup taken at ... but the lake directory has no binary log segment ...`; queries run on InnoDB |
| 8 | restore b1's InnoDB and repository with b2's `binlog_segment` | `the binary log segment in ... starts at ..., the DuckDB copy is at ...: they come from different backups` |
| 9 | `duckdb_backup_begin('/tmp/x')` (outside `secure_file_priv`) | refused, as in the Functions page |

## 3. Point-in-time recovery

Uses backup b1 restored on R (section 2.2, before step 2.2.4's writes:
restore it again) and S's binary logs.

| Step | Command | Expected |
|---|---|---|
| 1 | S, L1 and L2 still running: the wrong statement, an untagged `DELETE FROM shop.orders WHERE id BETWEEN 200 AND 300`; 60 s more of load (tagged purges among it); stop the load; note `SELECT @@gtid_executed` | |
| 2 | find the wrong transaction's GTID: `mysqlbinlog --verbose <S binlogs> \| grep -B20 'DELETE FROM `shop`.`orders`'` (its `SET @@SESSION.GTID_NEXT`) | |
| 3 | replay S's binary logs on R from the file that holds b1's point, without it: `mysqlbinlog --exclude-gtids='<gtid>' <files> \| mysql <R>` | completes; the tagged purges keep their tag (`mysqlbinlog` writes the full GTID) |
| 4 | R: rows 200-300 of `shop.orders` | there (the delete was skipped), unless purged later by a tagged purge: then archived, visible under FULL |
| 5 | CHECK_SB R, CHECK_SHOP R | pass; R's `gtid_executed` = S's minus the excluded GTID |
| 6 | the same with `--stop-position` just before the wrong statement, on a fresh restore of b1 | R ends before it; CHECK_SB R, CHECK_SHOP R pass |

## 4. New replica with CLONE

| Step | Command | Expected |
|---|---|---|
| 1 | C: a new instance with the plugin and the clone plugin (also on S), the clone user on S; `SET PERSIST duckdb_enable = OFF` | |
| 2 | S, under L1 and L2: `SELECT duckdb_backup_begin('/backups/c1/duckdb')` | |
| 3 | C: `CLONE INSTANCE FROM 'clone_user'@'<S host>':<S port> IDENTIFIED BY '...'` | done; without a supervisor `ERROR 3707` and C stops: start it |
| 4 | S: `SELECT duckdb_backup_end('/backups/c1/duckdb')` | the segment |
| 5 | C: stop; in its lake `rm -rf repository.duckdb repository.duckdb.wal binlog_segment`; `rsync -av` S's `/backups/c1/duckdb/repository.duckdb` and `binlog_segment`; owner; start; `SET PERSIST duckdb_enable = ON` | the replay in C's error log, then `idle` |
| 6 | C: `CHANGE REPLICATION SOURCE TO SOURCE_HOST = ..., SOURCE_AUTO_POSITION = 1, ...; START REPLICA` | replication runs; the applier on C follows what replication writes |
| 7 | after 10 minutes of load: stop the load, both idle; CHECK_SB C, CHECK_SHOP C; the live and FULL counts of every `sbth` history table and `shop.orders` equal on S and C | pass, equal |
| 8 | without step 1 (repeat on a fresh C with `duckdb_enable` ON): after the clone restart | C's applier stops: `the last transaction applied to the DuckDB copies, ..., is not in this server's gtid_executed`; offloaded queries still answered from the old copies until step 5 (as the manual warns) |

C stays as S's replica for section 5.

## 5. Restore one table's history

`/backups` is `duckdb_restore_path` on S and C (the same machine: the same
path for both). The backup: `b1/duckdb/repository.duckdb`.

### 5.1 Local, on S

| Step | Command | Expected |
|---|---|---|
| 1 | S: rows archived before b1 deleted by mistake, with undo off: `SET SESSION duckdb_history_undo = OFF; SELECT duckdb_history_delete('DELETE FROM shop.orders WHERE id < 300', FALSE)` | `request <n>: <k> rows deleted` (the archived rows with id < 300); FULL count down by k |
| 2 | `SET SESSION duckdb_history_check_only = ON; SELECT duckdb_history_restore('shop.orders', 'b1/duckdb/repository.duckdb'); SET SESSION duckdb_history_check_only = OFF` | `check only: k archived rows would be restored, ... already present, 0 different` |
| 3 | `SELECT duckdb_history_restore('shop.orders', 'b1/duckdb/repository.duckdb', '{"archived_from": "<a time>", "archived_to": "<a later time>"}')` | only the rows archived in that range come back |
| 4 | the same without the range | the rest come back; FULL count as before step 1; CHECK_SHOP S |
| 5 | `duckdb_history_update('UPDATE shop.orders SET amount = 0 WHERE id < 100', FALSE)`; restore again | the changed rows listed as `different`, left as they are; with `'{"mode": "replace"}'` they get the backup's values |
| 6 | with undo on (`history_undo_days` 1): a restore, then `SELECT duckdb_history_undo(<id>)` | the rows the restore added removed, replaced rows back to their values |
| 7 | the same on a large table: `sbth.order_line1` archived rows of one warehouse deleted and restored | counts back; CHECK_SB S; note the time of the restore |

### 5.2 Replicated, S and its replica C

| Step | Command | Expected |
|---|---|---|
| 1 | S: delete archived rows as 5.1.1 (`FALSE`: local), and the same on C (its own copy) | |
| 2 | S: `SELECT duckdb_history_restore('shop.orders', 'b1/duckdb/repository.duckdb', '{"replicate": true}')` | `request <n>: ... (replicated)`; C's applier applies it at that position |
| 3 | FULL counts on S and C | equal, as before step 1 |
| 4 | C's file missing: restart C with `duckdb_restore_path` set to an empty directory; repeat 1-2 | C's applier stops: `history restore of shop.orders: .../repository.duckdb is not a file on this server`; replication still runs (InnoDB), the copy waits |
| 5 | C: back to `/backups` (restart: read-only variable), or the file put under the new path; `SET GLOBAL duckdb_enable = OFF; SET GLOBAL duckdb_enable = ON` | the applier applies the restore and goes on; FULL counts equal on S and C; CHECK_SHOP C |

## 6. Export

Under L1 and L2, on S:

| Step | Command | Expected |
|---|---|---|
| 1 | LIVE, Parquet, every `sbth` table with a copy and `shop.orders`: `SELECT duckdb_export('{"dir": "x1", "tables": [...]}')` (time it) | one manifest, one file per table; the applied position in the manifest; writes went on |
| 2 | the files: `sha256sum` against the manifest; with the DuckDB CLI 2.0.1, `SELECT count(*) FROM '/data/duckdb-files/x1/<file>'` against the manifest's `rows` | equal |
| 3 | FULL, CSV, the history tables: `{"dir": "x2", ..., "format": "csv", "scope": "FULL"}` | `__archived_at` last column, UTC; archived rows of `shop.orders` in the file = PURGED at the manifest's point (`purge_log` rows up to that GTID) |
| 4 | JSON, `shop.orders`: `{"dir": "x3", "tables": ["shop.orders"], "format": "json", "scope": "FULL"}` | one object per line |
| 5 | the manifest's `gtid_set` against S's `gtid_executed` | a subset of it, ending at `applied_position.gtid` |
| 6 | refusals: a table without a copy; `"dir": "x1"` again (exists); `"dir": "../x"`; FULL without `DUCKDB_HISTORY_READER` | each refused, as in the Functions page |
| 7 | size and time per table (the largest, `order_line`) | for the documentation |

## 7. Provision a new server from a FULL export, then replicate

| Step | Command | Expected |
|---|---|---|
| 1 | S, under load: a FULL Parquet export of `sbth` and `shop` into `p1` | |
| 2 | N: a new instance; the schema from S without data (`mysqldump --no-data --databases sbth shop` from S, or the sysbench and test 53 DDL); `SECONDARY_LOAD` of each table (empty copies) | |
| 3 | N: `/data/duckdb-files/p1` available (`rsync -av` from S if N has its own files path) | |
| 4 | N: `SET SESSION duckdb_history_check_only = ON; SELECT duckdb_history_import('{"dir": "p1"}'); ...= OFF` | counts only: archived rows that would be imported per table |
| 5 | N: `SELECT duckdb_history_import('{"dir": "p1"}')` (time it) | archived rows imported; live rows counted, not imported |
| 6 | N: `SELECT duckdb_import('{"dir": "p1"}')` (time it) | live rows inserted in chunks; the applier brings them to the copies |
| 7 | N: `SET GLOBAL gtid_purged = '+<the manifest's gtid_set>'`; `CHANGE REPLICATION SOURCE TO ... SOURCE_AUTO_POSITION = 1; START REPLICA` | replication from the export's point |
| 8 | S: N's own GTIDs (the `CREATE TABLE` statements and the import chunks) made known with empty transactions, as the manual says | no errant transactions on a GTID comparison |
| 9 | after 10 minutes of load: stop it, all idle; CHECK_SB N, CHECK_SHOP N; live and FULL counts of every history table equal on S and N | pass, equal |
| 10 | a `KILL` of a running `duckdb_import` (on a fresh N, `"chunk_rows": 1000`) | the error names the rows imported and the call that resumes; that call completes the import |
| 11 | `duckdb_import` of the same batch again | stops at the first duplicate key with the resume call; `"mode": "missing"` inserts nothing; `"mode": "replace"` rewrites the rows |

## 8. Batches written by hand and damaged batches

| Step | Command | Expected |
|---|---|---|
| 1 | a CSV of 1000 rows for `shop.orders` with no `__archived_at` column and a manifest with `"archived_at": "2010-06-30 12:00:00"` (the import-export page's example): `duckdb_history_import` | 1000 archived rows imported with that time; FULL count + 1000 |
| 2 | the same file with one `amount` out of the column's range | the whole batch refused; the row and the reason in `SHOW WARNINGS` |
| 3 | an exported file of section 6 changed by one byte (its manifest unchanged) | refused: `sha256` differs |
| 4 | a file with the same key and archive time twice | refused |
| 5 | a CSV with an empty string and a NULL in a nullable VARCHAR (`""` and an unquoted empty field) through `duckdb_import` | the empty string and the NULL kept apart in InnoDB |
| 6 | the import's own refusals: a column missing from the file, a column the table does not have, a table with generated or geometry columns (history import) | each refused, listed in `SHOW WARNINGS` |

## 9. What to send back

For each section: the commands' output (the functions return one line),
the error log lines of S, R, C and N for the time of the section, the
CHECK results, the times noted (backup begin and end, XtraBackup, replay,
restores, export and imports per table), the backup and export sizes. A
step whose result differs from "Expected" with its output in full.

Results go to `perf/results-<date>-dwl14-procedures.txt`, a line per
section in the results log of `manual-test-plan.md`, and corrections, if
any, to the manual's Backup and restore and Import and export pages.
