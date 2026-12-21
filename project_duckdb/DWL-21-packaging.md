# DWL#21: Packaging

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Ship the plugin the way Percona ships the server: packages, a container
image, a reasonable size.

### CURRENT STATE

Built from source with `-DWITH_DUCKDB=ON`; a Dockerfile and entry point
exist (`project_duckdb/docker`, 2026-11-28: source build, sizing from
the container's limits; build stage checked up to CMake configuration).
The plugin library is large (DuckDB linked statically; hundreds of MB with
debug info, stripped at install). ICU is bundled by both the server
(ICU 77) and DuckDB's icu extension; hidden visibility should keep them
apart (to test).

## Requirements

1. Packaging decision: part of the server packages or a separate package
   (everything in one tarball either way).
2. RPM / DEB packaging (with Percona's packaging files under
   `packaging/`), tarball, container image published.
3. Size: debug info in separate packages; DuckDB extensions limited to the
   ones used.
4. ICU clash tested (server functions using ICU and DuckDB's icu extension
   in the same process).
5. Container image: full build checked on the build machine; image
   published with tags per version and commit.

From the comparison with other implementations (2026-12-21):

6. Packages for every server we support (DWL#16), not only Percona Server
   9.7 (MariaDB's engine is packaged for MariaDB 11.4 to 13.2).
7. A beta program: early users running DUCKDB_SE on real workloads, with
   a channel for feedback and their refusal reasons (DWL#20 requirement
   1); AliSQL and DBTrail have production users, we have none yet.

## Dependent Tasks

- DWL#1 (build), DWL#16 (target release).

## High Level Architecture

Follow the existing server packaging (`packaging/rpm-*`, `packaging/deb-in`)
with a plugin sub-package; the Dockerfile as the base of the published
image.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Install the packages on a clean host, load the plugin, run the
  tutorial.
- ICU: regular expressions and collations in the server while DuckDB
  queries run.

## Open points

- Separate package or part of the server packages.
