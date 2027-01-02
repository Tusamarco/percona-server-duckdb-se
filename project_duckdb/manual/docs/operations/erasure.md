# Erasure requests

A history copy keeps rows that InnoDB no longer has. When a person's data
must be erased (a legal erasure request, for example under the GDPR), it
must go from the live rows, from the archived rows and from every other
place where the plugin keeps a copy of it. This page gives the procedure,
step by step. The MTR test `history_erasure_rpl` runs it on a source and a
replica and checks the lake files byte by byte.

## Where the data is

| Place | What keeps the data | How it goes |
|---|---|---|
| Live rows | InnoDB and the copy | A plain `DELETE` by the application (not tagged `duckdb_avoid_purge`) |
| Archived rows | The history copy only | [`duckdb_history_delete`](../reference/functions.md#duckdb_history_delete) with `duckdb_history_undo = OFF` |
| Undo of earlier requests | Rows marked by a pending delete, old values kept by a pending update | [`duckdb_history_undo_purge`](../reference/functions.md#duckdb_history_undo_purge) |
| The request log | The statement of each request: the values an `UPDATE` wrote, the literals of a `WHERE` | [`duckdb_history_redact`](../reference/functions.md#duckdb_history_redact) |
| The lake file | Deleted rows keep their bytes in the file's blocks until DuckDB reuses them | [`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake) |
| Outside the lake | Binary and relay logs, backups, export files | See [Outside the lake](#outside-the-lake) |

## Before: name the subject by a key

The request log keeps each statement as written, so the erasure names the
subject by a key or an identifier (`customer = 4711`), never by a name or
an e-mail address. The same holds for any history request: a request
whose statement holds personal data must be redacted later.

## The procedure

The example erases customer 4711 from `shop.orders_h`, a table with
`retain_history`, on a source and its replicas. Run it on the source, with
an account that has `DUCKDB_HISTORY_ADMIN` and `DELETE` on the table.

1. **The live rows.** The application deletes them with a plain `DELETE`.
   A tagged one would archive them instead.

    ```sql
    DELETE FROM shop.orders_h WHERE customer = 4711;
    ```

2. **The archived rows: what is left.** Nothing changes.

    ```sql
    SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE customer = 4711', FALSE);
    ```

3. **Delete them without undo, on every server.** With
   `duckdb_history_undo = OFF` the rows are deleted at once, even on a
   table with `history_undo_days`; the third argument replicates the
   request to every server with a copy.

    ```sql
    SET SESSION duckdb_history_undo = OFF;
    SELECT duckdb_history_delete('DELETE FROM shop.orders_h WHERE customer = 4711', FALSE, TRUE);
    -- request 14: 2 rows deleted (replicated); undo skipped (session: duckdb_history_undo = OFF)
    SET SESSION duckdb_history_undo = ON;
    ```

    This cannot be undone: only a backup brings the rows back.

4. **Earlier requests that can still be undone.** A pending `UPDATE` keeps
   the old values of the rows it changed, and a pending `DELETE` keeps its
   rows, marked (step 3 skips marked rows: they are already gone for
   queries). On every server (undo and request ids are per server), list
   the pending requests on the table, review their statements, and make
   final those that may have touched the subject:

    ```sql
    SELECT ID, KIND, REQUESTED_AT, STATEMENT
      FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS
     WHERE TABLE_SCHEMA = 'shop' AND TABLE_NAME = 'orders_h'
       AND STATE = 'done' AND UNDO_UNTIL IS NOT NULL;
    SELECT duckdb_history_undo_purge(12);
    ```

    Making a request final ends its undo for all its rows, not only the
    subject's. Without this step the data goes when the window ends (at
    most [`duckdb_history_undo_max_retention_days`](../reference/variables.md#duckdb_history_undo_max_retention_days)).

5. **The request log.** Redact the requests whose statements hold the
   subject's data, for example an earlier correction of the subject's
   address. A replicated request is redacted on every server at once (on
   the source); a local request on each server where it ran:

    ```sql
    SELECT duckdb_history_redact(12, TRUE);
    -- request 12 redacted (replicated): its statement is no longer kept here,
    -- on the other servers or in __duckdb.history_requests; request 15 records
    -- the redaction
    ```

    The erasure request of step 3 names only the key; redact it too if the
    key itself identifies the person outside the database.

6. **Check.** Nothing of the subject in either scope:

    ```sql
    SELECT duckdb_history_count('DELETE FROM shop.orders_h WHERE customer = 4711', TRUE);  -- 0
    SET SESSION use_secondary_engine = FORCED, duckdb_history_scope = FULL;
    SELECT COUNT(*) FROM shop.orders_h WHERE customer = 4711;                              -- 0
    ```

7. **The lake file, on every server.** A deleted row stays in the file's
   blocks until DuckDB writes over them; the compaction copies only the
   visible rows into a new file and removes the old one.

    ```sql
    SELECT duckdb_compact_lake();
    ```

    The repository is closed while it runs: LIVE queries run on InnoDB,
    FULL queries fail, the applier waits (see
    [`duckdb_compact_lake`](../reference/functions.md#duckdb_compact_lake)).
    Plan it in a quiet period; several erasures can share one compaction.

## Outside the lake {#outside-the-lake}

The plugin cannot erase what it does not own:

- **Binary logs and relay logs** hold the row images of the subject's
  inserts, updates and purges, and the statements of replicated requests
  (a redaction adds one more copy of the redacted row, in its before-image).
  They go when they expire
  ([`binlog_expire_logs_seconds`](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html#sysvar_binlog_expire_logs_seconds))
  or with `PURGE BINARY LOGS`, once every replica and the applier have read
  them (the applier keeps the logs it has not applied).
- **Backups** (`duckdb_backup_begin` copies, binary log segments,
  XtraBackup, CLONE) and **export files** (`duckdb_export`) taken before
  keep the rows. A [`duckdb_history_restore`](backup.md#history-restore)
  or [`duckdb_history_import`](import-export.md#history-import) from one
  of them brings the rows back: repeat the erasure afterwards. The records
  of step 3 (`KIND = 'DELETE'`, `UNDO_MODE = 'skipped (session)'`) list the
  erasures to repeat.
- **InnoDB's own files** (undo and redo logs, free pages) follow MySQL's
  rules, as for any table.

## The audit trail

`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` keeps, on every server, who
did what and when: the erasure (`UNDO_MODE = skipped (session)`), the
requests made final (`STATE = final (purge)`) and the redactions
(`KIND = REDACT`, the statement naming the redacted request), while the
redacted statements read `(redacted)`. The error log also records each
request run without undo. See
[History requests](../using/history-requests.md).
