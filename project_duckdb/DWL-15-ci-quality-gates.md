# DWL#15: CI and quality gates

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA (moved from Beta by Marco, 2026-12-24)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Run the tests automatically on every change and add the checks that catch
memory and concurrency bugs a manual run misses.

### CURRENT STATE

MTR suite `duckdb` (102 tests on 2026-12-26) and unit tests (54) are run by hand: the
tests of each step while it is built, the full suite before a worklog is
merged into `duckdb-beta` (the Beta's quality gate until this worklog); the build uses clang 21 (debug and RelWithDebInfo). No CI,
no sanitizer runs (`WITH_DUCKDB` refuses `WITH_MSAN`), no random query
testing.

## Requirements

1. CI: build (debug and release), unit tests and the MTR suite on every
   push; the container image built from the Dockerfile.
2. ASAN and UBSAN builds of the plugin with the MTR suite (DuckDB built
   without sanitizers where its own code does not support them).
3. TSAN or a targeted race review of the applier, the executor pool, the
   query slots and the registry.
4. Differential testing: generated queries (for example SQLancer-style or
   a grammar) run with OFF and FORCED, results compared; any difference is
   a bug or a missing refusal.
5. Performance regression check: a small fixed TPC-H run per release
   build, times compared with the previous one.

From the comparison with other implementations (2026-12-21, manual
"Comparison with other implementations"; the other projects do these
already):

6. CI on every server we support: Percona Server 9.7 first, then upstream
   MySQL 9.7 and 8.4 as DWL#16 ports them (DBTrail runs its suite against
   real MySQL 8.0, 8.4 and 9.7 in CI).
7. A randomized copy checker: random DML on InnoDB (inserts, updates,
   deletes, tagged purges, large and long transactions), then the copy
   compared with InnoDB row by row; it complements requirement 4, which
   checks queries (model: DBTrail's `internal/oracle`).
8. Replication crash tests: a replica killed during apply, during a load
   and during a DDL refresh, restarted, copy equal to InnoDB (AliSQL has
   them in its suite; DWL#10 covers the source only).
9. A reproducible benchmark that others can run: fixed data, queries,
   hardware description and scripts published, so DUCKDB_SE can be
   measured against the other projects on the same machine; results
   published only with their method. First: repeat the HammerDB TPROC-H
   SF100 run of 2026-11-28 (AliSQL and MariaDB; it predates DuckDB v2.0.1,
   DWL#9 and DWL#11) on current versions, and add DBTrail.

## Dependent Tasks

- All implemented DWLs (the MTR suite and unit tests exist).

## High Level Architecture

CI on the build machine (GitHub Actions self-hosted runner or Jenkins);
the full DuckDB build is cached between runs (ccache, or a prebuilt
DuckDB per submodule commit).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- The CI itself: a planted failing test fails the pipeline.
- Sanitizer runs: clean MTR suite.

## Open points

- CI system and runner (with Percona's build infrastructure).
