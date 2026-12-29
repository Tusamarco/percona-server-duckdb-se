# Building

This page describes how to build Percona Server for MySQL with the DUCKDB_SE
plugin, how to run its MTR test suite, and how to check the result of a
build. The plugin is built in the same CMake run as the server; DuckDB is
built from an upstream git submodule, without a fork.

The build produces one library, `ha_duckdb.so`, that holds four plugins:

| Plugin | Type | Purpose |
|---|---|---|
| `duckdb` | secondary engine | The engine: copies, binlog applier, query offload. |
| `duckdb_guard` | audit plugin | Enforces the FULL history scope (see [FULL scope guard](../architecture/guard.md)). |
| `DUCKDB_TABLES` | INFORMATION_SCHEMA table | The copies in the lake (see [INFORMATION_SCHEMA tables](../reference/information-schema.md)). |
| `DUCKDB_HISTORY_REQUESTS` | INFORMATION_SCHEMA table | History requests (see [History requests](../using/history-requests.md)). |

One `plugin-load-add = ha_duckdb.so` line loads all four (see
[Server configuration](../config/server.md)).

## Requirements

- A compiler with C++23 support (the reference build uses clang 21) and
  CMake 3.x or 4.x.
- The DuckDB submodule under `extra/duckdb/`. It is the only submodule the
  plugin needs. Parquet files are read and written by DuckDB's own
  `parquet` extension, built in.
- About 10 GB of disk for the build directory. The first build compiles
  DuckDB and takes a long time; later builds reuse it.

## Steps

In the commands below, `<source>` is the Percona Server source tree and
`<build>` a separate build directory.

```bash
cd <source>
git submodule update --init extra/duckdb/duckdb

mkdir -p <build> && cd <build>
cmake <source> \
  -DCMAKE_C_COMPILER=clang-21 -DCMAKE_CXX_COMPILER=clang++-21 \
  -DCMAKE_BUILD_TYPE=Debug \
  -DWITH_DUCKDB=ON \
  -DWITH_UNIT_TESTS=ON
  # optional: -DDUCKDB_BUILD_TYPE=RelWithDebInfo  (DuckDB debug builds are slow)

cmake --build . -j 8                       # server, client and the plugin
# or only the plugin and its unit tests, after a change in storage/duckdb:
cmake --build . --target duckdb duckdb_apply-t -j 8
```

!!! note
    After switching to a branch that pins another DuckDB version, run
    `git submodule update extra/duckdb/duckdb` again (or use
    `git checkout --recurse-submodules`), so that the submodule matches the
    branch.

### CMake options

| CMake option | Default | Meaning |
|---|---|---|
| `WITH_DUCKDB` | OFF | Builds DuckDB and the plugin. Without it nothing DuckDB-related is built. |
| `DUCKDB_BUILD_TYPE` | the server's `CMAKE_BUILD_TYPE` (RelWithDebInfo when that is empty) | Build type of DuckDB only. DuckDB debug builds enable internal assertions and are slow, so a debug server build often uses `RelWithDebInfo` here. |
| `WITH_UNIT_TESTS` | server default | Also builds the unit tests `duckdb_apply-t` (row decoder, collapse per primary key, DDL parser). |

## MTR suite

The plugin's MySQL Test Run suite lives in
`storage/duckdb/mysql-test/duckdb` and is run by path:

```bash
cd <build>/mysql-test
MTR_SHUTDOWN_TIMEOUT=120 ./mtr --suite=<source>/storage/duckdb/mysql-test/duckdb --parallel=2
```

To run only some tests, name them after the suite:

```bash
./mtr --suite=<source>/storage/duckdb/mysql-test/duckdb guard history
```

The suite has 108 tests (five of them run twice, on copies in key order and
on clustered copies). A full run takes about 70 minutes with a debug build
and `--parallel=2`. The suite's own `README.md`, in the same directory,
describes the tests.

## Results and checks

From the build directory:

```bash
ls -l plugin_output_directory/ha_duckdb.so          # the plugin
./runtime_output_directory/duckdb_apply-t | tail -1  # [  PASSED  ] 54 tests.
ctest -R duckdb_build_smoke --output-on-failure      # the DuckDB libraries alone
```

`duckdb_build_smoke` links the DuckDB libraries into a small program built
with the server's C++ standard, without the server, and checks that they
work.

### When DuckDB is rebuilt

DuckDB is rebuilt only when the submodule pin or
`extra/duckdb/extension_config.cmake` changes. To force a rebuild, delete
this stamp file in the build directory and build again:

```text
storage/duckdb/duckdb_ext-prefix/src/duckdb_ext-stamp/duckdb_ext-build
```

## Next steps

- Configure the server: [Server configuration](../config/server.md).
- On a replica, read [Replicas](../config/replicas.md) before loading any
  table.
- Coming from a version that stored the lake as DuckLake:
  [Upgrading](upgrading.md).
