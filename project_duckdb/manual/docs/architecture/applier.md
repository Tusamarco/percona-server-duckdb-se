# Binlog applier

The binlog applier keeps every DuckDB copy current. It runs inside the
plugin, reads the server's own binary log after each InnoDB commit, and
applies the changes of loaded tables to the DuckDB repository in batches,
each committed in one DuckDB transaction together with the binary log
position it reaches. This page describes how the applier works and what it
guarantees: the server settings it depends on, how it is woken up, how it
reads, filters, decodes and collapses changes, how batches are formed and
committed, how large transactions and out-of-memory conditions are handled,
how the applied position makes recovery exact, and how queries wait for it.
DDL statements are covered in [DDL refresh](ddl-refresh.md).

## Overview

The applier uses only public server interfaces: a transaction observer to
learn about commits, the server's binary log file reader, and the in-tree
binary log event library (`libs/mysql/binlog/event`) to parse events. It
needs no replication channel and no replica.

Three plugin threads do the work:

| Thread | Role |
|---|---|
| Reader | Reads the binary log, decodes the row events of loaded tables, detects purges, collapses changes per primary key and fills a batch. Handles DDL statements, large transactions and replicated history requests. |
| Committer | Writes the batch the reader hands over and commits it in one DuckDB transaction, with the applied position. At most one batch is in flight. |
| Refresh worker | Rebuilds copies after DDL, one at a time, while the reader goes on with the other tables ([DDL refresh](ddl-refresh.md)). |

Each thread has its own DuckDB connection, and every DuckDB call runs on the
plugin's executor pool, never on a MySQL session thread
([Executor pool and sessions](executor.md)). The reader thread is visible in
`performance_schema.threads` as `thread/duckdb/binlog_reader`.

```mermaid
flowchart LR
    S[Client session] -->|COMMIT| M[InnoDB commit<br/>+ binary log]
    M -->|after_commit| R
    subgraph Applier
      R[Reader thread<br/>read, decode, filter,<br/>purge tag, collapse] -->|batch| C[Committer thread<br/>one DuckDB transaction<br/>+ applied position]
      R -->|rebuild after DDL| W[Refresh worker<br/>internal SECONDARY_LOAD]
    end
    B[(Binary log files)] --> R
    C --> L[(repository.duckdb)]
    W --> L
```

## Required server settings

The copies follow the binary log only, so the binary log must carry every
change in full, in commit order, and identify each transaction.
`ALTER TABLE ... SECONDARY_LOAD` checks these settings and refuses the load
if one is missing. They stay required after the load.

| Setting | Required value | Why |
|---|---|---|
| `log_bin` | ON | The binary log is the only source of changes. Without it the applier stays in the state `idle: binary log disabled` and loads are refused. |
| `binlog_format` | ROW | A change logged as a statement cannot be applied exactly to a columnar copy. |
| `binlog_row_image` | FULL | A partial row image leaves some columns unknown; applying it would set them to NULL. |
| `binlog_row_metadata` | FULL | The Table_map events must carry column names, signedness, character sets, ENUM and SET elements and the primary key. |
| `gtid_mode` (with `enforce_gtid_consistency`) | ON | Each transaction is identified by its GTID; the purge tag is a GTID tag; the applied GTID is stored with the position. |
| `binlog_order_commits` | ON | The observer is then called in binary log order after the InnoDB commit, so the applier never reads past what InnoDB has committed. |
| `sync_binlog` | 1 for tables with `retain_history` | After an operating system crash the binary log must not miss transactions InnoDB committed. History copies hold rows that exist nowhere else. |
| `innodb_flush_log_at_trx_commit` | 1 for tables with `retain_history` | After an operating system crash InnoDB must not miss transactions the binary log, and so the copy, has. |
| `binlog_encryption` | OFF | Encrypted binary logs are not supported in this version. |

Recommended:

- `innodb_flush_log_at_trx_commit = 1` and `sync_binlog = 1` for every
  table (checked only for history tables): with both, InnoDB never loses a
  transaction the copy has.
- `binlog_expire_logs_seconds` of at least one day. When automatic purge is
  on and the value is lower, the plugin logs a warning at startup and
  `SECONDARY_LOAD` returns one: binary logs the applier has not read yet
  could be purged while it is stopped.
- `binlog_row_value_options` left empty. A partial JSON update cannot be
  applied (see [Row image checks](#row-image-checks)).

`binlog_transaction_compression = ON` is supported: the applier decompresses
transaction payload events as the replica applier does.

```ini
[mysqld]
log_bin                        = binlog
binlog_format                  = ROW
binlog_row_image               = FULL
binlog_row_metadata            = FULL
gtid_mode                      = ON
enforce_gtid_consistency       = ON
binlog_order_commits           = ON
sync_binlog                    = 1
innodb_flush_log_at_trx_commit = 1
binlog_encryption              = OFF
binlog_expire_logs_seconds     = 604800
```

See the MySQL Reference Manual for
[binary logging options](https://dev.mysql.com/doc/refman/9.7/en/replication-options-binary-log.html)
and [GTID options](https://dev.mysql.com/doc/refman/9.7/en/replication-options-gtids.html),
and [Server configuration](../config/server.md) for the complete setup.

**What happens when a setting changes later.**

- A session that writes to a table with a copy with `sql_log_bin = 0`,
  `binlog_format` STATEMENT or MIXED, or `binlog_row_image` MINIMAL or
  NOBLOB is refused by the `duckdb_guard` plugin before anything changes
  ([FULL scope guard](guard.md)). The replication applier and the plugin's
  own sessions are not checked.
- `binlog_order_commits` set to OFF stops the applier at its next batch,
  with the reason. Set it back to ON, then `SET GLOBAL duckdb_enable = OFF`
  and `ON`: the applier resumes from its applied position.
- `sync_binlog` other than 1 writes a warning to the error log.
- While history copies exist, `duckdb_guard` refuses `SET GLOBAL` /
  `PERSIST` of `sync_binlog` or `innodb_flush_log_at_trx_commit` to
  anything but 1, and a server started with other values stops writes
  (`super_read_only`, on a replica `STOP REPLICA IO_THREAD`) until the DBA
  fixes them ([Durability of history copies](../config/server.md#history-copies)).
- `binlog_row_metadata` other than FULL stops the applier at the first
  Table_map of a loaded table it cannot decode ("column names missing from
  the binary log (binlog_row_metadata=FULL is required)").
- A change that reaches the applier anyway in a form it cannot apply (from
  a source with other settings, on a replica) makes that copy stale; the
  applier goes on with the other tables.

**Durability.** A crash of mysqld alone loses nothing whatever the settings.
After an operating system crash or power loss the copy matches InnoDB only
if both logs are durable: with `sync_binlog` other than 1 the copy can keep
transactions InnoDB rolled back, and with `innodb_flush_log_at_trx_commit`
other than 1 InnoDB can lose transactions the copy has. With such settings,
reload classic copies after an operating system crash. History tables
require both settings, and the plugin keeps them so (see above).

## Wake-up: the after_commit notification

The plugin registers a transaction observer (`Trans_observer`, the interface
semi-synchronous replication uses). The server calls its `after_commit`
hook after the InnoDB commit of each transaction, with the binary log file
and position of that transaction. With `binlog_order_commits = ON` the
server commits a group in InnoDB and then calls `after_commit` for each
transaction in binary log order. The hook only records the position as the
last committed one and wakes the reader; it never affects the commit.

The reader reads up to the last committed position and no further, so
**DuckDB never shows a transaction before InnoDB does**.

The hook also records, for each connection that has sent a query to DuckDB,
the position of its last commit. Queries use it to read their own writes
(see [Freshness for queries](#freshness-for-queries)).

!!! note "Why not after_sync"
    The `after_sync` hook runs after the binary log is synced and before the
    InnoDB commit. A reader woken there could apply a transaction to DuckDB
    before InnoDB makes it visible. With semi-synchronous replication in
    AFTER_SYNC mode that gap lasts until a replica acknowledges, which can
    take seconds. `after_commit` has no such gap. With semi-synchronous
    replication (AFTER_SYNC) a transaction therefore reaches DuckDB after
    the replica's acknowledgement.

**At start.** At server startup the reader waits until the server is
operating: `gtid_executed` is completed from the binary logs only after
the binary log opens, and the check that the binary log is the one the
copies follow ([Another binary log](#binary-log-retention-and-gaps)) needs
the complete set. When the reader starts, it takes the current end of the
binary log as committed. At server startup this is exact: crash recovery has
committed every transaction in the binary log before. When the applier is
started at runtime (`duckdb_enable` OFF then ON, or
`duckdb_apply_start_position`), a transaction that is between its binary
log sync and its InnoDB commit at that very moment can be read before
InnoDB shows it. Later reads wait for `after_commit` again.

## The reader

The reader reads the binary log files with the server's own
`Binlog_file_reader` (checksums verified), from its position up to the last
committed position, and follows rotations to the next file. It needs no
replication channel. It handles the events as follows:

| Event | What the reader does |
|---|---|
| Format description | Records how the following events are encoded (checksums). |
| GTID (tagged or not) | Starts a new transaction: its GTID, its tag, its original commit timestamp (the archive time of purged rows) and its immediate commit timestamp on this server (for the lag). |
| Table_map | Decodes the table description, for loaded tables only. |
| Write, Update, Delete rows | Decodes the rows and adds them to the transaction's changes. |
| Partial update rows (partial JSON) | Marks the copy stale (see [Row image checks](#row-image-checks)). |
| Query: `BEGIN`, `SAVEPOINT`, `ROLLBACK TO` | Nothing (they do not end the transaction). |
| Query: `COMMIT` / `ROLLBACK` | Ends the transaction, keeping or discarding its changes. |
| Query: DDL | Brings the copies in line ([DDL refresh](ddl-refresh.md)). |
| Query: DML logged as text | Marks the copies it writes stale; the transaction goes on. |
| XID | Ends the transaction (commit). |
| Transaction payload (compressed) | Decompresses it and handles each inner event. |
| XA prepare | If the XA transaction changes loaded tables, the applier stops: XA transactions are not supported yet. |

Rows written by the plugin to `__duckdb.history_requests` are replicated
history requests; the reader applies them when their transaction ends
([History requests](history-requests.md)).

### Table map and row decoding

With `binlog_row_metadata = FULL`, each Table_map event carries the column
names, signedness, character sets, ENUM and SET elements and primary key of
the table. The reader builds a table description from it and keeps it in a
cache by table id and the exact bytes it was decoded from, so the same
Table_map is not decoded again in each transaction. A Table_map without
column names, ENUM / SET elements or primary key stops the applier with the
reason.

The row decoder (`duckdb_row_decoder`) reads each row image straight from
the event buffer and produces values in the form the load stores, so a row
applied from the binary log is identical to the same row loaded from
InnoDB:

- text converted to UTF-8, plus MySQL's sort weight for collations DuckDB
  cannot compare (stored in a hidden `__w_<column>` column,
  see [Collations and MySQL functions](collations.md));
- ENUM and SET as their string value plus the index or bitmask (hidden
  `__n_<column>` column);
- DATE as days, DATETIME and TIMESTAMP as microseconds (TIMESTAMP in UTC),
  TIME as signed microseconds, DECIMAL exactly, YEAR and BIT as numbers;
- JSON as the text MySQL prints for it, converted with the server's own
  code;
- spatial types as SRID plus WKB.

### Filtering of loaded tables

The reader works only for tables that have a usable copy:

- A Table_map of a table without a copy, or whose copy is stale or waiting
  for a refresh, is ignored, and so are its row events.
- Row events at or before the copy's load position are skipped: the load
  already contains them. The load position is recorded in the registry
  (`LOAD_BINLOG_FILE`, `LOAD_BINLOG_POSITION` in
  [`INFORMATION_SCHEMA.DUCKDB_TABLES`](../reference/information-schema.md)).
- When a batch is committed, the changes of a table unloaded, marked stale
  or loaded again since they were read are skipped (a copy loaded again
  already contains them).
- A transaction that changes no loaded table only moves the position.

### Row image checks

Before applying a row event the reader checks that it can be applied
exactly. Two cases make the copy stale instead of applying a wrong row;
the error log says why and `duckdb_apply_ddl_failures` grows, and the
applier goes on with the other tables:

- a partial row image (`binlog_row_image` MINIMAL or NOBLOB in the writing
  session): some columns are unknown;
- a partial JSON update (`binlog_row_value_options = PARTIAL_JSON`): only
  the changed part of the value is logged.

The same happens to the tables written by a DML statement logged as text
(`binlog_format` STATEMENT or MIXED in the writing session). On this server
the guard refuses such writes; these cases come from a replication source
with other settings.

## Purge detection: archive marks instead of deletes

History tables (`"retain_history": true`) keep rows that are purged from
InnoDB. A purge is a transaction whose GTID carries the fixed tag
`duckdb_avoid_purge`:

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM orders_h WHERE created_at < '2025-01-01';
SET gtid_next = 'AUTOMATIC';
```

When the reader reads the GTID event it checks the tag. In a tagged
transaction, a delete on a history table becomes an **archive mark**: the
row stays in DuckDB with `__archived_at` set to the original commit time of
the purge (on a replica, the commit time on the source). Queries in LIVE
scope skip archived rows; FULL scope reads them
([History, purge and scope](../using/history.md)).

- The tag belongs to that one transaction: `gtid_next` is a session
  variable and each transaction has its own GTID in the binary log, so
  deletes by other sessions at the same time stay deletes.
- On a classic table a tagged delete is a plain delete.
- A plain delete on a history table removes only the live row; archived
  rows with the same key stay.
- An UPDATE is applied as an update, also in a tagged transaction.
- A key purged and inserted again gives one archived row and one live row
  with the same key.
- The tag is not configurable. Setting it needs the server's
  `TRANSACTION_GTID_TAG` privilege, and it replicates with the transaction,
  so every replica archives the same rows.

Counters: [`duckdb_apply_purge_transactions`](../reference/status.md#duckdb_apply_purge_transactions)
and [`duckdb_apply_archived_rows`](../reference/status.md#duckdb_apply_archived_rows).

## Collapse per primary key

Within a transaction, and then within a batch, the changes of each table are
collapsed per primary key (`duckdb_changes`): only the net effect of the
change set on each key is written. The key is the exact bytes of the primary
key columns (a type byte, then the value; strings with their length), so two
rows have the same key exactly when their key columns hold the same values.
For DOUBLE keys, -0 and 0 are the same key, as in InnoDB.

For each key the applier keeps what happens to the row that existed before
the change set (kept, deleted or archived), the final live row, if any, and
the rows inserted and then purged within the change set.

| Changes to one key in a batch | Written to DuckDB |
|---|---|
| insert, then updates | one insert of the final row |
| insert, then delete | nothing |
| insert, then purge (history table) | one insert with `__archived_at` set |
| updates of an existing row | delete of the old row, insert of the final row |
| delete of an existing row | delete of the live row |
| purge of an existing row (history table) | archive mark on the live row |
| purge of an existing row, then insert of the same key | archive mark, then insert of the new live row |

A batch of transactions that change the same rows many times therefore
writes each row once.
[`duckdb_apply_changes`](../reference/status.md#duckdb_apply_changes)
counts the net changes after collapsing, against
[`duckdb_apply_rows_decoded`](../reference/status.md#duckdb_apply_rows_decoded).

## Batches

A DuckDB commit is expensive, so the applier never commits one source
transaction at a time: it merges many committed transactions into a batch
and commits the batch in one DuckDB transaction. Batch boundaries are always
at transaction boundaries, so a source transaction that changes several
tables stays atomic in DuckDB.

The reader hands the batch over to the committer at the first of these
events:

- the batch holds `duckdb_apply_batch_max_trx` transactions that changed
  loaded tables (times the current scale, see below);
- the batch holds `duckdb_apply_batch_max_rows` row changes (times the
  scale);
- `duckdb_apply_batch_max_delay_ms` have passed since its first change, when
  the applier is caught up;
- the next transaction would take it past `duckdb_apply_batch_max_bytes`;
- a session waits for the applier: a query reading its own writes, a resync
  of a history table, a history request (the batch is handed over at once);
- something must come after it in order: a DDL on a loaded table, a large
  transaction, a replicated history request, a table loaded again, a stop;
- the batch holds only a new position (transactions on tables without a
  copy): it is committed within 60 seconds, or at once when a session waits.

| Variable | Default | Range |
|---|---|---|
| [`duckdb_apply_batch_max_trx`](../reference/variables.md#duckdb_apply_batch_max_trx) | 1000 | 1 to 1,000,000 |
| [`duckdb_apply_batch_max_rows`](../reference/variables.md#duckdb_apply_batch_max_rows) | 100000 | 1000 to 100,000,000 |
| [`duckdb_apply_batch_max_delay_ms`](../reference/variables.md#duckdb_apply_batch_max_delay_ms) | 1000 | 10 to 60000 |
| [`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes) | 1 GiB | 0 (no cap) to 64 GiB |

All four are dynamic and take effect for the next batch.
`duckdb_apply_batch_max_delay_ms` sets the lag floor when the applier is
caught up: about that delay plus one commit.

### Adaptive batch size while behind

The applier is behind when the binary log holds committed transactions it
has not read yet. Then the delay would close batches long before they reach
their size, and every batch pays a DuckDB commit. So, while behind:

- a batch closes on size only (or after 16 times the delay, so DuckDB still
  moves on when the backlog grows slowly);
- after each batch that closed on size, the transaction and row limits
  double, up to 16 times the configured values.

As soon as the reader has nothing left to read, the configured limits and
delay apply again. [`duckdb_apply_batch_scale`](../reference/status.md#duckdb_apply_batch_scale)
shows the current factor: 1 when caught up, up to 16 while behind. The
defaults can therefore stay small (fresh data when caught up). Raise the
limits only when
[`duckdb_apply_lag_bytes`](../reference/status.md#duckdb_apply_lag_bytes)
keeps growing although the scale stays at 16.

### Byte cap

The transaction and row limits count rows, not bytes: 100,000 rows of a few
columns take a few megabytes, 100,000 rows with large TEXT or JSON values
can take gigabytes, and while behind the limits grow 16 times.
`duckdb_apply_batch_max_bytes` bounds the memory of a batch whatever the
rows:

1. The reader adds an estimate of each change as it decodes it (the row's
   values and the strings they own, plus the change entry). The estimate
   is not reduced when a later change of the same key replaces an earlier
   one, so it only overestimates.
2. When the batch plus the next transaction would pass the cap, the reader
   counts both exactly, walking the collapsed changes.
3. If the exact count is above 90% of the cap, the batch is handed over
   before the transaction is added; otherwise the reader goes on.

A single transaction larger than the cap is applied in pieces of about that
size (see [Large transactions](#large-transactions)). The cap does not grow
while the applier is behind; 0 removes it.

The applier holds at most two batches in memory: one being committed and
one being read. Plan mysqld's memory as about the InnoDB buffer pool, plus
`duckdb_memory_limit`, plus twice the cap.
[`duckdb_apply_batch_memory_max`](../reference/status.md#duckdb_apply_batch_memory_max)
shows the largest batch so far and
[`duckdb_apply_batches_closed_by_bytes`](../reference/status.md#duckdb_apply_batches_closed_by_bytes)
how many batches and pieces the cap closed. See also
[Resources](../config/resources.md).

## The committer and the read/commit overlap

When a batch is ready, the reader waits until the previous batch is
committed (one batch in flight at most), gives the batch to the committer
and starts filling a new one. The committer commits while the reader reads
and decodes the next batch, so reading and committing overlap. Batches are
committed one at a time, in binary log order.

The committer writes a batch in one DuckDB transaction:

1. It takes the repository's apply lock (unloads, load swaps and registry
   updates take the same lock, so a table is never written after its
   unload) and begins a DuckDB transaction.
2. For each table of the batch, skipping tables unloaded, stale or loaded
   again since their changes were read:
    - the keys whose old row is deleted go into a temporary table, and one
      `DELETE` removes those rows (on history tables only live rows,
      `__archived_at IS NULL`);
    - the keys whose old row is archived get one `UPDATE` that sets
      `__archived_at`;
    - both statements find their rows with a join on those keys. When the
      leftmost column of the primary key is an integer and the batch has at
      most 16 distinct values in it, they also filter on those values
      (`IN (...)`), so DuckDB reads only the row groups that can hold
      them: this helps when a batch touches a few tenants or warehouses
      out of many (since 2026-12-28; the join still decides which rows
      match);
    - the new rows (live rows, and rows inserted and purged in the batch)
      are appended with the DuckDB Appender, with their hidden weight and
      ENUM / SET index columns.
3. It writes the applied position (binary log file, position, GTID) in the
   same transaction and commits.
4. It registers the binary log file of the new position with the server
   (see [Binary log retention](#binary-log-retention-and-gaps)), moves the
   applied position in memory, and wakes the reader and every session
   waiting for the applier.

```mermaid
sequenceDiagram
    participant R as Reader
    participant C as Committer
    participant D as DuckDB
    R->>R: read and collapse batch N
    R->>C: hand over batch N
    par
        C->>D: BEGIN, deletes, archive marks, appends
        C->>D: applied position, COMMIT
    and
        R->>R: read and collapse batch N+1
    end
    C-->>R: batch N committed
    R->>C: hand over batch N+1
```

DuckDB parallelizes the work of each commit with its own threads
(`duckdb_threads`). In practice the commit, and above all its checkpoints,
is the limit of the applier's throughput, not reading:
[`duckdb_apply_time_wait_commit_us`](../reference/status.md#duckdb_apply_time_wait_commit_us)
growing about as fast as the wall clock during a catch-up says so.
Checkpoints are tuned with `duckdb_checkpoint_threshold`
([Resource governance](resources.md)).

The time split is visible in
[`duckdb_apply_time_read_us`](../reference/status.md#duckdb_apply_time_read_us),
[`duckdb_apply_time_write_us`](../reference/status.md#duckdb_apply_time_write_us)
and [`duckdb_apply_time_commit_us`](../reference/status.md#duckdb_apply_time_commit_us);
since reading and committing overlap, these times can add up to more than
the wall clock. [`duckdb_apply_last_batch`](../reference/status.md#duckdb_apply_last_batch)
shows the last batch as `transactions,rows,milliseconds`.

!!! note "Why not parallel workers as in replication"
    The replica applier (`replica_parallel_workers`) gains from many small
    commits in parallel, which suits InnoDB, where a commit is cheap. In
    DuckDB a commit writes the WAL and from time to time a checkpoint, and
    it is the most expensive step of the applier: parallel small commits
    would multiply it. The applier keeps the part that fits, independent
    work beside one ordered commit, in the reader / committer overlap.

## Large transactions

A transaction with more row changes than `duckdb_apply_batch_max_rows` (the
configured value, not scaled), or whose exact size reaches about
`duckdb_apply_batch_max_bytes`, is not held whole in memory. It is applied
in pieces inside one DuckDB transaction:

1. At the first piece, the pending batch is committed on its own (batches
   end at transaction boundaries), and the reader opens a DuckDB
   transaction on its own connection. The transaction holds the apply lock
   until it ends.
2. Each piece is collapsed on its own and written, relative to the rows
   already written in the open DuckDB transaction.
3. At the end of the source transaction the reader writes the last piece
   and the applied position, and commits.

A `ROLLBACK` in the binary log rolls the DuckDB transaction back. An error,
a gap or a stop also rolls it back; the transaction is read again from its
start the next time, since the applied position is still before it.

The pieces stay in one DuckDB transaction, which DuckDB holds in memory
until it commits: the byte cap bounds the applier's own memory, not
DuckDB's. If DuckDB runs out of memory before the commit, see
[Out of memory](#out-of-memory).

Counters: [`duckdb_apply_large_transactions`](../reference/status.md#duckdb_apply_large_transactions)
and [`duckdb_apply_pieces`](../reference/status.md#duckdb_apply_pieces).
The error log notes each large transaction and how many rows it wrote.

## The applied position: exactly once after a crash

The applied position is a row of the plugin's table
`lake.__mysql.applied_position` (binary log file, position, GTID, time). It
is written **in the same DuckDB transaction as the data of each batch**, and
of each large transaction. Therefore:

- a batch is in DuckDB whole or not at all;
- the position stored is exactly the end of the last batch committed;
- after a crash or a stop, the reader resumes from that position: committed
  transactions are never applied twice, and transactions read but not
  committed are read again.

On its first start, without a stored position, the reader starts at the
earliest load position of the loaded tables, or at the current end of the
binary log. When transactions change no loaded table, only the position
moves; it is committed at most once a minute (each commit writes to the
repository file), or at once when a session waits for it.

| Status variable | Meaning |
|---|---|
| [`duckdb_applied_file`](../reference/status.md#duckdb_applied_file), [`duckdb_applied_position`](../reference/status.md#duckdb_applied_position), [`duckdb_applied_gtid`](../reference/status.md#duckdb_applied_gtid) | What DuckDB contains. |
| [`duckdb_apply_reader_file`](../reference/status.md#duckdb_apply_reader_file), [`duckdb_apply_reader_position`](../reference/status.md#duckdb_apply_reader_position) | Where the reader has read to (the end of the last transaction read). |
| [`duckdb_apply_last_gtid`](../reference/status.md#duckdb_apply_last_gtid) | The last transaction read. |

Because the position is inside the repository file, a copy of the lake
taken with mysqld stopped, or with `duckdb_enable = OFF`, always carries a
position that matches its data ([Storage](storage.md)).

## Out of memory

The applier shares `duckdb_memory_limit` with the queries. When heavy
queries hold the memory, a commit can fail because DuckDB cannot allocate.
That is not the batch's fault, so the applier waits and tries again instead
of stopping.

**A batch.** DuckDB rolls the transaction back; the batch is unchanged in
the committer's memory. The committer waits 1, 2, 4, 8 and 16 seconds, then
every 30 seconds, and commits the same batch again until it fits.

**A large transaction.** DuckDB rolls back all its pieces. The batch before
it was committed first, so the applied position is the start of the
transaction. The reader waits with the same steps and reads the whole
transaction again from its start.

Meanwhile:

- [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
  is `waiting for DuckDB memory (retry N in S s): <DuckDB error>`, for a
  large transaction `... large transaction <gtid>: <DuckDB error>`
  ([`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code) 7);
- each retry writes a warning to the error log and counts in
  [`duckdb_apply_out_of_memory_retries`](../reference/status.md#duckdb_apply_out_of_memory_retries);
- the copies fall behind (`APPLY_LAG_SECONDS` in `DUCKDB_TABLES`).

Nothing is lost or applied twice: data and applied position commit
together. `SET GLOBAL duckdb_enable = OFF` ends the wait; at the next start
the applier reads the batch again from the applied position. A transaction
that can never fit keeps the applier waiting: raise `duckdb_memory_limit`
(the next retry then succeeds), or lower what the queries take
(`duckdb_max_concurrent_queries`). Any other commit error stops the applier
in `error:` state. See [Resource governance](resources.md).

## Binary log retention and gaps

**Retention.** After each commit, the applier registers the binary log file
of its applied position with the server as a file being read, as a
replica's dump thread is. The server then never purges that file nor any
later one: `PURGE BINARY LOGS` stops there with warning 1867 ("file ... was
not purged because it was being read by 1 thread(s)"), and binary log
expiry stops there too. The protection moves forward with the applied
position. It holds while the applier runs, also when it waits in `error:`
state, so a lagging or failed applier keeps its binary logs, like a
connected replica. To free them anyway, `SET GLOBAL duckdb_enable = OFF`:
nothing is protected while the applier is stopped, and a purge then makes a
gap.

**Gaps.** The reader detects binary logs it needed that are gone: the file
of its position is no longer in the index at start, a file was purged
while it read it, or the sequence numbers jump between two files. If no
loaded table needs the missing range (every copy was loaded after it),
nothing is lost: an information note, and the reader goes on. Otherwise the
error log names the tables that may miss changes, and
[`duckdb_apply_gap_action`](../reference/variables.md#duckdb_apply_gap_action)
decides:

| Value | Behavior |
|---|---|
| `STOP` (default) | The applier stops in `error:` state with the tables named. |
| `FIRST_AVAILABLE` | A warning, and the applier continues at the first available binary log. |

In both cases the named tables must be reloaded:

```sql
ALTER TABLE shop.orders SECONDARY_UNLOAD;     -- each named classic table
ALTER TABLE shop.orders SECONDARY_LOAD;
ALTER TABLE shop.orders_h SECONDARY_LOAD;     -- each named history table: resync, history kept
SET GLOBAL duckdb_apply_start_position = 'FIRST';  -- after STOP: restart the applier
```

**Binary logs reset.** If the binary logs were reset
(`RESET BINARY LOGS AND GTIDS`) while copies were loaded, the applied
position is after the end of the new binary log. At its next start the
applier stops with "the applied position ... is after the end of the binary log (binary logs
reset?)". `SET GLOBAL duckdb_apply_start_position = 'FIRST'` is then
accepted; the copies that changed before the reset must be reloaded.

**Another binary log.** At start the applier also checks that the binary
log is the one the copies follow: the last applied GTID must be in
`gtid_executed`, and the applied position must be inside its file. After a
CLONE, InnoDB restored without its copies, or a reset with `gtid_purged`
set back, the file names can match while the contents differ; reading by
name would apply unrelated events. The applier stops with an error instead;
`'FIRST'` is accepted as after a reset, and every load position is
forgotten.

See [Troubleshooting](../operations/troubleshooting.md) for the procedures.

## duckdb_apply_start_position

[`duckdb_apply_start_position`](../reference/variables.md#duckdb_apply_start_position)
is a command, not a setting. Setting it restarts the applier at a new
position, which becomes the applied position:

| Value | New position |
|---|---|
| `FIRST` | The start of the first binary log in the index. |
| `CURRENT` | The current end of the binary log. |
| a binary log name, as in `SHOW BINARY LOGS` | The start of that file (a transaction boundary). |

The applier commits its pending batch, stops, checks the position and
stores it, then starts again. A position before the applied position is
refused, because the transactions in between would be applied twice. After
a binary log reset the check does not apply, and the load positions that
belong to the old binary log are cleared (they would make the applier skip
changes of the new log). The statement returns a warning listing the loaded
tables that may be behind InnoDB and need a reload; the error log records
the same. The variable stays empty afterwards and is not persisted. It is
refused while the lake is closed (`duckdb_enable = OFF`).

```sql
SET GLOBAL duckdb_apply_start_position = 'binlog.000042';
SHOW WARNINGS;   -- loaded tables that may be behind InnoDB (reload them): ...
```

## Applier states

[`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
gives the state as text and
[`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code)
as a number, for alerts:

| Code | State | Meaning |
|---|---|---|
| 0 | `idle` | Everything read is committed in DuckDB, the batch in flight included. |
| 1 | `reading` | Reading and decoding the binary log. |
| 2 | `waiting to commit` | Nothing new to read; the pending batch waits for its deadline (`duckdb_apply_batch_max_delay_ms`). |
| 3 | `committing` | Nothing new to read; the last batch is being committed. |
| 4 | `refreshing db.t` | The reader itself brings a copy in line after a DDL (a change in place, an attribute update). |
| 5 | `error: <reason>` | Stopped on an error; it waits until `duckdb_enable` is set OFF or the server stops. |
| 6 | `stopped`, `stopped: binary log closed`, `waiting for the binary log`, `idle: binary log disabled` | Not running: `duckdb_enable = OFF`, shutdown, the binary log not open yet at startup, or `log_bin` OFF. |
| 7 | `waiting for DuckDB memory (retry N in S s): ...` | A commit ran out of memory; the applier retries. |

`idle` does not mean that rebuilds after DDL are done: they run on the
refresh worker ([`duckdb_apply_refresh_queue`](../reference/status.md#duckdb_apply_refresh_queue)
and the `STATE` column of `DUCKDB_TABLES` show them).

```mermaid
stateDiagram-v2
    [*] --> idle
    idle --> reading: after_commit
    reading --> reading: batch handed over
    reading --> waiting_to_commit: end of binary log, batch pending
    waiting_to_commit --> committing: delay reached or a session waits
    reading --> committing: end of binary log, batch in flight
    committing --> idle: batch committed
    reading --> waiting_for_memory: out of memory
    committing --> waiting_for_memory: out of memory
    waiting_for_memory --> reading: retry succeeded
    reading --> error: unrecoverable error
    error --> stopped: duckdb_enable = OFF
    idle --> stopped: duckdb_enable = OFF
    stopped --> idle: duckdb_enable = ON
```

## Freshness for queries

Propagation is asynchronous: a query in DuckDB sees the data up to the last
applied transaction. To let a session read its own writes,
[`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied)
(session, default ON, also a `SET_VAR` hint) makes an offloaded query wait
until the applier has applied the connection's last commit:

- The target is the binary log position of the connection's last commit,
  recorded by the `after_commit` hook. At the connection's first offloaded
  query, the current end of the binary log is taken, so writes made before
  it are covered too.
- The wait asks the reader to hand its pending batch over at once, and ends
  when the committer has committed it.
- It lasts at most
  [`duckdb_offload_wait_timeout_ms`](../reference/variables.md#duckdb_offload_wait_timeout_ms)
  (default 5000); then the query runs on InnoDB (refusal `applier_behind`).
  If the applier is not running, the query runs on InnoDB at once (refusal
  `applier_not_running`).
- A statement that can run only in DuckDB (a history table under
  `duckdb_history_scope = FULL`) waits without that limit, since InnoDB has
  no archived rows to offer; `KILL QUERY` and `max_execution_time` stop it.

While it waits, `SHOW PROCESSLIST` shows `Waiting for the DuckDB binlog
applier: the session's last commit` and the Performance Schema stage is
`stage/duckdb/waiting for applier` ([Performance Schema stages](../reference/stages.md)).
Counters: [`duckdb_offload_waits`](../reference/status.md#duckdb_offload_waits)
and [`duckdb_offload_wait_timeouts`](../reference/status.md#duckdb_offload_wait_timeouts).

Snapshot isolation across statements is not an issue: MySQL never offloads
a statement inside a multi-statement transaction.

The lag is visible as:

- [`duckdb_apply_lag_seconds`](../reference/status.md#duckdb_apply_lag_seconds):
  the age of the oldest transaction committed in MySQL and not yet in
  DuckDB (0 when everything is applied), like `Seconds_Behind_Source`;
- [`duckdb_apply_lag_bytes`](../reference/status.md#duckdb_apply_lag_bytes):
  the binary log between the applied position and its end, across files;
- `APPLY_LAG_SECONDS` per table in
  [`INFORMATION_SCHEMA.DUCKDB_TABLES`](../reference/information-schema.md):
  0 when the table has nothing pending, even while the applier commits
  other tables. The binary log not read yet counts for every table, so the
  value is never lower than the real lag.

## Crash safety

The applier is designed so that killing mysqld at any moment leaves a
correct copy after the restart. When the lake opens, DuckDB replays its WAL
(the commits since the last checkpoint); then the reader resumes from the
applied position stored in the repository.

The plugin has crash points at each step that matters. In a debug build an
MTR test arms one with a debug keyword, mysqld is killed there with SIGKILL
(as `kill -9` would), restarted, and the test checks that the copy equals
InnoDB and that the applied position never goes back:

| Crash point | Where | MTR test |
|---|---|---|
| `duckdb_crash_batch_read` | batch read, before its DuckDB transaction | `crash_applier` |
| `duckdb_crash_batch_written` | rows written, applied position not yet | `crash_applier` |
| `duckdb_crash_batch_position` | applied position written, before COMMIT | `crash_applier` |
| `duckdb_crash_batch_committed` | just after COMMIT, before the in-memory state moves | `crash_applier` |
| `duckdb_crash_large_piece` | a large transaction, after a piece | `crash_applier` |
| `duckdb_crash_load_t1`, `duckdb_crash_load_between`, `duckdb_crash_load_t2` | a load or a refresh after DDL: in its first transaction, between its two transactions, in its second | `crash_load` |
| `duckdb_crash_refresh_queued` | a refresh recorded, not yet queued | `crash_load` |
| `duckdb_crash_in_place` | a column change in place, before its COMMIT | `crash_load` |
| `duckdb_crash_history_request` | a history request applied, before its COMMIT | `crash_history` |

In release builds the crash points are empty. After a crash:

- a batch or large transaction is in DuckDB whole or not at all, and never
  twice;
- a load interrupted by the crash leaves no copy: its build table
  (`<table>__duckdb_build`) is dropped when the lake opens;
- a refresh after DDL interrupted by the crash runs again at the restart,
  once the server accepts internal statements.

`SELECT duckdb_check_copy('db.table')` compares a copy with InnoDB row by
row ([Functions](../reference/functions.md)); run it on the tables that
matter once `DUCKDB_TABLES` shows them `LOADED`.

## Monitoring the applier

| What | Where |
|---|---|
| State | [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state), [`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code) |
| Lag | [`duckdb_apply_lag_seconds`](../reference/status.md#duckdb_apply_lag_seconds), [`duckdb_apply_lag_bytes`](../reference/status.md#duckdb_apply_lag_bytes), `DUCKDB_TABLES.APPLY_LAG_SECONDS` |
| Positions | [`duckdb_applied_file`](../reference/status.md#duckdb_applied_file) and [`duckdb_applied_position`](../reference/status.md#duckdb_applied_position) against [`duckdb_apply_reader_file`](../reference/status.md#duckdb_apply_reader_file) and [`duckdb_apply_reader_position`](../reference/status.md#duckdb_apply_reader_position) |
| Volume | [`duckdb_apply_transactions_read`](../reference/status.md#duckdb_apply_transactions_read), [`duckdb_apply_row_events_read`](../reference/status.md#duckdb_apply_row_events_read), [`duckdb_apply_rows_decoded`](../reference/status.md#duckdb_apply_rows_decoded), [`duckdb_apply_changes`](../reference/status.md#duckdb_apply_changes), [`duckdb_apply_batches`](../reference/status.md#duckdb_apply_batches), [`duckdb_apply_rows_written`](../reference/status.md#duckdb_apply_rows_written), `DUCKDB_TABLES.APPLIED_ROWS` |
| Batches | [`duckdb_apply_batch_scale`](../reference/status.md#duckdb_apply_batch_scale), [`duckdb_apply_last_batch`](../reference/status.md#duckdb_apply_last_batch), [`duckdb_apply_batch_memory_max`](../reference/status.md#duckdb_apply_batch_memory_max), [`duckdb_apply_batches_closed_by_bytes`](../reference/status.md#duckdb_apply_batches_closed_by_bytes) |
| Time | [`duckdb_apply_time_read_us`](../reference/status.md#duckdb_apply_time_read_us), [`duckdb_apply_time_write_us`](../reference/status.md#duckdb_apply_time_write_us), [`duckdb_apply_time_commit_us`](../reference/status.md#duckdb_apply_time_commit_us), [`duckdb_apply_time_wait_commit_us`](../reference/status.md#duckdb_apply_time_wait_commit_us) |
| Memory | [`duckdb_apply_out_of_memory_retries`](../reference/status.md#duckdb_apply_out_of_memory_retries), [`duckdb_memory_used_bytes`](../reference/status.md#duckdb_memory_used_bytes), [`duckdb_wal_bytes`](../reference/status.md#duckdb_wal_bytes) |

[`duckdb_apply_debug_log`](../reference/variables.md#duckdb_apply_debug_log)
`= ON` writes one error log line per collapsed change (at most 100 per
transaction) and per table of each batch, with DuckDB row counts (a testing
aid; needs `log_error_verbosity = 3`). See [Monitoring](../operations/monitoring.md)
and [Observability](observability.md).
