# Executor pool and sessions

This page describes the threads that run DuckDB inside `mysqld`: why DuckDB
never runs on a MySQL connection thread, how the executor pool works, how
`KILL QUERY` and `max_execution_time` interrupt DuckDB, how an offloaded
query uses a pool thread, and the internal server sessions the plugin opens
to run SQL on its own.

## Why DuckDB never runs on connection threads

DuckDB plans and binds statements recursively on the thread that calls it.
A MySQL connection thread has a small stack (`thread_stack`), which deep
DuckDB plans can overflow, and a stack overflow stops the whole server.
The plugin therefore runs every DuckDB call on threads it owns, with a
stack size of its own:

- **Executor threads** run DuckDB C API calls only. They have no `THD` and
  never call MySQL code.
- **The caller's thread** (a connection thread, the binlog reader, the
  committer) keeps all MySQL work: reading InnoDB, converting values,
  sending rows, raising errors with `my_error()`.

The caller hands a task to the pool and waits for it. Each DuckDB
operation of a session gets its own DuckDB connection (`Lake::connect()`),
used only through the pool.

## The pool

| Setting | Meaning |
|---|---|
| [`duckdb_executor_threads`](../reference/variables.md#duckdb_executor_threads) | Number of executor threads. 0 (the default) means one per CPU available; otherwise 1 to the CPUs available. Dynamic. |
| [`duckdb_executor_stack_size`](../reference/variables.md#duckdb_executor_stack_size) | Stack size of each executor thread, 2 MiB to 64 MiB, default 8 MiB. Read only. The binlog reader's threads use the same stack size. |

"CPUs available" is the smaller of the CPU affinity and the cgroup CPU
quota, counted at startup ([Resource governance](resources.md)). A value
above it in the configuration file is lowered at startup with warnings; a
`SET GLOBAL` above it is refused.

How the pool works:

- The pool starts when the repository opens and stops when it closes
  (`duckdb_enable = OFF`, shutdown). Tasks still queued when it stops are
  cancelled.
- Tasks wait in one first-in, first-out queue. A free thread takes the
  next task, runs it and marks it done; the caller, which waited on it,
  continues.
- `SET GLOBAL duckdb_executor_threads` resizes a running pool: new threads
  start at once, extra threads exit after their current task. While the
  repository is closed, the new value is used at the next open.
- An exception thrown inside a task is caught and logged on the executor
  thread; the task then reports an error to its caller. It never leaves the
  thread.
- The threads appear in the Performance Schema as `thread/duckdb/executor`
  (`performance_schema.threads`).

DuckDB's own worker threads, sized by
[`duckdb_threads`](../reference/variables.md#duckdb_threads), do the
parallel work of a query. The executor thread is the thread that calls
DuckDB and waits for the result of that call.

Status variables:

| Status variable | Meaning |
|---|---|
| [`duckdb_executor_threads_busy`](../reference/status.md#duckdb_executor_threads_busy) | Executor threads running a task now |
| [`duckdb_executor_queue_length`](../reference/status.md#duckdb_executor_queue_length) | Tasks waiting for a free executor thread now |
| [`duckdb_executor_tasks`](../reference/status.md#duckdb_executor_tasks) | Tasks run since startup |
| [`duckdb_executor_queue_waits`](../reference/status.md#duckdb_executor_queue_waits) | Tasks that waited more than 1 ms for a free thread |
| [`duckdb_executor_queue_wait_us`](../reference/status.md#duckdb_executor_queue_wait_us) | Total time of those waits, in microseconds |

A growing `duckdb_executor_queue_waits` means more DuckDB calls want to run
at once than there are executor threads.

## How an offloaded query uses an executor thread

An offloaded query is a series of DuckDB calls, each one a task on the
pool:

1. **Prepare.** During optimization the generated SQL is prepared in
   DuckDB. A bind error becomes a refusal, before anything is sent to the
   client.
2. **Admission.** The query waits for a free place among
   [`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries),
   in its lane ([Resource governance](resources.md)). This wait holds no
   executor thread.
3. **Start and first chunk.** Still during optimization, DuckDB starts the
   query in streaming mode and the first chunk of rows is fetched. This is
   where DuckDB runs the blocking parts of the plan (hash join builds,
   aggregations, sorts), so this task holds an executor thread for most of
   the query's computing time.
4. **Remaining chunks.** In the executor function, each further chunk is
   one task. Between two chunks the connection thread converts the values
   and sends the rows to the client; the executor thread is free meanwhile.
5. **Cleanup.** At the end of the statement, the result and the prepared
   statement are destroyed in one more task, which cannot be interrupted.

So the number of executor threads bounds how many queries can compute
their first rows at the same time; `duckdb_max_concurrent_queries` bounds
how many are admitted to compute at all. EXPLAIN runs DuckDB's `EXPLAIN` in
a task too ([EXPLAIN](../using/explain.md)).

## Interruption: KILL QUERY and max_execution_time

While a caller waits for its task, it checks every 100 ms whether its
session was killed (`KILL QUERY`, `KILL CONNECTION`, or the timeout of
[`max_execution_time`](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html)):

- a task still in the queue is removed and never runs;
- a running task is interrupted once with `duckdb_interrupt()`, which DuckDB
  allows from another thread; the caller then waits until the task ends,
  so no DuckDB call is left running for a statement that is gone.

For an offloaded query this gives MySQL's usual errors, with DuckDB's
message added: error 1317 (`ER_QUERY_INTERRUPTED`) after `KILL QUERY`, error
3024 (`ER_QUERY_TIMEOUT`) after `max_execution_time`. A query killed before
it started to send rows is not retried on InnoDB, even with
`use_secondary_engine = ON`: it ends with the error, as a killed InnoDB
query would. The wait for a query slot is interrupted the same way.

Cleanup tasks (rolling back, destroying an appender or a result) are not
interruptible: they must run even after a kill.

Tasks of the binlog applier and of the refresh worker belong to no client
session, so `KILL` does not reach them. They stop when the applier stops
(`duckdb_enable = OFF`, shutdown).

A `SECONDARY_LOAD` runs on the client's connection thread: it reads InnoDB
there and hands the DuckDB writes to the pool. It checks for a kill between
rows, so `KILL QUERY` stops it and the load fails.

## The repository cannot close under a running operation

Each DuckDB connection holds a shared lock on the repository for its life;
opening and closing the repository take that lock exclusively. Closing
(`duckdb_enable = OFF`, shutdown) therefore waits until every connection
in use is released: offloaded queries already running finish, and no
DuckDB call ever runs on a closed instance.

## Internal sessions

Some plugin work must run SQL inside the server itself, as a user would.
The plugin opens internal sessions through the server's session service
(`srv_session` and `command_service`):

| Work | Statement run in the internal session |
|---|---|
| Rebuild of a copy after a DDL, on the binlog reader or the refresh worker ([DDL refresh](ddl-refresh.md)) | `ALTER TABLE ... SECONDARY_LOAD` |
| `duckdb_check_copy()` (compare a copy with InnoDB) | `ALTER TABLE ... SECONDARY_LOAD` in check mode |
| A history request: translating its `WHERE` with MySQL's semantics ([History requests](history-requests.md)) | The request's query, with the calling user's privileges |
| A replicated history request | The writes that put the request into the binary log |

Properties of an internal session:

- **Privileges.** It runs with the privileges of the replication applier
  without `PRIVILEGE_CHECKS_USER` (all privileges). The one exception is the
  translation of a history request, which runs with the calling account's
  security context and active roles, so whatever the user's `WHERE` reads
  is checked against that account.
- **Not logged.** It sets `sql_log_bin = 0`: nothing it does is written to
  the binary log, replicated, or given a GTID. The exception is a
  replicated history request, which is logged on purpose, as row events
  (`binlog_format = ROW`, `binlog_row_image = FULL`).
- **Audited.** Auditing is turned on for the session, so `duckdb_guard`,
  and any other audit plugin, sees its statements.
- **Read-only servers.** The guard lets these statements pass `read_only`
  and `super_read_only`, as the replication applier does: they write only
  to DuckDB. A refresh therefore works on a replica.
- **Availability.** The server accepts internal sessions only once it is
  ready for connections. A refresh interrupted by a restart runs again
  then.
- **Threads.** A thread must be attached to the session service before it
  opens a session, once for its whole life. The binlog reader and the
  refresh worker attach at their start; `duckdb_check_copy()` and history
  requests run their internal session on a short-lived thread of their own.
