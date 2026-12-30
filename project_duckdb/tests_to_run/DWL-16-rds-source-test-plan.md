<!-- Copyright (c) 2026-present, Marco Tusa. All rights reserved. -->

# DWL-16 16d: a DUCKDB_SE replica of an Amazon RDS / Aurora source

What we want to learn: whether a self-managed server with DUCKDB_SE
can be a replica of an Amazon RDS for MySQL or Aurora MySQL source
and keep its copies exact. Nothing of ours runs inside AWS: the managed
service is only the source. We also want to learn which source settings
the service lets us use, and whether history tables (tagged purges) can
work there.

This plan is work that runs in parallel with the Beta and GA plan. Marco
runs it when he has time. The results decide what we do next: document
it as supported, document the limits, or drop it.

Part 1 is a documentation analysis, read on 2026-12-28 and not yet
checked on a real instance. Part 2 is the test plan, one step at a time.
Part 3 is what to send back.

## 1. What the documentation says (2026-12-28)

Every point below comes from the AWS or MySQL documentation (links
given). "Not documented" means we found nothing and the test has to tell.

### 1.1 Which sources can work at all

- MySQL supports an older source with a newer replica only along a
  supported upgrade path, and an LTS series cannot be skipped
  ([replication compatibility](https://dev.mysql.com/doc/refman/9.7/en/replication-compatibility.html),
  [upgrade paths](https://dev.mysql.com/doc/refman/9.7/en/upgrade-paths.html)).
  9.7 is an LTS series; 8.4 LTS to 9.7 LTS is supported
  ([releases](https://dev.mysql.com/doc/refman/9.7/en/mysql-releases.html)).
- So, for our 9.7 replica:

  | Source | Based on | Usable |
  |---|---|---|
  | RDS for MySQL 9.7 | 9.7 | yes (same version) |
  | RDS for MySQL 8.4 | 8.4 | yes (8.4 to 9.7 supported) |
  | Aurora MySQL 8.4 | 8.4 | yes |
  | RDS for MySQL 8.0 (Extended Support), Aurora MySQL 3 | 8.0 | no: 8.0 to 9.7 skips 8.4 LTS |

  Sources: [RDS versions](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/MySQL.Concepts.VersionMgmt.html),
  [Aurora versions](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraMySQL.Updates.Versions.html),
  [Aurora 8.4](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraMySQL.MySQL84.html).
- AWS describes replication from RDS to an external server only "during
  the time it takes to export a database"
  ([RDS external replica](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/MySQL.Procedural.Exporting.NonRDSRepl.html)).
  The mechanism is ordinary MySQL replication, but AWS does not present a
  permanent external replica as a supported topology. This is a support
  question for users, not a technical stopper. The Aurora page has no such
  limit
  ([Aurora external replica](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraMySQL.Replication.MySQL.SettingUp.html)).

### 1.2 Source settings

| Setting (what the plugin needs) | RDS for MySQL | Aurora MySQL |
|---|---|---|
| binary log on | on when the backup retention period is > 0 | `binlog_format` cluster parameter, OFF by default, static (writer reboot) |
| `binlog_format = ROW` | DB parameter group, dynamic; ROW by default on 8.4 | cluster parameter group |
| `gtid_mode = ON`, `enforce_gtid_consistency = ON` | parameter group; default `OFF_PERMISSIVE` on 8.4, `ON_PERMISSIVE` on 9.7, so it must be set | parameter group ("sometimes" modifiable) |
| `binlog_row_image = FULL`, `binlog_row_metadata = FULL` | not documented | cluster parameter group, modifiable |
| `binlog_transaction_compression` | documented only for Multi-AZ DB clusters (off by default) | modifiable |
| binary log retention | `mysql.rds_set_configuration('binlog retention hours', N)`: default NULL (logs not kept), at most 168 (7 days) | at most 2160 (90 days), default 24 |

Sources: [RDS binlog format](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/USER_LogAccess.MySQL.BinaryFormat.html),
[RDS GTIDs](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/mysql-replication-gtid.html),
[RDS 8.4 / 9.7 features](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/MySQL.Concepts.FeatureSupport.html),
[RDS retention](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/mysql-stored-proc-configuring.html),
[Aurora parameters](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraMySQL.Reference.ParameterGroups.html),
[Aurora binlog format](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/USER_LogAccess.MySQL.BinaryFormat.html).

What the source settings mean for us: the plugin reads the **replica's**
binary log (`log_replica_updates = ON`). The replica writes its own row
events with its own `binlog_row_image` and `binlog_row_metadata`, so the
source's row image and metadata may not matter. We think so, but have
not checked it; test step 7 checks it. The source must still use
`binlog_format = ROW`, or the replica could not log rows at all for some
statements, and it must use GTIDs, because the replica's GTIDs come from
the source.

Compressed binary logs (`Transaction_payload` events) are already handled
by the plugin's reader (`duckdb_binlog_reader.cc`, `handle_payload`).

### 1.3 Tagged GTIDs (history purges)

- Aurora MySQL 8.4.10 and later documents GTID tags: the admin user grants
  `TRANSACTION_GTID_TAG` and `SET gtid_next = 'AUTOMATIC:<tag>'` works
  ([Aurora GTID tags](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/mysql-replication-gtid.tags.html)).
- RDS for MySQL: not documented. `rds_superuser_role` does not list
  `TRANSACTION_GTID_TAG`
  ([RDS privilege model](https://docs.aws.amazon.com/AmazonRDS/latest/UserGuide/Appendix.MySQL.CommonDBATasks.privilege-model.html)).
  If the master user cannot grant it, purges on an RDS source are plain
  deletes, and the replica's history tables lose those rows (step 8).
- Aurora MySQL 3 (8.0-based) has no tagged GTIDs (and is excluded by 1.1
  anyway).

### 1.4 Other points

- TLS: 9.7 on RDS has `require_secure_transport = ON` by default; 8.4
  replication with `caching_sha2_password` needs `SOURCE_SSL = 1`; Aurora
  warns that without `REQUIRE SSL` the connection may fall back to plain
  text. We use TLS in every case.
- Aurora: the replication user's host must be an IP address
  (`skip_name_resolve = 1`). Binary logs only from the writer.
- Aurora enhanced binlog (`aurora_enhanced_binlog = 1`): the binary log
  sequence restarts after a restore or a global failover, so we use GTID
  auto-position, never file and position
  ([enhanced binlog](https://docs.aws.amazon.com/AmazonRDS/latest/AuroraUserGuide/AuroraMySQL.Enhanced.binlog.html)).
- RDS writes its own tables (for example the heartbeat in the `mysql`
  schema): not documented. The test shows what reaches the replica.
- `GTID auto-position` from RDS to an external replica: the RDS procedure
  uses file and position; GTID auto-position is not described there. We
  test it (step 3).

## 2. The test plan

The steps for RDS for MySQL 8.4 come first; for Aurora 8.4 (optional, step
13) only what differs. All sizes are suggestions.

### 0. Before the runs

1. **Costs**: an RDS instance, its storage, backups and the data moved out
   of AWS cost money. Use the smallest instance class that runs the
   workload (a `db.t4g.medium` or similar is enough), one region, and
   delete everything at the end (step 14). Data moved from AWS to a
   replica outside AWS is billed per GB: keep the load small, or run the
   replica on an EC2 instance in the same region.
2. **The replica**: a Percona Server 9.7 release build of `duckdb-beta`
   with the plugin, configured as in the manual's
   [Server configuration](../manual/docs/config/server.md) and
   [Replicas](../manual/docs/config/replicas.md) pages: the binary log options,
   `log_replica_updates = ON`, its own `server_id`,
   `super_read_only = ON`. It must reach the source on port 3306 (security
   group and network ACL rule for its IP address).
3. **Shell variables** (one shell, the replica's machine):

   ```bash
   export SRC=<rds endpoint>         # e.g. mydb.xxxx.eu-west-1.rds.amazonaws.com
   export ADMIN=admin                 # the RDS master user
   export REPL_PWD=...                # chosen below; not written in any file
   R=$HOME/dwl16d-results; mkdir -p $R
   S="mysql -h $SRC -u $ADMIN -p --ssl-mode=REQUIRED"   # the source
   L="mysql -uroot -S /path/to/replica.sock"           # the replica
   ```

   Passwords are typed at the prompt or read from the environment, never
   written in a file of the plan or the results.

### 1. The source

1. Create an RDS for MySQL 8.4 instance (latest 8.4 minor), backup
   retention 1 day or more (that turns the binary log on), a new DB
   parameter group with:

   ```text
   binlog_format              = ROW
   gtid_mode                  = ON
   enforce_gtid_consistency   = ON
   binlog_row_image           = FULL     # record whether RDS accepts it
   binlog_row_metadata        = FULL     # record whether RDS accepts it
   ```

   RDS may refuse to go from `gtid_mode = OFF_PERMISSIVE` straight to
   `ON`: then set `ON_PERMISSIVE` first, reboot, then `ON`, and write down
   what it needed.
2. Keep the binary logs for 7 days, and save the settings:

   ```bash
   $S -e "CALL mysql.rds_set_configuration('binlog retention hours', 168);
          CALL mysql.rds_show_configuration;
          SELECT @@version, @@binlog_format, @@binlog_row_image,
                 @@binlog_row_metadata, @@gtid_mode, @@enforce_gtid_consistency,
                 @@binlog_transaction_compression, @@binlog_checksum,
                 @@require_secure_transport" | tee $R/1-source-settings.txt
   ```

3. The replication user, with TLS:

   ```sql
   -- on the source
   CREATE USER 'repl'@'<replica ip>' IDENTIFIED BY '<REPL_PWD>' REQUIRE SSL;
   GRANT REPLICATION SLAVE, REPLICATION CLIENT ON *.* TO 'repl'@'<replica ip>';
   ```

### 2. Tables on the source

The source has no plugin. The server accepts `SECONDARY_ENGINE = duckdb`
without the plugin; we check that RDS does too.

```sql
-- on the source
CREATE DATABASE d16;
CREATE TABLE d16.orders (
  id BIGINT UNSIGNED PRIMARY KEY, customer VARCHAR(40) NOT NULL,
  amount DECIMAL(12,2), created DATETIME(6), note TEXT,
  KEY (customer)) SECONDARY_ENGINE = duckdb;
CREATE TABLE d16.orders_h (
  id BIGINT UNSIGNED PRIMARY KEY, customer VARCHAR(40) NOT NULL,
  amount DECIMAL(12,2), created DATETIME(6))
  SECONDARY_ENGINE = duckdb SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
-- some rows (about 100k is enough)
INSERT INTO d16.orders WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM s WHERE n < 100000)
  SELECT n, CONCAT('c', n % 500), n * 1.25, NOW(6) - INTERVAL n SECOND, REPEAT('x', n % 50) FROM s;
INSERT INTO d16.orders_h SELECT id, customer, amount, created FROM d16.orders;
```

The recursive CTE needs `cte_max_recursion_depth >= 100000` on the source
(a session variable). Record any refusal of the `SECONDARY_ENGINE`
clauses: `$R/2-tables.txt`.

### 3. The initial copy and replication

1. The dump, with the GTID set, consistent:

   ```bash
   mysqldump -h $SRC -u $ADMIN -p --ssl-mode=REQUIRED --single-transaction \
     --set-gtid-purged=ON --triggers --routines --events --databases d16 \
     > $R/d16.sql 2> $R/3-dump.err
   ```

2. On the replica: load it, then replicate with GTID auto-position:

   ```bash
   $L -e "SET GLOBAL super_read_only = OFF; RESET BINARY LOGS AND GTIDS;"
   $L < $R/d16.sql
   ```

   ```sql
   -- on the replica
   CHANGE REPLICATION SOURCE TO SOURCE_HOST = '<SRC>', SOURCE_PORT = 3306,
     SOURCE_USER = 'repl', SOURCE_PASSWORD = '<REPL_PWD>',
     SOURCE_AUTO_POSITION = 1, SOURCE_SSL = 1;
   START REPLICA;
   SET GLOBAL super_read_only = ON;
   SHOW REPLICA STATUS\G
   ```

   If auto-position fails, write down the error, then use the file and
   position from the dump (`--source-data=2`) instead and note it.
3. Save `SHOW REPLICA STATUS\G` to `$R/3-replica-status.txt`.

### 4. The copies on the replica

```sql
-- on the replica
SET GLOBAL super_read_only = OFF;
SET sql_log_bin = 0;
ALTER TABLE d16.orders SECONDARY_LOAD;
ALTER TABLE d16.orders_h SECONDARY_LOAD;
SET sql_log_bin = 1;
SET GLOBAL super_read_only = ON;
SELECT * FROM INFORMATION_SCHEMA.DUCKDB_TABLES;
```

Record any refusal (it names the setting it misses): `$R/4-load.txt`.

### 5. DML from the source

On the source, a mix (repeat a few times, a few minutes apart):

```sql
-- on the source
UPDATE d16.orders SET amount = amount + 1 WHERE id % 7 = 0;
DELETE FROM d16.orders WHERE id % 13 = 0;
INSERT INTO d16.orders (id, customer, amount, created, note)
  SELECT id + 1000000, customer, amount, NOW(6), NULL FROM d16.orders WHERE id % 11 = 0;
UPDATE d16.orders_h SET customer = CONCAT(customer, '-u') WHERE id % 5 = 0;
-- one large transaction
BEGIN; UPDATE d16.orders SET note = REPEAT('y', 100) WHERE id <= 50000; COMMIT;
```

Then on the replica:

```sql
SELECT duckdb_check_copy('d16.orders'), duckdb_check_copy('d16.orders_h');
SELECT COUNT(*), SUM(amount) FROM d16.orders;           -- offloaded
EXPLAIN FORMAT=TREE SELECT COUNT(*), SUM(amount) FROM d16.orders;
```

Expected: both copies identical. Save to `$R/5-dml.txt`.

### 6. What else arrives from RDS

The replica's binary log shows every transaction RDS sends, its own
included:

```bash
# on the replica: the tables written by replicated transactions, by count
mysqlbinlog --base64-output=decode-rows -v <replica binlog files of the test> \
  | grep -oE '^### (INSERT INTO|UPDATE|DELETE FROM) `[^`]+`\.`[^`]+`' \
  | sort | uniq -c | tee $R/6-tables-written.txt
```

Expected: the `d16` tables and RDS's own tables (heartbeat and so on).
Writes to tables without a copy are ignored by the applier; check the
replica's error log for any DuckDB message:
`grep -i duckdb <error log> > $R/6-error-log.txt`.

### 7. The source's row image (does it matter?)

Only if RDS lets us change it (step 1):

1. On the source set `binlog_row_image = MINIMAL` (parameter group,
   dynamic), then repeat the DML of step 5.
2. On the replica, `duckdb_check_copy` on both tables, and check that the
   replica's binary log still has full row images:

   ```bash
   mysqlbinlog --base64-output=decode-rows -v <latest replica binlog> | grep -A12 '^### UPDATE' | head -40
   ```

3. Do the same with `binlog_row_metadata = MINIMAL` on the source.
4. Put both back to FULL.

Expected (our hypothesis): the copies stay identical, because the replica
logs its own full rows and full metadata. Save to `$R/7-row-image.txt`.

### 8. Tagged purges (history)

```sql
-- on the source, as the master user
GRANT TRANSACTION_GTID_TAG ON *.* TO '<ADMIN>'@'%';     -- refused? write down the error
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM d16.orders_h WHERE id <= 1000;
SET gtid_next = 'AUTOMATIC';
```

On the replica:

```sql
SET duckdb_history_scope = FULL;            -- needs DUCKDB_HISTORY_READER (grant it with sql_log_bin = 0)
SELECT COUNT(*) FROM d16.orders_h WHERE id <= 1000;     -- expected 1000: archived, not deleted
SET duckdb_history_scope = LIVE;
SELECT COUNT(*) FROM d16.orders_h WHERE id <= 1000;     -- expected 0
```

If the GRANT or the `SET gtid_next` is refused on RDS, history tables
cannot be purged from an RDS source: write down the exact error
(`$R/8-tags.txt`). Step 13 tries Aurora 8.4.10+, where the documentation
says it works.

### 9. DDL from the source

```sql
-- on the source
ALTER TABLE d16.orders ADD COLUMN status TINYINT NOT NULL DEFAULT 0;
UPDATE d16.orders SET status = 1 WHERE id % 3 = 0;
ALTER TABLE d16.orders_h MODIFY amount DECIMAL(14,2);
```

On the replica: `SELECT * FROM INFORMATION_SCHEMA.DUCKDB_TABLES`, then
`duckdb_check_copy` on both tables (the history table keeps its archived
rows: check the FULL count of step 8 again). Save to `$R/9-ddl.txt`.

### 10. Compressed binary logs

If `binlog_transaction_compression` can be set on the source: set it ON,
repeat the DML of step 5, check both copies (`$R/10-compression.txt`).

### 11. Interruptions

1. `STOP REPLICA` for 30 minutes while the source keeps writing, then
   `START REPLICA`: copies identical after the catch-up.
2. Restart the replica server: copies identical.
3. Reboot the RDS instance (and, if it is Multi-AZ, a reboot with
   failover): replication resumes by GTID; copies identical.
4. Optional, destructive for the test: set retention to 1 hour, stop the
   replica for more than an hour of writes and at least one binary log
   rotation (RDS purges rotated logs older than the retention), then
   start it: write down the replication error (expected 1236). The replica
   then needs a new dump; the copies are reloaded.

Save the outcome of each to `$R/11-interruptions.txt`.

### 12. Lag under a small load

A sysbench `oltp_write_only` on the source for 30 minutes (one table of
the test database with `SECONDARY_ENGINE = duckdb`, loaded on the
replica), and every minute on the replica:

```sql
SHOW REPLICA STATUS\G      -- Seconds_Behind_Source
SHOW GLOBAL STATUS LIKE 'duckdb_apply%';
```

Save to `$R/12-lag.txt`. This is about stability over the network, not
throughput (DWL#11 measures that).

### 13. Aurora MySQL 8.4 (optional)

The same steps with an Aurora MySQL 8.4 cluster (8.4.10 or later for step
8). What differs:

- Parameters are in the DB **cluster** parameter group; `binlog_format`
  needs a writer reboot.
- Binary log retention up to 2160 hours.
- The replication user's host is an IP address.
- Dump from the writer, or from a clone as AWS's page describes.
- If `aurora_enhanced_binlog = 1`: also check step 11 after a restore.

### 14. Cleanup

Delete the RDS instance (and its final snapshot if none is wanted), the
parameter group, the security group rule, any EC2 replica. On the
replica: `STOP REPLICA; RESET REPLICA ALL;`.

## 3. What to send back

The `$R` directory (no passwords in it), plus for each step: pass, fail or
not possible, and the exact error when a setting or statement was
refused. Then we decide together: support it (and write the procedure in
the manual's Replicas page), support it with limits (for example without
history tables on RDS), or drop it.
