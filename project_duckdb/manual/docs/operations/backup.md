# Backup and restore

For tables without history the DuckDB copy can always be rebuilt from InnoDB
with `SECONDARY_LOAD`. For history tables the repository holds the only copy
of the archived rows: it must be backed up like primary data, and restored
with InnoDB.

Two procedures: a file copy of the repository restored on the same server,
and an online backup with Percona XtraBackup, where the plugin copies the
repository and the binary log written during the InnoDB backup, so the
restored copy reaches InnoDB's point exactly. A logical backup is not
available yet (see [Not available yet](#not-yet)). How the repository is
stored is in [Storage](../architecture/storage.md).

We copy files with `rsync -av`: it keeps the mode, the times and, when run
as root, the owner.

## One point for InnoDB and the copy {#one-point}

A server restored from a backup starts with InnoDB at the backup's point (its
binary log position and GTID set) and with a new binary log: the binary logs
up to that point are not there. The applier reads only what is committed
after the start, so the copy must be at exactly the same point:

- a copy behind InnoDB would miss the transactions in between, silently (and
  for history tables, a purge in that range would archive nothing);
- a copy ahead of InnoDB would get the transactions after the point a second
  time, when they come back through replication.

We call that point the **cut**. The procedures below make InnoDB and the copy
share one cut, and the plugin checks it at the first start after a restore.

## Copy of the repository file, same server {#file-copy}

A backup must include `repository.duckdb`, and `repository.duckdb.wal` if it
exists. The applied position is inside the file, so the copies and their
position always match. To take a consistent copy, copy the file with
`mysqld` stopped, or switch the engine off for the time of the copy:

```sql
SET GLOBAL duckdb_enable = OFF;   -- closes the repository; DuckDB checkpoints the WAL
```

```bash
rsync -av /var/lib/mysql/duckdb_data/repository.duckdb* /backups/2026-12-22/duckdb/
```

```sql
SET GLOBAL duckdb_enable = ON;    -- reopens it; the applier resumes from its position
```

While the engine is off, queries run on InnoDB and FULL scope queries fail.
The spill directory holds nothing to back up.

After a restore of this file the applier resumes from the applied position
stored in it, which needs the binary logs from there on: this copy is for
the same server, with its binary logs (for example after the loss of the
lake's disk). Restored next to an InnoDB backup from another point, the
applier refuses to start ("the applied position ... is after the end of the
binary log", or a gap); use the XtraBackup procedure below instead.

## Online backup with XtraBackup {#xtrabackup}

Percona XtraBackup does not copy the DuckDB repository (checked with
XtraBackup 9.7.2-3: the `duckdb_data` directory is not in the backup). Two
functions bracket the InnoDB backup, and the writes go on:

1. [`duckdb_backup_begin`](../reference/functions.md#duckdb_backup_begin)
   copies the repository at the applier's position P, and holds the binary
   logs from P's file against purge.
2. XtraBackup copies InnoDB at its own point X, later than P.
3. [`duckdb_backup_end`](../reference/functions.md#duckdb_backup_end)
   copies the binary log from P to the current end, past X, as a
   **binary log segment**, and releases the hold.

At the first start after a restore, the applier replays the segment from P
up to X (the last transaction InnoDB has), then goes on in the restored
server's new binary log. The copy and InnoDB end at the same point, and the
plugin checks it.

Needed:

- the `BACKUP_ADMIN` and `FILE` privileges (XtraBackup's backup user has
  `BACKUP_ADMIN` already);
- a backup directory inside
  [`secure_file_priv`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_secure_file_priv):
  the server writes the copy there. With `secure_file_priv` empty any
  directory is accepted; with `NULL` the server writes no files and the
  functions refuse;
- the binary log on (as always for the plugin) and the binlog applier
  running;
- XtraBackup with its default `--lock-ddl=ON`: DDL on a table with a copy
  between the two functions makes `duckdb_backup_end` refuse (see
  [Errors](#errors)).

### Take the backup

1. Copy the repository:

    ```sql
    SELECT duckdb_backup_begin('/backups/2026-12-22/duckdb');
    -- backup begun at binlog.000042:1537: /backups/2026-12-22/duckdb/repository.duckdb
    -- (1323008 bytes). Run the InnoDB backup now (XtraBackup), then
    -- SELECT duckdb_backup_end('/backups/2026-12-22/duckdb')
    ```

    The function checkpoints the repository and copies `repository.duckdb`
    into the directory. Writes and offloaded queries go on; the applier
    waits for the copy and catches up after (the copy lags for the time of
    the file copy, InnoDB does not).

2. Take the InnoDB backup, as usual:

    ```bash
    xtrabackup --backup --user=... --target-dir=/backups/2026-12-22/innodb
    ```

3. Copy the binary log written meanwhile:

    ```sql
    SELECT duckdb_backup_end('/backups/2026-12-22/duckdb');
    -- binary log segment binlog.000042:1537 to binlog.000043:52310 (2 files,
    -- 1210442 bytes): /backups/2026-12-22/duckdb/binlog_segment. Restore it
    -- with the InnoDB backup: repository.duckdb and binlog_segment into the
    -- lake directory
    ```

    It waits until the applier has applied everything committed (at most
    60 seconds), checks that no table with a copy changed meanwhile, copies
    the binary log files into `binlog_segment/` with a `manifest`, and
    releases the hold.

Run `duckdb_backup_end` after XtraBackup has finished, never before: its
segment must reach XtraBackup's point. Between the two functions the binary
logs from P on are not purged; the status variable
[`duckdb_backup_state`](../reference/status.md#duckdb_backup_state) shows a
backup begun and not ended. A backup begun and never ended (or begun before
a restart of mysqld) cannot be restored: take it again.

Keep both directories together: the copy and its segment belong to that
InnoDB backup and to no other.

### Restore

1. Prepare and restore InnoDB as usual, into an empty data directory:

    ```bash
    xtrabackup --prepare --target-dir=/backups/2026-12-22/innodb
    xtrabackup --copy-back --target-dir=/backups/2026-12-22/innodb --datadir=/var/lib/mysql
    ```

2. Put the copy and its segment in the lake directory
   (`<datadir>/duckdb_data`, or
   [`duckdb_data_path`](../reference/variables.md#duckdb_data_path)), owned
   by the user mysqld runs as. As root, `rsync -a` keeps the owner of the
   files (the mysqld user, which wrote them); we check it anyway, since the
   backup may have been moved by another user:

    ```bash
    mkdir -p /var/lib/mysql/duckdb_data
    rsync -av /backups/2026-12-22/duckdb/repository.duckdb \
              /backups/2026-12-22/duckdb/binlog_segment /var/lib/mysql/duckdb_data/
    chown -R mysql:mysql /var/lib/mysql/duckdb_data
    chmod 750 /var/lib/mysql/duckdb_data
    ```

3. Start mysqld. The error log shows the replay and where the applier goes
   on:

    ```
    binlog applier: restored backup: replaying its binary log segment from
    binlog.000042:1537 to binlog.000043:4210, then going on at binlog.000043
    binlog applier: restored backup: binary log segment replayed up to
    binlog.000043:4210; applying from binlog.000043
    (/var/lib/mysql/duckdb_data/binlog_segment can be removed)
    ```

    During the replay
    [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
    is `restoring backup: ...`. The copy is behind InnoDB until the replay
    ends, as with any applier lag: a session that wrote waits for its own
    writes
    ([`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied)),
    which come after the replay.

4. Remove the segment directory, and check the copies that matter:

    ```bash
    rm -r /var/lib/mysql/duckdb_data/binlog_segment
    ```

    ```sql
    SELECT duckdb_check_copy('sales.orders');
    -- sales.orders: identical, 651 rows in InnoDB and in the copy (350 archived rows not compared) at binlog.000043:358
    ```

### How the plugin finds InnoDB's point {#restore-rule}

`duckdb_backup_begin` writes a cut marker (P and the GTID set) into the
copy only; the server's own repository never keeps it. At startup, a
repository with a cut marker is a restored backup.

XtraBackup takes its point X after a binary log rotation, so X is where a
binary log file of the restored server starts: the GTIDs executed before a
file are its `Previous_gtids` event plus `gtid_purged`, because everything
purged came before every file still in the index. The applier takes the
oldest file of the restored server's index whose starting set the segment
reaches exactly: the segment's own starting set (its first file's
`Previous_gtids` plus the source's `gtid_purged`, in the manifest), plus its
transactions up to the first one that is not in X, must equal X. It replays
those transactions, through the normal applier path (batches, archive marks
of tagged purges, the applied position in the same DuckDB transaction as
the data), then, in one DuckDB transaction, moves the applied position to
the start of that file, removes the marker and clears the load positions
of the old binary log (they mean nothing in the new one).

The source's binary log names are not this server's: a restored server
numbers its files again, so a copy is never placed by a file name, only by
GTID sets. A stop during the replay (shutdown, crash) is resumed at the
next start from the last committed batch: the marker records the replay
and its end until it is done.

A backup with nothing written between the two functions works the same way,
with an empty replay.

### Errors {#errors}

| Error | What to do |
|---|---|
| `duckdb_backup_end`: `a table with a DuckDB copy was changed by DDL, loaded, unloaded or dropped during the backup ...`, or `DDL on a table with a DuckDB copy during the backup: ...` | Take the backup again: XtraBackup with `--lock-ddl=ON` (the default), and no `SECONDARY_LOAD` or `SECONDARY_UNLOAD` meanwhile. The backup is ended (the hold released). |
| `duckdb_backup_end`: `no backup begun: run duckdb_backup_begin first ...` | No backup is pending on this server (never begun, already ended, or begun before a restart). Take the backup again. |
| `duckdb_backup_begin`: `the copy of db.t is being refreshed after a DDL: try again when INFORMATION_SCHEMA.DUCKDB_TABLES shows it LOADED` | Wait for the refresh, then run it again. |
| `the binlog applier has not reached ... within 60000 ms ...` | The applier is behind. Wait until [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state) is `idle`, then run the function again. |
| `the binlog applier is not running (duckdb_apply_reader_state)` | The applier is stopped or in `error:` state; see [The binlog applier](troubleshooting.md#applier). |
| At startup, applier in `error:` state: `the DuckDB copy is a backup taken at ... (duckdb_backup_begin), but the lake directory has no binary log segment (binlog_segment) ...` | Put `binlog_segment/` of the same backup in the lake directory. A backup without a segment (its `duckdb_backup_end` was not run) cannot be restored: see below. |
| At startup: `... its binary log segment reaches no binary log of this server exactly (...: the segment ends before that set ...): InnoDB was restored from another backup than the copy ...` | The segment does not reach InnoDB's point (`duckdb_backup_end` ran before XtraBackup ended), or the copy and InnoDB come from different backups. Restore the matching pair. |
| At startup: `the binary log segment in ... starts at ..., the DuckDB copy is at ...: they come from different backups` | The copy and the segment come from different backups. |

With classic copies only, a backup that cannot be restored is not lost
work: stop mysqld, remove the lake directory, start, and `SECONDARY_LOAD`
each table. History copies cannot be rebuilt: their archived rows are only
in a copy restored with its own segment and InnoDB backup.

The functions' own refusals (privileges, directory, a backup already there)
are in [Functions](../reference/functions.md#duckdb_backup_begin).

## New replica with CLONE {#clone}

`CLONE INSTANCE` copies InnoDB, not the DuckDB repository: the clone plugin
asks each storage engine for its data, and the DuckDB copy is not a storage
engine's data. The same two functions bracket the CLONE as they bracket
XtraBackup: the donor's copy at P, the clone at its point X, the binary
log segment from P past X. The recipient's lake directory is kept by the
clone (`duckdb_data` is not an InnoDB file), so we replace its contents.

Needed, besides the clone plugin's own requirements: on the donor, the
privileges and the backup directory of the [online
backup](#xtrabackup); a way to copy that directory to the recipient
(rsync over ssh, a shared file system).

1. On the recipient, keep the plugin off until its lake is replaced. The
   setting survives the clone, so its restart does not use the old lake
   (whose copies are not the donor's) for offloaded queries:

    ```sql
    SET PERSIST duckdb_enable = OFF;
    ```

2. On the donor, copy the repository:

    ```sql
    SELECT duckdb_backup_begin('/backups/clone1/duckdb');
    ```

3. On the recipient, clone. With a supervisor (systemd, mysqld_safe) the
   recipient restarts on the cloned data; without one it stops, with
   `ERROR 3707 ... mysqld is not managed by supervisor process`, and we
   start it again:

    ```sql
    CLONE INSTANCE FROM 'clone_user'@'donor':3306 IDENTIFIED BY '...';
    ```

4. On the donor, after the clone has ended, write the segment:

    ```sql
    SELECT duckdb_backup_end('/backups/clone1/duckdb');
    ```

5. On the recipient, stop mysqld, replace the repository with the
   donor's and its segment, start it, and switch the plugin on. The
   restore replays the segment up to the clone's point and goes on:

    ```bash
    systemctl stop mysqld
    cd /var/lib/mysql/duckdb_data
    rm -rf repository.duckdb repository.duckdb.wal binlog_segment
    rsync -av donor:/backups/clone1/duckdb/repository.duckdb \
              donor:/backups/clone1/duckdb/binlog_segment ./
    chown -R mysql:mysql /var/lib/mysql/duckdb_data
    systemctl start mysqld
    ```

    ```sql
    SET PERSIST duckdb_enable = ON;
    SELECT duckdb_check_copy('sales.orders');
    ```

    The error log shows the replay, as in step 3 of the
    [restore](#xtrabackup); then remove `binlog_segment`.

The old `repository.duckdb.wal` must go with the old repository: DuckDB
would replay it into the new file. Without step 1, a recipient restarted
on its old lake stops its applier with `the last transaction applied to
the DuckDB copies, ..., is not in this server's gtid_executed`, but until
step 5 its old copies can still answer offloaded queries.

Why the clone plugin does not copy the repository itself: the plugin asks
the engines in no defined order (it walks a hash of the storage engine
plugins), and in our test it asked DuckDB before InnoDB, so the copy could
not be taken at InnoDB's point or later. A CLONE that carries the copy
needs a defined order or a call after InnoDB's copy from the server.

## Point-in-time recovery {#pitr}

After a restore from an [online backup](#xtrabackup), the source's binary
logs bring the server to a later point, for example just before a wrong
statement. The replayed transactions go into the restored server's own
binary log, so the applier follows them like any other: purges tagged
`duckdb_avoid_purge` keep their tag (`mysqlbinlog` writes the full GTID,
tag included) and archive their rows in the copy, untagged deletes
delete.

1. Restore the backup ([Restore](#xtrabackup)) and wait until the
   replay of its segment has ended
   ([`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
   `idle`).
2. Find the wrong transaction in the source's binary logs, for example
   with `mysqlbinlog --verbose`, and note its GTID.
3. Replay the source's binary logs, all of them from the one that holds
   the backup's point, without that transaction. Transactions the
   restored server already has are skipped by their GTIDs:

    ```bash
    mysqlbinlog --exclude-gtids='3e11fa47-...:118' \
        /backups/source-binlogs/binlog.000041 /backups/source-binlogs/binlog.000042 ... \
      | mysql -u root -p
    ```

    `--stop-position`, `--stop-datetime` or `--include-gtids` select the
    end point instead, as for any recovery.

4. Check the copies:

    ```sql
    SELECT duckdb_check_copy('sales.orders');
    ```

The user that runs the replay needs the privileges of any `mysqlbinlog`
replay (the output sets `gtid_next` and other restricted session
variables) and, for the tagged purges, `TRANSACTION_GTID_TAG` (tested as
root). Keep the source's binary logs from the
backup's point on: a purge of them before the replay leaves a gap that
nothing fills.

## Restore one table's history {#history-restore}

When archived rows of one history table are gone by mistake (a
`duckdb_history_delete` past its undo window, a delete without undo), a
backup of the repository brings them back without restoring the server.
[`duckdb_history_restore`](../reference/functions.md#duckdb_history_restore)
reads the backup's copy of the table and adds the archived rows the live
copy does not have; nothing else changes, and the server keeps running.

DuckDB may read only the repository directory, the spill directory and
[`duckdb_restore_path`](../reference/variables.md#duckdb_restore_path).
Backups are large, so we do not copy them next to the repository: the best
practice is a backup volume mounted read-only at the same path on every
server that may need a restore, named in the configuration:

```ini
[mysqld]
loose-duckdb_restore_path = /mnt/duckdb-backups
```

(read only: a restart applies it; a volume mounted later is fine). A
symbolic link from the repository directory to the volume does not work:
DuckDB follows the link and refuses the path.

1. Count first, nothing changes:

    ```sql
    SET SESSION duckdb_history_check_only = ON;
    SELECT duckdb_history_restore('sales.orders', '2026-12-22/duckdb/repository.duckdb');
    -- check only: 1520 archived rows would be restored, 48210 already present, 0 different
    SET SESSION duckdb_history_check_only = OFF;
    ```

2. Restore, all rows or a time range of archive times (UTC):

    ```sql
    SELECT duckdb_history_restore('sales.orders', '2026-12-22/duckdb/repository.duckdb',
                                  '{"archived_from": "2026-11-01", "archived_to": "2026-11-30 23:59:59"}');
    ```

3. Rows changed since the backup are listed as "different" and left as
   they are; `'{"mode": "replace"}'` gives them the backup's values.
4. On a table with `history_undo_days`, the result names the undo:
   `SELECT duckdb_history_undo(<id>)` removes the rows the restore added and
   gives the replaced rows their values back, within the window, like the
   other [history requests](../using/history-requests.md#undo).

The table's structure must be the one it had at the backup: after a column
change the backup's rows cannot be restored into it.

By default only this server changes. With `'{"replicate": true}'`, run on
the source, the restore goes through the binary log and every server
restores from the same file under its own `duckdb_restore_path`: the backup
volume mounted at each of them, the same relative path everywhere.

```sql
SELECT duckdb_history_restore('sales.orders', '2026-12-22/duckdb/repository.duckdb',
                              '{"replicate": true}');
-- request 12: 1520 archived rows restored, 48210 already present, 0 different (replicated)
```

Each server checks that it finds the source's counts; a server whose
history differs records the restore as failed and is repaired with a local
restore. A server where the file is missing stops its applier: see
[Troubleshooting](troubleshooting.md#restore-file-missing).

## Not available yet {#not-yet}

- XtraBackup taking and restoring the copy itself, in one command.
- A logical backup (for example mydumper / myloader) of history tables: the
  archived rows are read only under FULL scope, and a restore must put them
  back into the DuckDB copy, not into InnoDB as live rows. The archived rows
  can be written to files with
  [`duckdb_export`](import-export.md#export) (scope FULL) and put back into
  the copy with [`duckdb_history_import`](import-export.md#history-import);
  the live rows into InnoDB with [`duckdb_import`](import-export.md#live-import).

They are planned in DWL#14. Until then, a new replica with history tables is
built from an online backup or with CLONE, with the procedures above.
