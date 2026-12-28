# Resources: memory, CPUs, checkpoints

This page describes how to size the resources DUCKDB_SE uses inside mysqld:
memory, the CPUs available to the plugin and its thread counts,
checkpoints of the DuckDB write-ahead log, the applier's batch sizes under
heavy writes and the memory of its batches, and in short the query slots
and lanes. How these mechanisms work inside the plugin is described in
[Resource governance](../architecture/resources.md).

## Memory

DuckDB runs inside mysqld and shares its memory with InnoDB. Plan mysqld's
memory as about:

```text
InnoDB buffer pool + duckdb_memory_limit + 2 x duckdb_apply_batch_max_bytes
```

- [`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit)
  is DuckDB's memory limit: mandatory, at least 256 MiB, applied at once
  when changed. Queries that need more spill to the temporary directory
  (see [The lake on disk](lake.md#temporary-data-spills)). Changes not yet
  checkpointed are held inside this limit too (see
  [Checkpoints](#checkpoints)).
- [`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes)
  bounds the binlog applier's own memory per batch. The applier can hold
  two batches at once, one being committed while the next one is read,
  hence twice the cap (see [Batch memory](#batch-memory)).
- The executor threads reserve
  [`duckdb_executor_stack_size`](../reference/variables.md#duckdb_executor_stack_size)
  each (8 MiB by default, 2 to 64 MiB) as address space, and use memory
  only as needed: this is not part of `duckdb_memory_limit` (40 threads
  of 64 MiB reserve 2.5 GiB of address space).

The status variables
[`duckdb_memory_used_bytes`](../reference/status.md#duckdb_memory_used_bytes)
and
[`duckdb_temp_spill_bytes`](../reference/status.md#duckdb_temp_spill_bytes)
show DuckDB's memory in use and the data spilled, sampled about every 5
seconds. What happens when DuckDB runs out of memory (a clear refusal for
queries, a wait and retry for the applier) is described in
[Troubleshooting](../operations/troubleshooting.md).

## The CPUs available

The upper limit of
[`duckdb_threads`](../reference/variables.md#duckdb_threads) and
[`duckdb_executor_threads`](../reference/variables.md#duckdb_executor_threads),
and the automatic values of `duckdb_executor_threads` (0: one per CPU
available) and
[`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries)
(0: max(2, CPUs available / 4)), come from the CPUs the server may use,
counted once at startup. The count is the smaller of:

- the **CPU affinity**: the server's own count, as InnoDB uses it. It
  reflects cpusets, `taskset`, `docker --cpuset-cpus` and the Kubernetes
  static CPU manager;
- the **cgroup CPU quota**, rounded up: `docker --cpus`, Kubernetes CPU
  limits, systemd `CPUQuota`. The plugin reads cgroup v2 `cpu.max` or
  cgroup v1 `cpu.cfs_quota_us`, and takes the smallest quota of the
  server's cgroup and its parents.

The server's own count reads only the affinity. So in a container limited
with `--cpus=4` on a 64-CPU host, the plugin sizes itself for 4 CPUs while
the server's count says 64. The quota applies whatever the server's
`container_aware` setting says (DuckDB also reads it for its own
defaults).

The error log shows the result at startup, for example:

```text
4 CPUs available (CPU affinity 64, cgroup CPU quota 4): 4 executor threads, 2 offloaded queries at once
```

A quota changed while the server runs is seen at the next start.

### A thread count above the CPUs available is lowered at startup

When `duckdb_threads` or `duckdb_executor_threads` in the configuration
file is above the CPUs available (typically after a move to a smaller
machine, or into a container with `--cpus`, keeping the old configuration
file), the plugin loads with the value lowered to the CPUs available. It
does not refuse to load.

!!! warning "The value in use no longer matches the configuration file"
    After the plugin lowered a thread count, `SELECT @@GLOBAL.duckdb_threads`
    shows the lowered value, not the configured one.

The error log explains it in five warnings that start with
`<variable> LOWERED`:

1. the configured value and the value in use;
2. where the values come from, and how to see the value in use;
3. why: the CPUs available and where the count comes from. More threads
   than CPUs only wait for a CPU, and under a cgroup quota the kernel pauses
   the whole server each time the quota is used up;
4. why not an error: refusing would start the server without the plugin,
   with no offloaded queries and copies no longer kept current from the
   binary log;
5. how to remove the warning: set the variable to at most the CPUs
   available, or give the server more CPUs.

For example:

```text
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED from 8 to 3 at startup: the value in use does not match the configured value.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: configured 8 (configuration file or command line), in use now 3 (SELECT @@GLOBAL.duckdb_threads shows 3).'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why: only 3 CPUs are available to this server (CPU affinity 8 CPUs, cgroup CPU quota 3 CPUs). More DuckDB worker threads than CPUs do not make the work faster: ...'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: why not an error: refusing would start the server without the DuckDB plugin (...). SET GLOBAL duckdb_threads above 3 is still refused.'
[Warning] ... Plugin duckdb reported: 'duckdb_threads LOWERED: to remove this warning, set duckdb_threads to at most 3 in the configuration file, or give the server more CPUs (...).'
```

`SET GLOBAL` with a value above the CPUs available is still refused
(ERROR 1231): there the user sees the error at once. Before 2026-12-20 a
too-high `duckdb_threads` stopped the plugin from loading.

## Checkpoints

DuckDB writes every commit to its write-ahead log, `repository.duckdb.wal`.
When the WAL has grown past
[`duckdb_checkpoint_threshold`](../reference/variables.md#duckdb_checkpoint_threshold)
(256 MiB by default, 1 MiB to 64 GiB, applied at once and when the lake
opens), the next commit that changes data checkpoints: it writes the
changed data into `repository.duckdb` (compressing it) and empties the
WAL.

DuckDB has no background writer like InnoDB's page cleaners. The
checkpoint runs inside that commit, usually the applier's, which waits for
it, and no other write can happen meanwhile. DuckDB decides from the WAL
size before the commit's own writes, so a large batch takes the WAL past
the threshold and the next commit, even a small one, pays the checkpoint.

### Why the default is 256 MiB

A checkpoint costs seconds almost whatever the WAL size. Measured on
2026-12-19 (sysbench-tpcc catch-ups of 140 to 200 thousand transactions,
4 GB memory limit): 2 to 10 s each with a 16 MiB WAL, about 6 s with
300 MB, 19.6 s with 990 MB.

| Threshold | Checkpoints in a 2-minute catch-up | Longest commit | Commit time per transaction |
|---|---|---|---|
| 16 MiB (DuckDB's default) | about 12 (every few seconds) | 9.6 s | 311 us |
| 256 MiB | 2 | 6.5 s | 172 us |
| 1 GiB | 1 | 19.6 s | 307 us |

With 256 MiB the commit time was nearly halved; with 1 GiB the single
checkpoint stopped the applier for 19.6 s and the commit time per
transaction was back where it was with 16 MiB. Hence the default of
256 MiB.

### What a larger threshold costs

- **Memory.** DuckDB keeps the changes not yet checkpointed in memory,
  inside `duckdb_memory_limit`. Measured: about 460 MB in use at 256 MiB,
  against about 190 MB at 16 MiB and 1.1 GB at 1 GiB. Keep the threshold
  at most about an eighth of `duckdb_memory_limit`: with the minimum limit
  (256 MiB), lower the threshold to 32 MiB.
- **Restart after a crash.** DuckDB replays the WAL when the lake opens:
  about 12 s for 700 MB measured, so a full 256 MiB WAL adds about 4 to
  5 s.
- **Clean shutdown.** DuckDB checkpoints when it closes: about 5 s more
  with a 250 MB WAL.
- **Disk.** The WAL file grows up to about the threshold plus one batch.

### Watching checkpoints

[`duckdb_wal_bytes`](../reference/status.md#duckdb_wal_bytes) shows the
WAL size now: it rises to about the threshold and drops to 0 at each
checkpoint. A WAL far above the threshold means checkpoints are being
skipped: a commit that changes rows does not checkpoint while another
DuckDB transaction is open (a long query, a load); the next commit in a
quiet moment does.

Lower the threshold for faster restarts and less memory. Raise it, with
the memory to match, when
[`duckdb_apply_time_commit_us`](../reference/status.md#duckdb_apply_time_commit_us)
grows in steps of seconds during a catch-up.

## Batch sizes under heavy writes

The binlog applier groups many source transactions into one DuckDB
transaction, a batch. A batch is committed when it reaches
[`duckdb_apply_batch_max_trx`](../reference/variables.md#duckdb_apply_batch_max_trx)
transactions (default 1000),
[`duckdb_apply_batch_max_rows`](../reference/variables.md#duckdb_apply_batch_max_rows)
changed rows (default 100,000) or
[`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes)
of estimated memory (default 1 GiB), or
[`duckdb_apply_batch_max_delay_ms`](../reference/variables.md#duckdb_apply_batch_max_delay_ms)
after its first change (default 1000 ms).

Each batch costs a DuckDB transaction plus a search of the rows its keys
change, which grows with the table's size more than with the batch's
(measured on 100 million rows: 100 random keys 0.36 s, 1000 keys 0.84 to
1.0 s). Under heavy writes, small batches let the lag grow:

- Measured on 2026-12-07 (sysbench-tpcc, 64 cores, NVMe): 64 TPC-C writers
  with `duckdb_apply_batch_max_trx = 1000` let the lag grow past 116 s;
  498 writers with `duckdb_apply_batch_max_trx = 50000`,
  `duckdb_apply_batch_max_rows = 5000000` and
  `duckdb_apply_batch_max_delay_ms = 5000` kept it stable at about 6 s
  (watched in [Percona Monitoring and Management](https://docs.percona.com/percona-monitoring-and-management/)).
- Measured again on 2026-12-14 (sysbench-tpcc, 400 s of load): the applier
  applied 445 to 464 transactions per second with the defaults and 597 to
  617 with the large limits, the gain coming from fewer DuckDB commits.
  With the large limits the batches still closed on the delay (about
  4,800 transactions each).

The applier therefore adapts. While it is behind, a batch closes on size
only, and the transaction and row limits double after each batch, up to
16 times the configured ones;
[`duckdb_apply_batch_scale`](../reference/status.md#duckdb_apply_batch_scale)
shows the factor now. While it is behind, a batch also stays open up to 16
times the configured delay. Caught up, the configured limits and delay
apply again.

The defaults therefore stay small, for fresh data when the applier is
caught up. Raise the limits only when
[`duckdb_apply_lag_bytes`](../reference/status.md#duckdb_apply_lag_bytes)
keeps growing although `duckdb_apply_batch_scale` stays at 16.
`duckdb_apply_batch_max_delay_ms` sets the lag floor when caught up: about
that delay plus one commit.

## Batch memory

The transaction and row limits count rows, not bytes. 100,000 rows of a
few columns are a few MB; 100,000 rows with large TEXT or JSON values can
be gigabytes, and while the applier is behind the limits grow 16 times.

[`duckdb_apply_batch_max_bytes`](../reference/variables.md#duckdb_apply_batch_max_bytes)
(default 1 GiB, 0 to 64 GiB, 0 means no cap) bounds the memory of a batch
whatever the rows:

- The reader adds an estimate of each change as it decodes it. When the
  estimate reaches the cap, it counts the batch exactly (changes to the
  same key collapse into one) and commits the batch before the next
  transaction would take it past the cap.
- A single transaction larger than the cap is applied in pieces of about
  that size, like a transaction larger than `duckdb_apply_batch_max_rows`.
  The pieces stay in one DuckDB transaction, so the cap bounds the
  applier's own memory, not what DuckDB holds until that transaction
  commits. What happens when that does not fit in `duckdb_memory_limit` is
  described in [Troubleshooting](../operations/troubleshooting.md).
- Unlike the transaction and row limits, the cap does not grow while the
  applier is behind.

[`duckdb_apply_batch_memory_max`](../reference/status.md#duckdb_apply_batch_memory_max)
shows the largest batch so far, and
[`duckdb_apply_batches_closed_by_bytes`](../reference/status.md#duckdb_apply_batches_closed_by_bytes)
how many batches (and pieces) the cap closed. That counter growing with
the lag means the rows are wide.

Measured on 2026-12-20 (sysbench-tpcc catch-up of about 40,000
transactions): without a cap the batches grew to about 950 MB, so the
default of 1 GiB never closed one and cost nothing there; at 512 MiB the
batches stayed at 462 MB, and run-to-run noise on that machine (40%) hid
any difference in throughput. Lower the cap when mysqld's memory is tight
and the rows are wide; 0 removes it.

## Query slots and lanes

[`duckdb_max_concurrent_queries`](../reference/variables.md#duckdb_max_concurrent_queries)
limits the offloaded queries that compute in DuckDB at the same time
(0, the default: max(2, CPUs available / 4)). The others wait, shown in
the processlist as `Waiting to run in DuckDB: ...` and counted in
[`duckdb_query_waits`](../reference/status.md#duckdb_query_waits);
`KILL QUERY` and `max_execution_time` end the wait. The limit bounds the
memory use and spills of concurrent heavy queries. EXPLAIN is not counted.

The slots are split into two lanes, so that short queries are not stuck
behind heavy ones:

- [`duckdb_short_queries_reserved`](../reference/variables.md#duckdb_short_queries_reserved)
  (default 1) slots are kept for short queries. Heavy queries run in the
  others, short ones in any. At most `duckdb_max_concurrent_queries` - 1;
  no lanes when that is 1.
- A statement whose earlier runs of the same shape (statement digest and
  database) took less than
  [`duckdb_short_query_time`](../reference/variables.md#duckdb_short_query_time)
  on average (default 500 ms) runs in the short lane.
- The first run of a shape is short when the cost of its InnoDB plan is
  below
  [`duckdb_short_query_cost`](../reference/variables.md#duckdb_short_query_cost)
  (default 0: not used, first runs are heavy).
- [`duckdb_lane_history_size`](../reference/variables.md#duckdb_lane_history_size)
  (default 1 MB, about 8,600 shapes) is the memory for the shapes' average
  times.
- [`duckdb_query_lane`](../reference/variables.md#duckdb_query_lane)
  (AUTO, SHORT, HEAVY) sets the lane of a session's queries, also with a
  `SET_VAR` hint on Percona Server ([SET_VAR on Percona Server and MySQL](../using/queries.md#set_var-on-percona-server-and-mysql)).

The executor pool,
[`duckdb_executor_threads`](../reference/variables.md#duckdb_executor_threads),
runs every DuckDB call (DuckDB never runs on connection threads); an
offloaded query holds one thread while DuckDB computes its first rows. With
fewer threads than concurrent offloaded queries, queries wait
([`duckdb_executor_queue_waits`](../reference/status.md#duckdb_executor_queue_waits)).
See [Executor pool and sessions](../architecture/executor.md) and
[Resource governance](../architecture/resources.md) for the details.
