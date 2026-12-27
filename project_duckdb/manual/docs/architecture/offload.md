# Query offload

This page describes how a SELECT on tables with a DuckDB copy reaches DuckDB
and how its result comes back to the client: the MySQL secondary engine
framework we build on, the hooks the plugin installs, the translation of the
resolved query into DuckDB SQL, the execution on the plugin's executor
threads, the conversion of DuckDB values into MySQL rows, and the rules that
decide between running in DuckDB, falling back to InnoDB and returning an
error. What an offloaded query may contain is listed in
[SQL support](../using/sql-support.md); how to read the plan is in
[EXPLAIN](../using/explain.md).

The guiding rule is simple: a query that runs in DuckDB returns exactly what
InnoDB would return. Every construct is either translated exactly or refused
with a reason. A refusal is never a different answer: depending on the scope
and on `use_secondary_engine`, the query then runs on InnoDB or fails with
the reason.

## The secondary engine framework

MySQL has a framework for secondary engines: a table declared with
`SECONDARY_ENGINE = duckdb` and loaded with `ALTER TABLE ... SECONDARY_LOAD`
becomes a candidate for queries in that engine. The server decides when to
try the secondary engine; the engine supplies hooks on its `handlerton`. The
framework provides the hooks only; the translation into DuckDB SQL and its
execution are entirely the plugin's work (`storage/duckdb/duckdb_offload*.cc`).

The server tries the secondary engine when all of this holds:

- `use_secondary_engine` is `ON` (the default) or `FORCED`. With `OFF` the
  query always runs on InnoDB (see the
  [server system variables](https://dev.mysql.com/doc/refman/9.7/en/server-system-variables.html)).
- The statement is not part of a multi-statement transaction. MySQL never
  uses a secondary engine after `BEGIN` / `START TRANSACTION` or with
  `autocommit = 0`.
- Every table in the query has `SECONDARY_ENGINE = duckdb` and a loaded
  copy. With `FORCED`, a table without a copy is the server's error 3889.

With `ON`, the query must also be expensive enough. MySQL first plans the
query for InnoDB; our pre-prepare hook then accepts it as a candidate when
either rule holds:

1. The estimated cost of the InnoDB plan is above
   `secondary_engine_cost_threshold` (server variable, default 100000).
2. The InnoDB plan reads a loaded table of at least
   [`duckdb_offload_min_rows`](../reference/variables.md#duckdb_offload_min_rows)
   rows (default 1,000,000) by a full table scan, a full index scan or a
   non-unique index lookup. InnoDB's row estimates for those access methods
   come from sampled index statistics and can be far too low, so the cost
   alone would keep large scans on InnoDB. Primary key and unique lookups and
   index ranges keep MySQL's estimate. `duckdb_offload_min_rows = 0`
   disables this rule.

With `FORCED` both rules are skipped: the query runs in DuckDB or fails with
the reason. Statements that the server can run only in a secondary engine
(the [FULL scope guard](guard.md) marks history reads this way, and MySQL
itself does so for `CUBE` and `GROUPING SETS`) behave as `FORCED`.

When neither rule holds, the optimizer trace shows
`secondary_engine_not_used` with the cost and the threshold; when rule 2
selects the query, it shows `duckdb_offload_candidate` with the table.

## The hooks

`install_offload_hooks()` (`duckdb_offload.cc`) sets these members of the
handlerton:

| Hook | What we do there |
|---|---|
| `secondary_engine_pre_prepare_hook` | The cost and table-size rules above. The lake must be open. |
| `prepare_secondary_engine` | Creates the per-statement context (`OffloadContext`), turns off semi-join materialization for the secondary plan (its temporary table does not exist in DuckDB), and asks for no constant tables and no subquery evaluated during optimization, because the handler cannot read rows. |
| `optimize_secondary_engine` | Translates the query, waits for freshness, prepares the DuckDB statement, waits for a query slot, starts the statement and fetches its first chunk, then installs the executor. |
| `compare_secondary_engine_cost` | Accepts the server's own plan comparison: DuckDB plans the SQL itself, so the server's join order is not used. |
| `find_secondary_engine_offload_fail_reason` | Returns the refusal reason, which the server shows when a `FORCED` (or secondary-only) statement did not run in DuckDB. |
| `close_connection` | Forgets the connection's state (last commit position, guard marks). |

The engine sets three flags in `secondary_engine_flags`:
`SUPPORTS_HASH_JOIN`, `SUPPORTS_NESTED_LOOP_JOIN` and
`USE_EXTERNAL_EXECUTOR`. The last one tells the server that the engine
executes the statement itself: the server builds no iterators for it. Our
optimize hook sets `JOIN::override_executor_func` on every query block of
the statement to `execute_offloaded()`; the first call runs the whole
statement, including every block of a set operation.

## From the client to DuckDB and back

```mermaid
sequenceDiagram
    autonumber
    participant C as Client
    participant O as MySQL optimizer
    participant P as Plugin hooks
    participant X as Executor thread
    participant D as DuckDB

    C->>O: SELECT ...
    O->>O: plan for InnoDB (cost)
    O->>P: pre_prepare(): cost or large scan?
    alt not a candidate
        P-->>O: false, InnoDB runs the query
    else candidate
        O->>P: prepare(): per-statement context
        O->>O: prepare and optimize again for the secondary engine
        O->>P: optimize()
        P->>P: translate the query block into DuckDB SQL, or refuse
        P->>P: wait for the session's last commit (own writes visible)
        P->>X: prepare the SQL (a bind error is a refusal)
        P->>P: wait for a query slot (lanes)
        P->>X: start the statement, fetch the first chunk
        X->>D: execute: scans, joins, aggregates, sorts
        alt refused, or error before the first chunk
            P-->>O: error 3877 with the reason
            O->>O: ON: run on InnoDB. FORCED: return the error
        else ready
            P->>O: override_executor_func = execute_offloaded
            O->>P: execute_offloaded()
            loop every chunk
                P->>X: fetch the next chunk
                X->>D: next rows
                P->>C: convert each value, send each row
            end
        end
    end
```

The sections below follow the steps of the diagram.

## Translation: the allow list

The optimize hook builds a `Generator` (`duckdb_offload_internal.h`) and
walks the resolved query, never its text: the select list, the FROM clause
with its joins and semi-joins, WHERE, GROUP BY (with ROLLUP, CUBE and
GROUPING SETS), HAVING, window definitions, ORDER BY, LIMIT and OFFSET,
subqueries, derived tables and set operations. Every item must be one the
generator knows how to translate exactly. Anything it does not understand
is refused with a reason; there is no "best effort" translation.

The translator is split across four files:

| File | What it translates |
|---|---|
| `duckdb_offload_blocks.cc` | Query blocks, FROM lists, joins, semi-joins and anti-joins, conditions and multiple equalities, subqueries (correlated ones as `LATERAL`), derived tables, set operations, and `Generator::generate()` itself. |
| `duckdb_offload_functions.cc` | Comparisons, arithmetic (exact DECIMAL division, checked unsigned arithmetic), temporal functions and `DATE_FORMAT`, `CAST`, aggregates, window functions, `GROUP_CONCAT`. |
| `duckdb_offload_literals.cc` | Constants printed as typed DuckDB literals. Prepared statement parameters, stored program variables and user variables are printed with their current value at each execution. |
| `duckdb_offload_strings.cc` | Collations: how each string compares in DuckDB, PAD SPACE keys, weight keys, the ENUM and SET index columns, grouped string values. See [Collations and MySQL functions](collations.md). |

Some details of the generated SQL:

- Each base table is read as `lake."<schema>"."<table>"` (the repository is
  attached as `lake`, see [Storage](storage.md)).
- In `LIVE` scope a history table is read through
  `(SELECT * FROM lake... WHERE "__archived_at" IS NULL)`, so archived rows
  are filtered on the table itself wherever it sits in the join. In `FULL`
  scope the filter is left out. See [FULL scope guard](guard.md).
- MySQL's NULL ordering is written out (`NULLS FIRST` ascending,
  `NULLS LAST` descending).
- Each select-list value is cast to the DuckDB type that matches the MySQL
  result type, so the executor knows how to read it back (the `Kind` of the
  column: integer, unsigned, double, DECIMAL as text, string, binary, date,
  datetime, timestamp, BIT, TIME).
- Where DuckDB has no exact equivalent of a MySQL behavior, the SQL calls
  MySQL's own code registered in DuckDB as scalar functions
  (`mysql_like()`, `mysql_weight()`, `mysql_locate()`,
  `mysql_str_to_date()`, `mysql_local_time()`, `mysql_group_concat_cut()`,
  `mysql_warning()`); see [Collations and MySQL functions](collations.md).

The generator also refuses a statement before looking at its items when:

- it is not a SELECT (`unsupported_statement`): INSERT ... SELECT,
  CREATE TABLE ... SELECT and subqueries inside DML run on InnoDB;
- `sql_mode` has `PAD_CHAR_TO_FULL_LENGTH` (the copy stores CHAR values
  without trailing spaces);
- the scope is `FULL` and the user lacks `DUCKDB_HISTORY_READER`
  (`history_scope_full_without_privilege`; the scope can be inherited from
  the global value, so the privilege is checked again at query time);
- the session already wrote in its open transaction
  (`written_in_transaction`): DuckDB would not see its uncommitted rows;
- a table of the query has no usable copy: not loaded or stale
  (`not_loaded`), being rebuilt after a DDL (`table_refreshing`, see
  [DDL refresh](ddl-refresh.md)), or changed by a forced history request
  (`diverged`).

Every refusal reason, with its meaning, is listed in
[Refusal reasons](../reference/refusals.md).

## Freshness: a session reads its own writes

The copy is kept current asynchronously by the [binlog applier](applier.md).
To let a session read its own writes, the plugin registers a transaction
observer whose `after_commit` callback records the binary log position of
each connection's last commit. When
[`duckdb_offload_wait_applied`](../reference/variables.md#duckdb_offload_wait_applied)
is `ON` (the default), the optimize hook waits until the applier has
committed that position in DuckDB:

- A connection's first offloaded query does not know the connection's
  earlier commits, so it waits for the end of the binary log at that moment
  and keeps that position until a commit of the connection moves it.
- [`duckdb_import`](../reference/functions.md) writes its chunks through
  an internal session, whose commits the callback does not record for the
  caller; when the import ends (done or stopped), the caller's position
  moves to the end of the binary log, so its next query waits for the
  imported rows too.
- The wait lasts at most
  [`duckdb_offload_wait_timeout_ms`](../reference/variables.md#duckdb_offload_wait_timeout_ms)
  (default 5000). On timeout the query is refused (`applier_behind`) and
  runs on InnoDB with `ON`. A stopped applier is `applier_not_running`.
- A statement that can run only in DuckDB (a history table read under
  `FULL` scope) waits without that limit, because InnoDB has no answer to
  give; `KILL QUERY` and `max_execution_time` stop it.
- The wait shows its progress in `SHOW PROCESSLIST` and in the
  Performance Schema stages ([stages](../reference/stages.md)). The status
  variables [`duckdb_offload_waits`](../reference/status.md#duckdb_offload_waits)
  and [`duckdb_offload_wait_timeouts`](../reference/status.md#duckdb_offload_wait_timeouts)
  count the waits and the timeouts.

## Execution on the executor pool

DuckDB plans and binds statements recursively on the calling thread, which
would overflow the small stack of MySQL connection threads. The plugin
therefore never calls DuckDB on a MySQL thread: every DuckDB call runs on a
thread of the plugin's own pool, with its own stack size
([`duckdb_executor_threads`](../reference/variables.md#duckdb_executor_threads),
[`duckdb_executor_stack_size`](../reference/variables.md#duckdb_executor_stack_size)).
The connection thread hands each call to the pool and waits for it; a
`KILL` of the session drops a queued call and interrupts a running one. See
[Executor pool and sessions](executor.md).

In the optimize hook, after the translation:

1. **Prepare.** `Lake::connect()` gives the statement a DuckDB connection,
   and the SQL is prepared there. A DuckDB bind error (types MySQL accepts
   but DuckDB does not) is a refusal, before anything is sent to the client.
2. **Admission.** The statement waits for a slot: at most
   [`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries)
   statements compute in DuckDB at once, in a short lane or a heavy lane.
   See [Resource governance](resources.md). A statement killed while it
   waits ends with the interrupted error.
3. **First run or first chunk.** The statement starts in DuckDB here, still
   during optimization:
    - Most statements start streaming, and their first chunk is fetched.
      DuckDB runs the blocking parts of the plan (hash join builds,
      aggregates, sorts) before it returns a first chunk.
    - Statements that need a check over the whole result run to the end,
      materialized: DECIMAL results declared above 38 digits, grouped
      strings checked with `duckdb_grouped_spelling = STRICT`, and unsigned
      subtraction checked for range. Their result is kept and sent later.

Only when all of this succeeded does the hook install
`execute_offloaded()` as the executor. From then on the server marks the
statement as executed and cannot retry it on InnoDB.

## Result conversion

`execute_offloaded()` replaces MySQL's executor for the statement:

- It builds one value holder per visible select-list item, typed like the
  result metadata the server has already sent to the client (with GROUP BY
  these can be temporary-table columns; for a set operation, the result
  columns).
- It sends the first chunk, if one was fetched during optimization, then
  fetches the rest chunk by chunk on the executor thread. The result is
  streamed, never materialized (except the first-run cases above).
- Before reading a chunk it checks that each DuckDB vector has the type the
  SQL cast it to, so a mismatch is an error, never a wrong read.
- Each value is converted to the MySQL type of its item: DECIMAL from its
  exact text, strings from UTF-8 to the item's character set, TIMESTAMP
  from the stored UTC instant to the session time zone, BIT as
  `ceil(n/8)` bytes, TIME from signed microseconds, YEAR zero-filled to
  four digits as `Field_year` sends it.
- Each row goes through MySQL's own result path (`Query_result::send_data`),
  so the client receives the same protocol and types as from InnoDB. The
  client cannot tell which engine answered, except by the time it took.

At the end, the warnings recorded during the run are pushed to the session
(see below), and
[`duckdb_offload_queries`](../reference/status.md#duckdb_offload_queries)
and [`duckdb_offload_time_us`](../reference/status.md#duckdb_offload_time_us)
are updated.

## Fallback rules

A refusal or an error before the first row is sent ends the optimize hook
with error 3877 (`ER_SECONDARY_ENGINE_PLUGIN`, text
`the DuckDB secondary engine cannot run this query: <reason>`). What happens
next depends on the statement:

| Situation | Result |
|---|---|
| `use_secondary_engine = ON`, `LIVE` scope (or no history table) | The server runs the query again on InnoDB. The answer is the same, since a `LIVE` query sees the same rows on both engines. |
| `use_secondary_engine = FORCED` | The client gets error 3877 with the reason. |
| A history table read under `FULL` scope | The statement is secondary-only (marked by the [guard](guard.md)): the client gets the error with the reason, never an InnoDB answer, which would miss the archived rows. |
| `KILL QUERY` or `max_execution_time` while waiting or computing | The interrupted error (1317, or 3024 for `max_execution_time`). The statement is never retried on InnoDB, where it would run to the end. |
| A scalar subquery returning more than one row | MySQL's error 1242, with DuckDB's message appended. InnoDB would give the same error. |
| An error after rows were sent | The statement ends with the error. It cannot be retried. |

Every refusal increments
[`duckdb_offload_refused`](../reference/status.md#duckdb_offload_refused)
and sets
[`duckdb_offload_last_refusal`](../reference/status.md#duckdb_offload_last_refusal);
the optimizer trace has a `duckdb_offload` object with `refused` (or, for an
offloaded query, `sql`).

### Errors in the first chunk

Starting the statement and fetching its first chunk during optimization
moves the most likely runtime failures before the first row: out of memory
in DuckDB or a full temporary disk happen in the blocking operators, which
run before the first chunk. Such an error is a refusal, so with `ON` InnoDB
answers instead. An out-of-memory error is reported with the configured
[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit) and
what to change, and counted in
[`duckdb_offload_out_of_memory`](../reference/status.md#duckdb_offload_out_of_memory).

### DuckDB errors with a MySQL equivalent

When DuckDB fails with an error MySQL also has, the client gets MySQL's
code with DuckDB's message appended: 1242 for a scalar subquery with more
than one row, 1317 for `KILL QUERY`, 3024 for `max_execution_time`. Other
DuckDB errors during execution are error 3877 with `DuckDB error: ...`.

## Results MySQL and DuckDB compute differently

Three behaviors have their own session variable, settable also with a
`SET_VAR` [optimizer hint](https://dev.mysql.com/doc/refman/9.7/en/optimizer-hints.html)
on Percona Server ([SET_VAR on Percona Server and MySQL](../using/queries.md#set_var-on-percona-server-and-mysql)).

### DECIMAL results above 38 digits

MySQL declares DECIMAL results up to 65 digits; DuckDB computes up to 38.
The generator computes such results as `DECIMAL(38, scale)`, exact while the
values fit. A statement where a value could exceed 38 digits runs first,
materialized, during optimization.
[`duckdb_decimal_overflow`](../reference/variables.md#duckdb_decimal_overflow)
decides what an overflow does:

| Value | Effect |
|---|---|
| `FALLBACK` (default) | Refusal (`decimal_overflow`): InnoDB answers with `ON`, an error with `FORCED`. |
| `ROUND` | The statement is translated and run again with fewer decimals (1, 2, 4, 8 ... fewer, down to none) until it fits, with a warning stating how many decimals were kept. If DuckDB's own arithmetic overflows (a SUM above 38 digits), it ends as `FALLBACK`. Each rerun is counted in [`duckdb_offload_decimal_reruns`](../reference/status.md#duckdb_offload_decimal_reruns). |
| `ERROR` | No first run: the statement streams as usual and fails with DuckDB's error, also with `ON`. |

### SUM and AVG of FLOAT and DOUBLE

DuckDB adds floating-point values in parallel, in no fixed order, so the
last digits can differ from InnoDB (which adds in row order) and between
runs.
[`duckdb_offload_float_aggregates`](../reference/variables.md#duckdb_offload_float_aggregates)
is `APPROXIMATE` by default (they run in DuckDB); `REFUSE` keeps them on
InnoDB (`sum_or_avg_of_float`). The same rule applies to the standard
deviation and variance functions.

### Grouped strings with several spellings

Under a `_ci` or PAD SPACE collation a group can hold values that are equal
but spelled differently (`'Paris'`, `'paris'`, `'paris '`). MySQL shows the
first one it meets, which depends on its plan.
[`duckdb_grouped_spelling`](../reference/variables.md#duckdb_grouped_spelling)
is `ANY` by default (DuckDB shows one of the spellings, equal under the
collation); `STRICT` adds a per-group check to the query, which runs first,
and a group with more than one stored spelling sends the query to InnoDB
(`grouped_string_value_in_join`). See
[Collations and MySQL functions](collations.md).

## MySQL warnings

Where MySQL computes a value with a warning (a date beyond year 9999, a
value `STR_TO_DATE` cannot parse, a `GROUP_CONCAT` cut at
`group_concat_max_len`), the query in DuckDB raises the same warning. The
functions the plugin registers in DuckDB record each warning under the
DuckDB connection running the statement (`mysql_warning()`); when the
statement has sent its rows, the plugin pushes them to the session with
MySQL's codes and texts, so `SHOW WARNINGS` and `@@warning_count` behave as
on InnoDB, up to `max_error_count`. The error log gets one Note per such
statement, visible with `log_error_verbosity = 3`.

Known differences: with several warnings their order can differ from
InnoDB's (DuckDB reads rows in parallel), and DuckDB raises a warning once
per row, where MySQL raises it each time its plan evaluates the expression.

## EXPLAIN

For `EXPLAIN` of an offloaded statement, the optimize hook translates and
prepares the SQL but does not run it, and adds two notes, read with
`SHOW WARNINGS`: `DuckDB SQL` (the generated SQL) and `DuckDB plan`
(DuckDB's own plan of that SQL, the one that runs). Long text is split in
numbered notes, because `SHOW WARNINGS` shows at most 512 bytes of a
message. The MySQL plan says `in secondary engine DUCKDB`; its lines are
MySQL's, while DuckDB makes its own plan, including the join order.
`EXPLAIN ANALYZE` is not available for secondary engines. An `EXPLAIN` of
an offloaded statement is counted in
[`duckdb_offload_explained`](../reference/status.md#duckdb_offload_explained).
See [EXPLAIN](../using/explain.md).

## Statement lifetime

The per-statement `OffloadContext` lives until the end of the statement. Its
destructor releases the DuckDB result and prepared statement on the
executor thread, frees the query slot and records the time the statement
held it, which later statements of the same shape use to choose their lane
([Resource governance](resources.md)).
