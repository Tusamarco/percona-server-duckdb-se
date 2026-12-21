# Plugin structure

This page describes the plugin library: the plugins it declares, what
happens when it is loaded and unloaded, the server services it uses, what
"no core changes" means in practice, the coding rules that keep the server
safe, and how `duckdb_enable` switches the engine off and on.

## The library

The plugin is built from `storage/duckdb/` into one shared library,
`ha_duckdb.so`. DuckDB and its extensions (`core_functions`, `parquet`,
`json`, `icu`) are linked statically into it; no DuckDB library is installed
separately and no extension is downloaded at run time. Our own symbols and
those of the static DuckDB libraries are hidden, so they cannot clash with
libraries the server also contains.

The library is loaded at startup:

```ini
[mysqld]
plugin-load-add           = ha_duckdb.so
loose-duckdb_memory_limit = 8G
loose-duckdb_threads      = 8
```

Every `duckdb_*` option takes the `loose-` prefix: without it the server
refuses to start when the plugin is not loaded. [Server
configuration](../config/server.md) lists the binary log settings the
plugin requires.

## The plugins

| Plugin name | Type | Init | Purpose |
|---|---|---|---|
| `duckdb` | `MYSQL_STORAGE_ENGINE_PLUGIN` | `duckdb_init` | The secondary engine: load, unload, offload, binlog applier, all system and status variables |
| `duckdb_guard` | `MYSQL_AUDIT_PLUGIN` | `guard_init` | FULL scope enforcement, checks on writes, the wait after a DDL ([FULL scope guard](guard.md)) |
| `DUCKDB_TABLES` | `MYSQL_INFORMATION_SCHEMA_PLUGIN` | `i_s_tables_init` | `INFORMATION_SCHEMA.DUCKDB_TABLES` |
| `DUCKDB_HISTORY_REQUESTS` | `MYSQL_INFORMATION_SCHEMA_PLUGIN` | `i_s_history_requests_init` | `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` |

All four report version 0.1 and the GPL license.
The description of the `duckdb` plugin includes the git commit the library
was built from; the status variable
[`duckdb_version`](../reference/status.md#duckdb_version) also shows the
DuckDB library version.

```sql
SELECT PLUGIN_NAME, PLUGIN_TYPE, PLUGIN_STATUS
  FROM INFORMATION_SCHEMA.PLUGINS
 WHERE PLUGIN_NAME LIKE 'duckdb%' OR PLUGIN_NAME LIKE 'DUCKDB%';
```

The engine plugin refuses `duckdb_history_scope = FULL` when the
`duckdb_guard` plugin is not active: without the guard, a FULL scope query
could run on InnoDB and miss the archived rows.

## Initialization

The server calls `duckdb_init()`, which wraps `duckdb_init_impl()` in an
exception handler. The steps, in order:

1. Acquire the logging services (`log_builtins`, `log_builtins_string`) and
   log the plugin version.
2. Register the Performance Schema instruments: the executor thread
   (`thread/duckdb/executor`), the binlog reader thread, and the progress
   stages.
3. Install the JSON decoder used by the applier, and count the CPUs
   available: the smaller of the CPU affinity and the cgroup CPU quota.
4. Check the mandatory variables. If
   [`duckdb_memory_limit`](../reference/variables.md#duckdb_memory_limit) is
   not set or is below 256 MiB, or
   [`duckdb_threads`](../reference/variables.md#duckdb_threads) is not set,
   the plugin logs an error and is not loaded.
5. Lower `duckdb_threads` and `duckdb_executor_threads` to the CPUs
   available if they are configured above them (with warnings that start
   with `<variable> LOWERED`), and log the CPU count and the sizes derived
   from it.
6. Register the dynamic privileges `DUCKDB_HISTORY_READER` and
   `DUCKDB_HISTORY_ADMIN`.
7. Register the loadable functions: the history maintenance functions and
   `duckdb_check_copy`.
8. Refuse `duckdb_encryption = ON`, which is not supported in this version.
9. Fill the handlerton: the handler factory, the flags
   `HTON_IS_SECONDARY_ENGINE` and `HTON_SECONDARY_ENGINE_SUPPORTS_DDL` (DDL
   on a table with a copy is never refused), the offload hooks, the
   partition flags and the binary log callback.
10. Register the transaction observer that wakes the binlog reader, and
    record the plugin handle used by internal sessions.
11. If `duckdb_enable = ON`, open the repository (see
    [Storage](storage.md#startup-sequence)), which starts the executor pool,
    and start the binlog reader. If this fails the plugin is not loaded.
    With `duckdb_enable = OFF` nothing is opened and the error log says the
    engine is inactive.

Any failure undoes what was already set up: functions and privileges are
unregistered, the observer is removed, the services are released. With the
default plugin load option the server then starts without the plugin; with
`--duckdb=FORCE` or `FORCE_PLUS_PERMANENT` it refuses to start, as for any
plugin.

!!! note
    `duckdb_memory_limit` and `duckdb_threads` are mandatory even with
    `duckdb_enable = OFF`. They have no default on purpose: the right values
    depend on what else runs on the host.

## Shutdown

At shutdown the server destroys the binary log before it shuts the plugins
down. The plugin's binary log callback (`BFN_BINLOG_END`) therefore stops
the binlog reader first. Then `duckdb_deinit()` closes the engine (stops the
reader if still running, waits for open DuckDB connections, closes DuckDB,
stops the executor pool), removes the transaction observer, unregisters the
functions and privileges, and releases the services.

## Server services and interfaces used

| What | Used for |
|---|---|
| `log_builtins` service | Messages in the error log, tagged `duckdb` (error, warning and information levels) |
| `dynamic_privilege_register` service | `DUCKDB_HISTORY_READER`, `DUCKDB_HISTORY_ADMIN` |
| `udf_registration` service | The loadable functions |
| `mysql_system_variable_reader` service | Reading the server's `container_aware` for the CPU count |
| `register_trans_observer()` (`sql/replication.h`) | The `after_commit` hook that wakes the binlog reader |
| Binary log reader and event library (`libs/mysql/binlog/event`) | Reading and decoding the binary log |
| Session service (`srv_session`, `command_service`) | Internal sessions that run SQL inside the server ([Executor pool and sessions](executor.md#internal-sessions)) |
| Secondary engine hooks (`sql/handler.h`), `JOIN::override_executor_func` | Query offload |
| Audit API (`plugin_audit.h`) | The `duckdb_guard` plugin |
| Performance Schema instrumentation | Threads and stages |

## What "no core changes" means

The plugin is added to the source tree under `storage/duckdb/`, with the
DuckDB source as a git submodule under `extra/duckdb/` and its build glue in
`cmake/duckdb.cmake`. No file of the server itself is modified. The plugin
compiles against server headers (some of them internal, such as the binary
log and replication headers, as the in-tree MOCK secondary engine does),
and only calls interfaces the server already provides.

Consequences:

- There is no hook on InnoDB row writes. Changes reach DuckDB only through
  the binary log ([Binlog applier](applier.md)).
- Statements that must run in DuckDB under FULL scope are marked through an
  existing server feature (`set_execute_only_in_secondary_engine()`), from
  an audit plugin.
- Upgrading to a newer Percona Server release is a merge of upstream code;
  the plugin adapts to interface changes, the server is never patched for
  it.

## Rules that keep the server safe

- **DuckDB C API only.** The plugin uses DuckDB's C API (`duckdb.h`, and
  the C header that registers the statically linked extensions). It does
  not include DuckDB's C++ headers, so DuckDB's C++ exceptions stay inside
  DuckDB and reach the plugin only as error codes and messages.
- **No exception reaches server code.** Every entry point the server calls
  (handler methods, variable checks, observers, init and deinit) catches
  C++ exceptions and turns them into an error. Executor threads catch them
  too, because an exception leaving a thread would stop `mysqld`.
- **DuckDB never runs on a MySQL connection thread.** Every DuckDB call runs
  on the plugin's executor pool ([Executor pool and sessions](executor.md)).
- **No `thread_local` in the plugin.** DuckDB uses the initial-exec TLS
  model, which takes space from the process's static TLS block; more
  thread-local data in the plugin makes loading fail with "cannot allocate
  memory in static TLS block".
- **Work happens in variable check callbacks.** An update callback of a
  plugin variable runs under `LOCK_global_system_variables` and cannot
  fail. The plugin therefore does the real work (open or close DuckDB,
  change `memory_limit` or `threads`, resize the executor pool) in the check
  callback, which can return an error, and only stores the value in the
  update callback.

## duckdb_enable

[`duckdb_enable`](../reference/variables.md#duckdb_enable) (global, dynamic,
default `ON`) switches the engine off and on without unloading the library.

`SET GLOBAL duckdb_enable = OFF`:

- stops the binlog reader and closes the repository; closing waits for the
  DuckDB connections in use, so offloaded queries already running finish;
- releases DuckDB's memory and stops the executor pool;
- new queries run on InnoDB: opening a secondary table reports that it is
  not loaded, so `use_secondary_engine = ON` falls back to InnoDB and
  `FORCED` fails;
- `ALTER TABLE ... SECONDARY_LOAD` gives a warning ("unknown storage
  engine") and leaves the data dictionary unchanged;
- `ALTER TABLE ... SECONDARY_UNLOAD` never touches the repository;
- queries on history tables under FULL scope fail, because no InnoDB
  answer is exact;
- data on disk is never deleted.

`SET GLOBAL duckdb_enable = ON` runs the full startup sequence. If a step
fails, the statement fails and the value stays `OFF`. The applier resumes
from the applied position stored in the repository, so changes made while
the engine was off are applied, as long as the binary logs are still there
(see [`duckdb_apply_gap_action`](../reference/variables.md#duckdb_apply_gap_action)).

The status variable [`duckdb_enabled`](../reference/status.md#duckdb_enabled)
shows whether the repository is open.
