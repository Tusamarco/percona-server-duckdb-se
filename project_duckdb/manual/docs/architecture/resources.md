# Resource governance

DuckDB runs inside mysqld, next to InnoDB and the connection threads. This
page describes how the plugin bounds what DuckDB may take: memory, threads,
the number of offloaded queries that compute at the same time, and the
memory of the binlog applier's batches. It also describes what happens when
DuckDB runs out of memory, how the plugin counts the CPUs it may use, and
how DuckDB checkpoints its write-ahead log. The steps to configure these
settings are in [Resources (memory, CPUs, checkpoints)](../config/resources.md).

## The two mandatory limits

[`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit) and
[`duckdb_threads`](../reference/variables.md#duckdb_threads) have no
default on purpose. If one of them is missing, the plugin writes
`duckdb_memory_limit is not set; ... Plugin not loaded.` (or the same for
`duckdb_threads`) to the error log and the server starts without the
plugin. The plugin cannot guess how much of the machine the analytical work
may take away from InnoDB: we must say it.

| Variable | What it bounds | Range |
|---|---|---|
| `duckdb_memory_limit` | DuckDB's `memory_limit`: the buffer manager's limit for the whole embedded database (cached table blocks, operator state of every query, changes not yet checkpointed, the applier's commits) | at least 256 MiB |
| `duckdb_threads` | DuckDB's `threads`: the worker threads every query uses | 1 to the [CPUs available](#cpus-available) |

Both are global and dynamic. A new value is applied to DuckDB in the
variable's check callback (`SET memory_limit`, `SET threads`), so a value
DuckDB refuses is an error of the `SET GLOBAL` statement and the old value
stays. While the lake is closed (`duckdb_enable = OFF`) the value is used
at the next open. Both map to DuckDB settings described in the
[DuckDB configuration reference](https://duckdb.org/docs/stable/configuration/overview.html).

DuckDB has one memory limit for the whole database and no limit per query
or per connection, so the plugin cannot enforce an exact memory limit per
query. What uses memory in a query is operator state inside DuckDB (the
build side of hash joins, aggregates, sorts). Most of it spills to the
temporary directory ([`duckdb_tmp_path`](../reference/variables.md#duckdb_tmp_path),
by default `tmp/` under the lake directory) above the limit; what cannot
spill ends in an [out of memory](#out-of-memory) error. The plugin bounds
memory indirectly instead: through the number of queries that compute at
once ([query slots](#query-slots-and-lanes)) and the size of the applier's
batches ([batch memory cap](#batch-memory-cap)).

Results stream to the client chunk by chunk. A whole result is held in
memory only when the plugin must catch an error before the first row is
sent: the check of grouped values spelled differently
(`duckdb_grouped_spelling`), the check of unsigned subtraction, and DECIMAL
results above 38 digits with `duckdb_decimal_overflow` set to `FALLBACK` or
`ROUND`.

## Query slots and lanes

Many memory-heavy queries running together exceed `duckdb_memory_limit`,
spill, and then all of them slow down. The plugin therefore admits only
[`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries)
offloaded statements into DuckDB at the same time. The default, 0, means
max(2, CPUs available / 4). A statement holds its place from just before
DuckDB starts computing until the statement ends, sending rows included.
EXPLAIN takes no place.

So that short queries do not wait behind heavy ones, the places are split
into two lanes:

- [`duckdb_short_queries_reserved`](../reference/variables.md#duckdb_short_queries_reserved)
  places (default 1) are kept for short queries. The value used is at least
  1 and at most `duckdb_max_concurrent_queries - 1`; with a limit of 1
  there are no lanes.
- Heavy queries run in the other places: at most
  `duckdb_max_concurrent_queries - duckdb_short_queries_reserved` at once.
- Short queries run in any free place, so a short query never waits only
  because heavy queries are running.

With `duckdb_max_concurrent_queries = 4` and the default reservation, at
most 3 heavy queries run at once, and a fourth place is always open to a
short query.

The lane decides only who may start. Every running query uses all of
DuckDB's threads (`duckdb_threads`), so fewer heavy queries at once does not
mean less CPU for each of them. Measured on TPC-H SF10 with 16 concurrent
streams, keeping 1 place for short queries kept their times close to their
times alone and made the total run 7% longer; keeping half the places
doubled the total time, because the reserved places stayed idle while heavy
queries waited. Hence the default of 1.

```mermaid
flowchart LR
    Q[Offloaded statement] --> L{Lane?}
    L -->|short| S{Any place free?}
    L -->|heavy| H{Heavy places free<br/>and any place free?}
    S -->|yes| R[Runs in DuckDB]
    H -->|yes| R
    S -->|no| W1[Waits: short lane]
    H -->|no| W2[Waits: heavy lane]
    W1 --> S
    W2 --> H
    R --> E[Statement ends:<br/>place freed, time recorded]
```

### How the lane of a statement is chosen

The plugin chooses the lane once per statement, just before it asks for a
place, in this order:

1. **The hint or the session.**
   [`duckdb_query_lane`](../reference/variables.md#duckdb_query_lane) =
   `SHORT` or `HEAVY` decides. It is a session variable (its global value is
   the default of new sessions) and can be set for one statement with an
   [optimizer hint](https://dev.mysql.com/doc/refman/9.7/en/optimizer-hints.html)
   on Percona Server (on MySQL with `SET SESSION`, [SET_VAR on Percona Server and MySQL](../using/queries.md#set_var-on-percona-server-and-mysql)).
   No privilege is needed. The default, `AUTO`, goes on to the next rules.

    ```sql
    SELECT /*+ SET_VAR(duckdb_query_lane = SHORT) */ region, COUNT(*)
      FROM shop.orders GROUP BY region;
    ```

2. **Earlier runs of the same shape.** If the statement's shape ran in
   DuckDB before, it is short when the average time of those runs is below
   [`duckdb_short_query_time`](../reference/variables.md#duckdb_short_query_time)
   (default 500 ms), heavy otherwise. The shape is MySQL's statement digest
   (values replaced by `?`, so `BETWEEN 200 AND 4000` and `BETWEEN 100 AND
   3000` are the same shape) combined with the current database.
   Identifiers count as written. The time recorded is how long the statement
   held its place, from admission to the end of the statement; each new run
   counts for 30% of the average, so one unusual run moves the average, not
   the lane at once. A statement with no digest (digest disabled, or longer
   than `max_digest_length`) has no shape. Prepared statements have one.
3. **The InnoDB cost, for a first run.** With `use_secondary_engine = ON`,
   MySQL plans the statement for InnoDB first. The plugin keeps the cost of
   that plan, and a statement seen for the first time is short when that
   cost is below
   [`duckdb_short_query_cost`](../reference/variables.md#duckdb_short_query_cost).
   The default, 0, does not use the cost: the cost grows with the data
   (TPC-H short queries cost about 3 million at SF10 and about 30 million at
   SF100), so no value fits every server. Choose it from the costs of known
   short and heavy queries (`Last_query_cost` after the query ran with
   `use_secondary_engine = OFF`).
4. **Otherwise heavy.** With `use_secondary_engine = FORCED`, and in FULL
   scope, MySQL makes no InnoDB plan, so a first run has no cost and goes to
   the heavy lane. Its next runs have a recorded time.

The cost MySQL gives the plan it makes for DuckDB is not used: MySQL costs
the DuckDB tables as if they had no indexes, and the numbers bear no
relation to the time. DuckDB's own row estimates were measured as an
alternative and rejected: they predicted the time worse than the InnoDB
cost and need a second DuckDB planning per query.

On a busy server queries run slower, so a statement close to the limit (a
400 ms query with the 500 ms default) can move to the heavy lane while the
load lasts. This is the safe direction: a heavy query in the short lane
would slow every short query, a short query in the heavy lane slows only
itself. When it matters, raise `duckdb_short_query_time` or set
`duckdb_query_lane = SHORT` for that statement.

### The shape history

The average times are kept in memory, in a least recently used list bounded
by [`duckdb_lane_history_size`](../reference/variables.md#duckdb_lane_history_size)
bytes (default 1 MiB). The plugin counts what the list and its hash index
allocate: about 121 bytes per shape were measured, so 1 MiB holds about
8,600 shapes (malloc's own overhead comes on top). When the history is full
the least recently used shapes are dropped; lowering the variable drops
them at once. With 0 nothing is kept and the lane comes only from rule 1 and
rule 3. The history is per shape, not per text, and is never invalidated by
writes: a run time stays a good guide when rows change.

To turn the lanes off, `SET GLOBAL duckdb_query_lane = SHORT`: every new
session then takes any free place.

The optimizer trace shows the decision of each statement in a
`duckdb_lane` object: `lane`, `reason`, and when known `innodb_cost` and
`average_ms`. See [Observability](observability.md#optimizer-trace).

### Waiting for a place

A statement that cannot start waits, visibly:

- `SHOW PROCESSLIST` shows `Waiting to run in DuckDB: heavy lane, N of M
  heavy queries running (duckdb_max_concurrent_queries L, R kept for short
  queries)` or `Waiting to run in DuckDB: short lane, N of L queries running
  (duckdb_max_concurrent_queries)`.
- The Performance Schema stage is `stage/duckdb/waiting to run in DuckDB
  (heavy lane)` or `stage/duckdb/waiting to run in DuckDB (short lane)`.

`KILL QUERY` and `max_execution_time` end the wait with the usual error.
This also holds with `use_secondary_engine = ON`: a statement killed while
waiting ends there and never goes on to InnoDB.

The counters are status variables:
[`duckdb_queries_running`](../reference/status.md#duckdb_queries_running)
with `_short` and `_heavy`,
[`duckdb_queries_short`](../reference/status.md#duckdb_queries_short) and
[`duckdb_queries_heavy`](../reference/status.md#duckdb_queries_heavy)
(statements admitted per lane),
[`duckdb_query_waits`](../reference/status.md#duckdb_query_waits) and
[`duckdb_query_wait_us`](../reference/status.md#duckdb_query_wait_us)
with `_short` and `_heavy`, and the history counters
[`duckdb_lane_history_hits`](../reference/status.md#duckdb_lane_history_hits),
`_misses`, `_entries` and `_bytes`. Many waits with little spill
(`duckdb_temp_spill_bytes`) suggest raising `duckdb_max_concurrent_queries`;
short queries that wait suggest raising `duckdb_short_queries_reserved`.

The place in DuckDB is separate from the executor thread a query uses to
call DuckDB (see [Executor pool and sessions](executor.md)): an admitted
query holds one executor thread while DuckDB computes its first rows.

## Out of memory

Operators that cannot spill, or not entirely, make DuckDB fail when the
memory limit is reached. Measured cases include `COUNT(DISTINCT ...)` per
group, `GROUP_CONCAT`, and window functions; plain `GROUP BY` and sorts
spill. The plugin recognizes DuckDB's out-of-memory errors, also when DuckDB
wraps them in another error (at COMMIT it reports them as a transaction
error), and handles queries and the applier differently.

### Queries

A query that runs out of memory gets its own refusal reason, `out_of_memory`,
followed by DuckDB's first line:

```text
out_of_memory: DuckDB ran out of memory (duckdb_memory_limit = 1024 MB):
raise it, or run fewer heavy queries at once (duckdb_max_concurrent_queries,
duckdb_short_queries_reserved). <DuckDB's message>
```

- DuckDB runs the heavy parts of a query (joins, aggregates, sorts) before
  the first rows, during MySQL's optimization. An error there is a refusal
  like any other: with `use_secondary_engine = ON` InnoDB answers the query;
  with `FORCED`, and in FULL scope, the statement fails with the reason.
- After rows were sent to the client, the statement ends with the same text
  as an error.
- Each case counts in
  [`duckdb_offload_out_of_memory`](../reference/status.md#duckdb_offload_out_of_memory).
  Other DuckDB errors keep the reason `duckdb_execution: <DuckDB error>` (a
  full temporary disk, for example).

### The applier

The applier shares `duckdb_memory_limit` with the queries. When heavy
queries hold the memory and a batch commit fails for lack of it, the batch
is not at fault: DuckDB rolled the transaction back and the batch is
unchanged. The applier therefore does not stop. It waits and commits the
same batch again after 1, 2, 4, 8 and 16 seconds, then every 30 seconds,
until it fits. Meanwhile:

- [`duckdb_apply_reader_state`](../reference/status.md#duckdb_apply_reader_state)
  is `waiting for DuckDB memory (retry N in S s): <DuckDB error>` and
  [`duckdb_apply_reader_state_code`](../reference/status.md#duckdb_apply_reader_state_code)
  is 7;
- each retry writes a warning to the error log and counts in
  [`duckdb_apply_out_of_memory_retries`](../reference/status.md#duckdb_apply_out_of_memory_retries);
- the copies fall behind (`DUCKDB_TABLES.APPLY_LAG_SECONDS`).

Nothing is lost or applied twice: the data and the applied position commit
in the same DuckDB transaction. `duckdb_enable = OFF` and shutdown end the
wait, and at the next start the applier reads the batch again from the
applied position.

A source transaction larger than a batch is written in pieces inside one
DuckDB transaction, which DuckDB holds in memory until it commits. If that
transaction does not fit, DuckDB rolls it all back and the applier reads the
whole transaction again from its start after the same waits, with the state
`waiting for DuckDB memory (retry N in S s): large transaction <gtid>:
<DuckDB error>`. A transaction that can never fit keeps the applier waiting
until `duckdb_memory_limit` is raised (the next retry then succeeds) or the
queries take less memory. Any other commit error still stops the applier in
`error:` state. A refresh of a copy after DDL runs on the refresh worker and
is not retried this way: a refresh that fails leaves the copy `STALE`, with
the reason in the error log (see [DDL refresh](ddl-refresh.md)).

Retries that keep growing call for a larger `duckdb_memory_limit` or a lower
`duckdb_max_concurrent_queries`.

## CPUs available

The plugin counts the CPUs it may use once, at plugin initialization:

- the **CPU affinity**, the server's own count (`my_num_vcpus()`, as InnoDB
  uses it): cpusets, `taskset`, `docker --cpuset-cpus`, the Kubernetes
  static CPU manager;
- the **cgroup CPU quota**, rounded up (1.5 CPUs count as 2): cgroup v2
  `cpu.max` or v1 `cpu.cfs_quota_us` / `cpu.cfs_period_us`, the smallest
  quota of the server's cgroup and its parents (a quota can be set on a
  Kubernetes pod), as set by `docker --cpus`, Kubernetes CPU limits or
  systemd `CPUQuota`.

The CPUs available are the smaller of the two. The server's count reads
only the affinity, so in a container limited with `--cpus=4` on a 64-CPU
host the plugin sizes itself for 4 CPUs where the server's count says 64.
The quota applies whatever the server's `container_aware` setting says:
DuckDB reads the quota for its own defaults too, and the count only sizes
the plugin's defaults and limits. A quota changed while the server runs is
seen at the next start.

The count is used for:

| Use | Value |
|---|---|
| Upper limit of `duckdb_threads` and `duckdb_executor_threads` | the CPUs available |
| `duckdb_executor_threads = 0` (default) | one executor thread per CPU available |
| `duckdb_max_concurrent_queries = 0` (default) | max(2, CPUs available / 4) |

The error log shows the result at startup, for example:

```text
4 CPUs available (CPU affinity 64, cgroup CPU quota 4): 4 executor threads, 2 offloaded queries at once
```

### A thread count above the CPUs available

A `duckdb_threads` or `duckdb_executor_threads` above the CPUs available in
the configuration file is lowered at startup, not refused. This typically
happens after a move to a smaller machine, or into a container with
`--cpus`, with the old configuration file. Refusing would start the server
without the plugin: no offloaded queries, and copies no longer kept current
from the binary log. The value in use then no longer matches the
configuration file (`SELECT @@GLOBAL.duckdb_threads` shows the lowered
value), and the error log says so in five warnings per variable that start
with `<variable> LOWERED`:

```text
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED from 8 to 3 at startup: the value in use does not match the configured value.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: configured 8 (configuration file or command line), in use now 3 (SELECT @@GLOBAL.duckdb_threads shows 3).'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why: only 3 CPUs are available to this server (CPU affinity 8 CPUs, cgroup CPU quota 3 CPUs). ...'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why not an error: refusing would start the server without the DuckDB plugin (...). SET GLOBAL duckdb_threads above 3 is still refused.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: to remove this warning, set duckdb_threads to at most 3 in the configuration file, or give the server more CPUs (...).'
```

More threads than CPUs would not make the work faster: the extra threads
wait for a CPU, and under a cgroup quota the kernel pauses the whole server
each time the quota is used up. `SET GLOBAL` with a value above the CPUs
available is still refused with error 1231 (`ER_WRONG_VALUE_FOR_VAR`): there
the mistake is seen at once.

## Checkpoints

DuckDB writes every commit to its write-ahead log, `repository.duckdb.wal`.
When the WAL has grown past
[`duckdb_checkpoint_threshold`](../reference/variables.md#duckdb_checkpoint_threshold),
the next commit that changes data checkpoints: it writes the changed data
into `repository.duckdb` (compressing it) and empties the WAL. The variable
is DuckDB's `checkpoint_threshold`, global and dynamic, from 1 MiB to
64 GiB; the plugin sets it when the lake opens and in the variable's check
callback.

DuckDB has no background writer like InnoDB's page cleaners:

- the checkpoint runs inside the commit that triggers it, usually an applier
  batch, which waits for it;
- a checkpoint holds DuckDB's checkpoint lock exclusively, and every write
  transaction takes it shared at its first write, so no write runs during a
  checkpoint;
- DuckDB decides from the WAL size before the commit's own writes, so a
  large batch takes the WAL past the threshold and the next commit, even a
  small one, pays the checkpoint;
- a commit that changes data does not checkpoint while another DuckDB
  transaction is open (a long query, a load); a later commit in a quiet
  moment does.

A checkpoint costs seconds almost whatever the WAL size. Measured on
sysbench-tpcc catch-ups: 2 to 10 s each with a 16 MiB WAL, about 6 s with
300 MB, 19.6 s with 990 MB. With DuckDB's own default of 16 MiB the applier
checkpointed about 12 times in a two-minute catch-up; with 256 MiB twice,
and the commit time per transaction nearly halved; with 1 GiB once, but
that checkpoint stopped the applier for 19.6 s. The plugin's default is
therefore 256 MiB.

A larger threshold costs:

- **memory**: DuckDB keeps the changes not yet checkpointed in memory,
  inside `duckdb_memory_limit` (about 460 MB in use at 256 MiB against about
  190 MB at 16 MiB). Keep the threshold at most about an eighth of
  `duckdb_memory_limit`: with the minimum limit of 256 MiB, lower it to
  32 MiB;
- **restart after a crash**: DuckDB replays the WAL when the lake opens, at
  about 60 MB/s measured, so a full 256 MiB WAL adds a few seconds;
- **clean shutdown**: DuckDB checkpoints when it closes;
- **disk**: the WAL grows to about the threshold plus one batch.

[`duckdb_wal_bytes`](../reference/status.md#duckdb_wal_bytes) shows the WAL
size now, read from the file at each `SHOW STATUS`: it rises to about the
threshold and drops to 0 at each checkpoint. A WAL far above the threshold
means checkpoints are being skipped while other DuckDB transactions stay
open.

## Batch memory cap

The applier's limits [`duckdb_apply_batch_max_trx`](../reference/variables.md#duckdb_apply_batch_max_trx)
and [`duckdb_apply_batch_max_rows`](../reference/variables.md#duckdb_apply_batch_max_rows)
count transactions and rows, not bytes, and they grow up to 16 times while
the applier is behind. 100,000 rows of a few columns are a few MB; 100,000
rows with large TEXT or JSON values can be gigabytes.
[`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes)
(global, dynamic, 0 to 64 GiB, default 1 GiB, 0 for no cap) bounds the
memory of a batch whatever the rows:

- the reader adds an estimate of each change to the batch as it decodes it;
- the estimate does not shrink when changes to the same primary key
  collapse into one, so when it reaches the cap the reader counts the batch
  exactly, and acts only when the exact size is close to the cap;
- before a transaction would take the batch past the cap, the batch is
  handed to the committer, while the reader goes on reading;
- a single transaction larger than the cap is written in pieces of about
  that size, as one larger than `duckdb_apply_batch_max_rows`. The pieces
  stay in one DuckDB transaction, so the cap bounds the applier's own
  memory, not what DuckDB holds until that transaction commits (see
  [the applier out of memory](#the-applier)).

Unlike the transaction and row limits, the cap does not grow while the
applier is behind. On a tpcc catch-up the batches grew to about 950 MB
without a cap, so the default of 1 GiB never closed one there and costs
nothing; it still bounds batches of wide rows.
[`duckdb_apply_batch_memory_max`](../reference/status.md#duckdb_apply_batch_memory_max)
shows the largest batch so far and
[`duckdb_apply_batches_closed_by_bytes`](../reference/status.md#duckdb_apply_batches_closed_by_bytes)
how many batches and pieces the cap closed. See
[Binlog applier](applier.md) for the batching itself.

## Sizing mysqld's memory

The reader fills the next batch while the committer commits the previous
one, so two batches can be in memory at once. Plan the memory of mysqld as
about:

```text
InnoDB buffer pool + duckdb_memory_limit + 2 x duckdb_apply_batch_max_bytes
```

plus the server's usual per-connection memory. `duckdb_memory_limit`
already covers the changes not yet checkpointed (see
[Checkpoints](#checkpoints)) and the operator state of the offloaded
queries. Lower the batch cap when mysqld's memory is tight and the rows are
wide.

The monitoring signals for all of this (memory in use against the limit,
spill, WAL size against the threshold, the largest batch against the cap,
running and waiting queries per lane) are on the PMM dashboard described in
[Observability](observability.md#the-pmm-dashboard).
