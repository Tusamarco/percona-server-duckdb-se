# Backup and restore

For tables without history the DuckDB copy can always be rebuilt from InnoDB
with `SECONDARY_LOAD`. For history tables the repository holds the only copy
of the archived rows: it must be backed up like primary data, and restored
with InnoDB.

This page gives the two supported procedures: a copy of the repository file
restored on the same server, and a backup with Percona XtraBackup taken while
nothing commits. How the repository is stored is in
[Storage](../architecture/storage.md).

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
-- copy repository.duckdb (and repository.duckdb.wal if present)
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

## Backup with XtraBackup, writes stopped {#xtrabackup}

Percona XtraBackup does not copy the DuckDB repository (checked with
XtraBackup 9.7.2-3: the `duckdb_data` directory is not in the backup). The
function [`duckdb_backup_begin`](../reference/functions.md#duckdb_backup_begin)
copies it at the cut, and XtraBackup takes InnoDB at the same cut, because
nothing commits between them.

Needed:

- the `BACKUP_ADMIN` and `FILE` privileges (XtraBackup's backup user has
  `BACKUP_ADMIN` already);
- a backup directory inside
  [`secure_file_priv`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html#sysvar_secure_file_priv):
  the server writes the copy there. With `secure_file_priv` empty any
  directory is accepted; with `NULL` the server writes no files and the
  function refuses;
- the binary log on (as always for the plugin) and the binlog applier
  running.

### Take the backup

1. Stop the writes. On a replica:

    ```sql
    STOP REPLICA SQL_THREAD;
    ```

    On a source, stop the applications' writes.

2. Take the cut and copy the repository:

    ```sql
    SELECT duckdb_backup_begin('/backups/2026-12-22/duckdb');
    -- backup cut at binlog.000042:1537, GTID set '3e11fa47-...:1-5402':
    -- /backups/2026-12-22/duckdb/repository.duckdb (1323008 bytes). Take the
    -- InnoDB backup now, with no writes, and restore this file as
    -- repository.duckdb in the lake directory
    ```

    The function waits until the applier has applied everything committed,
    records the cut in the repository, checkpoints it and copies
    `repository.duckdb` into the directory. Offloaded queries go on
    meanwhile; the applier waits for the copy.

3. Take the InnoDB backup, still with no writes:

    ```bash
    xtrabackup --backup --user=... --target-dir=/backups/2026-12-22/innodb
    ```

    `xtrabackup_binlog_info` in the target directory shows the GTID set of
    step 2.

4. Start the writes again (`START REPLICA SQL_THREAD;` on a replica).

Keep both directories together: the copy belongs to that InnoDB backup and
to no other.

### Restore

1. Prepare and restore InnoDB as usual, into an empty data directory:

    ```bash
    xtrabackup --prepare --target-dir=/backups/2026-12-22/innodb
    xtrabackup --copy-back --target-dir=/backups/2026-12-22/innodb --datadir=/var/lib/mysql
    ```

2. Put the copy in the lake directory (`<datadir>/duckdb_data`, or
   [`duckdb_data_path`](../reference/variables.md#duckdb_data_path)), owned
   by the user mysqld runs as:

    ```bash
    mkdir -p /var/lib/mysql/duckdb_data
    cp /backups/2026-12-22/duckdb/repository.duckdb /var/lib/mysql/duckdb_data/
    chown -R mysql:mysql /var/lib/mysql/duckdb_data
    chmod 750 /var/lib/mysql/duckdb_data
    ```

3. Start mysqld. The error log shows where the applier starts:

    ```
    binlog applier: restored backup: the copy was cut at binlog.000042:1537,
    GTID set '3e11fa47-...:1-5402', which is where binlog.000043 starts;
    applying from there
    ```

4. Check the copies that matter:

    ```sql
    SELECT duckdb_check_copy('sales.orders');
    -- sales.orders: identical, 651 rows in InnoDB and in the copy (350 archived rows not compared) at binlog.000043:358
    ```

### How the plugin recognizes a restore {#restore-rule}

At startup, a copy whose applied position is no longer in the binary log
(its file is not in the index, or the position is after the end), and whose
cut marker records that same position, is a restored backup. The applier
looks for the binary log file that starts exactly at the cut's GTID set: the
GTIDs executed before a file are its `Previous_gtids` event plus
`gtid_purged`, because everything purged came before every file still in the
index. That file is the first one the restored server wrote, so the applier
starts there, at position 0. In one DuckDB transaction it records the new
applied position, removes the cut marker and clears the load positions of the
old binary log (they mean nothing in the new one).

The rule needs no binary log from the backup: XtraBackup copies the last,
empty, binary log file, and a restore without any binary log file works too
(the server then counts the GTIDs it holds as purged).

On the server the backup was taken on, the cut marker stays in the
repository until the next `duckdb_backup_begin` replaces it. It changes
nothing there: the applied position is still in that server's binary log.

### Errors {#errors}

| Error | What to do |
|---|---|
| `transactions were committed meanwhile: duckdb_backup_begin needs a server where nothing commits ...` | Something committed while the function worked. Stop the writes and run it again (the partial copy was removed). |
| `the binlog applier has not reached the load position ... within 60000 ms ...; try again` | The applier is behind. Wait until [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state) is `idle`, then run it again. |
| `the binlog applier is not running (duckdb_apply_reader_state)` | The applier is stopped or in `error:` state; see [The binlog applier](troubleshooting.md#applier). |
| At startup, applier in `error:` state: `the DuckDB copy was backed up at GTID set '...' (duckdb_backup_begin), but no binary log starts at that set: InnoDB was restored from a different point than the copy ...` | The copy and the InnoDB backup come from different cuts. Restore the pair of the same cut. With classic copies only, the copies can be rebuilt instead: stop mysqld, remove the lake directory, start, and `SECONDARY_LOAD` each table. History copies cannot be rebuilt: their archived rows are only in a copy of the right cut. |

The function's own refusals (privileges, directory, a file already there) are
in [Functions](../reference/functions.md#duckdb_backup_begin).

## Not available yet {#not-yet}

- A backup of a source while it takes writes (the copy at one point, the
  binary log up to XtraBackup's point saved with it, applied at restore).
- CLONE of the copy with `CLONE INSTANCE`.
- XtraBackup taking and restoring the copy itself, in one command.
- Point-in-time recovery with `mysqlbinlog` replay, tested with history
  tables.

They are planned in DWL#14. Until then, a new replica with history tables is
built from a backup taken with the procedure above.
