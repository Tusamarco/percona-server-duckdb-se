<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# Tests to run outside MTR

Plans for the tests Marco runs by hand or on his bench machines: the
ones that need restarts, a replica, external tools (XtraBackup, sysbench,
PMM), release builds or long runs. The MTR suite
(`storage/duckdb/mysql-test/duckdb`) covers the rest.

Paths in these plans are relative to `project_duckdb/` (for example
`perf/apply_sample.sh` is `project_duckdb/perf/apply_sample.sh`) unless they
start with `project_duckdb/`. Results go to `project_duckdb/perf/results-*`
or, for the manual test plan, to its results log at the end.

| Plan | What | Status |
|---|---|---|
| [manual-test-plan.md](manual-test-plan.md) | Hand tests of every feature on a throwaway or the reference instance, sections 1 to 58g, with the results log | Ongoing: each new step adds a section; 53 step 15 (XtraBackup under sysbench) not run yet, now in the DWL-14 plan |
| [DWL-11-apply-test-plan.md](DWL-11-apply-test-plan.md) | Apply throughput on thebeast, runs R1-R6 | Run 2026-12-14 to 2026-12-16 (DWL-11 done) |
| [DWL-13-space-test-plan.md](DWL-13-space-test-plan.md), [DWL-13-test-D.sh](DWL-13-test-D.sh) | How the lake file grows, tests A to E (test D as one script) | Running on Marco's bench (test C on 2026-12-28; D and E to run) |
| [DWL-16-rds-source-test-plan.md](DWL-16-rds-source-test-plan.md) | A DUCKDB_SE replica of an RDS / Aurora source | To run when Marco has time, outside the Beta/GA plan |
| [DWL-24a-in-list-test-plan.md](DWL-24a-in-list-test-plan.md) | The applier's leftmost-key IN list under sysbench, before and after 24a | To run (decides whether 24a stays) |
| [DWL-24b-cluster-by-test-plan.md](DWL-24b-cluster-by-test-plan.md) | `cluster_by` at a large scale: load cost, sorted runs, temporary space, date ranges, history resync | To run |
| [DWL-14-backup-import-test-plan.md](DWL-14-backup-import-test-plan.md) | Every backup, restore, CLONE, PITR, history restore, export and import procedure under load, with the failure paths | To run |
