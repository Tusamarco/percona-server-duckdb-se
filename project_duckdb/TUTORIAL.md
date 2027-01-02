# DuckDB secondary engine: tutorial

Copyright (c) 2026-present, Marco Tusa.

A step by step guide to the DuckDB secondary engine plugin of Percona
Server 9.7 (beta, branch `duckdb-beta`, as on 2026-12-26): build it, start a server with it, create
tables with and without history, query them on InnoDB and on DuckDB, delete
with and without archiving, archive whole partitions, then every variable,
every status variable, how to debug, and what the plugin can and cannot do.

Every command block can be copied and pasted as it is. Shell blocks use the
variables of step 0; SQL blocks are pasted into the client opened with
`m tut` (step 2.5). Each SQL block sets the session variables it needs, so
the blocks can also be run alone.

For the details behind each step: the [reference manual](https://tusamarco.github.io/percona-server-duckdb-se/); for the
design: `duckdb-secondary-engine-design.md` and the worklogs `DWL-*.md`.

Contents:

0. Variables used by the commands
1. Build
2. Install a server with the plugin
3. A table without history
4. Queries: InnoDB or DuckDB
5. Changes: how DuckDB follows InnoDB
6. A table with history
7. Delete without and with archiving
8. Archiving with partitions
9. DDL, unload, drop
10. System variables, one by one
11. Status variables, one by one
12. Debugging
13. Read the lake when MySQL is down
14. What can and cannot be done
15. Clean up

---

## 0. Variables used by the commands

Set them once in each shell you use (change the paths to yours):

```bash
export SRC=$HOME/src/percona-server              # source tree, branch duckdb-beta
export BUILD=$HOME/src/percona-server-build      # build directory
export BASE=$HOME/duckdb_tutorial                # the tutorial server
m() { "$BUILD/runtime_output_directory/mysql" -S "$BASE/mysql.sock" -uroot "$@"; }
```

`m` is the client connected to the tutorial server: `m` alone opens it,
`m tut` opens it on the database `tut`, `m -e "..."` runs one statement.

---

## 1. Build

### 1.1 Requirements

- A compiler with C++23 (the reference build uses clang 21) and CMake.
- About 10 GB of disk for the build directory. The first build compiles
  DuckDB and takes long; later builds reuse it.

### 1.2 Get the DuckDB sources (git submodules)

```bash
cd "$SRC"
git submodule update --init extra/duckdb/duckdb   # DuckDB, the only one the plugin needs
```

### 1.3 Configure

```bash
mkdir -p "$BUILD" && cd "$BUILD"
cmake "$SRC" \
  -DCMAKE_C_COMPILER=clang-21 -DCMAKE_CXX_COMPILER=clang++-21 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DWITH_DUCKDB=ON \
  -DWITH_UNIT_TESTS=ON
```

| CMake option | Meaning |
|---|---|
| `WITH_DUCKDB=ON` | Builds DuckDB and the plugin. Without it nothing DuckDB-related is built. |
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` or `Release` for speed; `Debug` for development (much slower queries and loads). |
| `DUCKDB_BUILD_TYPE` | Optional: build type of DuckDB alone (default: the server's). |
| `WITH_UNIT_TESTS=ON` | Also builds the plugin's unit tests `duckdb_apply-t`. |

### 1.4 Build

```bash
cd "$BUILD"
cmake --build . -j "$(nproc)"          # server, client, plugin
```

After a change in `storage/duckdb` only:

```bash
cd "$BUILD"
cmake --build . --target duckdb duckdb_apply-t -j "$(nproc)"
```

### 1.5 Check the build

```bash
cd "$BUILD"
ls -l plugin_output_directory/ha_duckdb.so            # the plugin library
./runtime_output_directory/duckdb_apply-t | tail -1   # [  PASSED  ] 54 tests.
```

The test suite (optional, long): see `storage/duckdb/mysql-test/duckdb/README.md`.

---

## 2. Install a server with the plugin

The plugin needs the binary log in row format with full metadata and GTIDs:
the DuckDB copy of a table is kept current by reading the binary log.

### 2.1 Directories

```bash
mkdir -p "$BASE"/{data,logs,plugins,duckdb_data}
chmod 750 "$BASE/duckdb_data"      # the plugin warns about a world-readable lake
ln -sf "$BUILD/plugin_output_directory/ha_duckdb.so" "$BASE/plugins/"
```

### 2.2 Configuration file

```bash
cat > "$BASE/my.cnf" <<EOF
[mysqld]
datadir                   = $BASE/data
socket                    = $BASE/mysql.sock
port                      = 3410
mysqlx                    = OFF
pid-file                  = $BASE/mysqld.pid
log-error                 = $BASE/error.log
plugin-dir                = $BASE/plugins
server_id                 = 1

# required by the plugin (SECONDARY_LOAD checks them)
log_bin                   = $BASE/logs/binlog
binlog_format             = ROW
binlog_row_image          = FULL
binlog_row_metadata       = FULL
gtid_mode                 = ON
enforce_gtid_consistency  = ON
binlog_order_commits      = ON
sync_binlog               = 1
innodb_flush_log_at_trx_commit = 1

# recommended
binlog_expire_logs_seconds = 604800
log_error_verbosity        = 3
innodb_buffer_pool_size    = 1G
EOF
```

### 2.3 Initialize the data directory (without the plugin)

```bash
"$BUILD/runtime_output_directory/mysqld" --defaults-file="$BASE/my.cnf" --initialize-insecure
```

### 2.4 Add the plugin and start

```bash
cat >> "$BASE/my.cnf" <<EOF

# the DuckDB plugin
plugin-load-add                = ha_duckdb.so
loose-duckdb_data_path         = $BASE/duckdb_data
loose-duckdb_memory_limit      = 2G
loose-duckdb_threads           = 2
EOF
cat > "$BASE/start" <<EOF
#!/bin/bash
nohup "$BUILD/runtime_output_directory/mysqld" --defaults-file="$BASE/my.cnf" > /dev/null 2>&1 &
for i in \$(seq 60); do "$BUILD/runtime_output_directory/mysqladmin" -S "$BASE/mysql.sock" -uroot ping > /dev/null 2>&1 && break; sleep 1; done
EOF
cat > "$BASE/stop" <<EOF
#!/bin/bash
"$BUILD/runtime_output_directory/mysqladmin" -S "$BASE/mysql.sock" -uroot shutdown
EOF
chmod +x "$BASE/start" "$BASE/stop"
"$BASE/start"
```

`duckdb_memory_limit` and `duckdb_threads` are mandatory: without them the
plugin is not loaded (the error log says why) and the server starts without
it. Keep the `loose-` prefix: without it the server refuses to start when
the plugin is missing.

### 2.5 Check that the plugin runs

```bash
m -e "SELECT PLUGIN_NAME, PLUGIN_STATUS, PLUGIN_TYPE FROM information_schema.PLUGINS WHERE PLUGIN_NAME LIKE 'duckdb%'"
m -e "SHOW GLOBAL STATUS LIKE 'duckdb_enabled'; SHOW GLOBAL STATUS LIKE 'duckdb_lake_path'"
grep -i duckdb "$BASE/error.log" | tail -5
```

Expected: `duckdb` (STORAGE ENGINE), `duckdb_guard` (AUDIT),
`DUCKDB_TABLES` and `DUCKDB_HISTORY_REQUESTS` (INFORMATION SCHEMA) ACTIVE;
`duckdb_enabled` ON; the error log shows `DuckDB repository:
file=.../repository.duckdb, created=yes, executor threads=N` and `binlog
reader started`.

The four plugins in the library:

| Plugin | What it is |
|---|---|
| `duckdb` | The secondary engine: copies, applier, query offload. |
| `duckdb_guard` | Audit plugin: keeps queries on history tables under `duckdb_history_scope=FULL` in DuckDB (section 6). |
| `DUCKDB_TABLES` | The table `INFORMATION_SCHEMA.DUCKDB_TABLES` (section 11). |
| `DUCKDB_HISTORY_REQUESTS` | The table `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`: history maintenance requests (section 7). |

The lake (where DuckDB keeps the copies) is the directory
`duckdb_data_path`: one native DuckDB database file, `repository.duckdb` (with its
WAL `repository.duckdb.wal`), and `tmp/` for spills.

Create the tutorial database:

```bash
m -e "CREATE DATABASE tut"
```

---

## 3. A table without history

A **classic copy**: DuckDB holds the same rows as InnoDB. Deleted rows
disappear from both.

### 3.1 Create the table

The table lives in InnoDB as always; `SECONDARY_ENGINE = duckdb` declares
that it may have a DuckDB copy. A primary key is required.

```sql
CREATE TABLE orders (
  id        BIGINT PRIMARY KEY,
  customer  INT NOT NULL,
  region    VARCHAR(20) NOT NULL,
  status    ENUM('new','paid','shipped','returned') NOT NULL,
  amount    DECIMAL(10,2) NOT NULL,
  placed_at DATETIME NOT NULL
) SECONDARY_ENGINE = duckdb;
```

### 3.2 Fill it

```sql
SET SESSION cte_max_recursion_depth = 1000000;
INSERT INTO orders
WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 300000)
SELECT n, n % 5000, ELT(n % 4 + 1, 'north', 'south', 'east', 'west'),
       n % 4 + 1, (n % 1000) / 10, TIMESTAMP '2024-01-01 00:00:00' + INTERVAL n MINUTE
FROM s;
```

### 3.3 Load the copy

```sql
ALTER TABLE orders SECONDARY_LOAD;
```

The load copies the InnoDB rows into the lake. From then on the plugin's
applier keeps the copy current from the binary log. Check:

```sql
SELECT TABLE_NAME, STATE, RETAIN_HISTORY, PRIMARY_KEY, WEIGHT_COLUMNS
  FROM information_schema.DUCKDB_TABLES WHERE TABLE_SCHEMA = 'tut';
SELECT TABLE_NAME, CREATE_OPTIONS FROM information_schema.TABLES
 WHERE TABLE_SCHEMA = 'tut' AND TABLE_NAME = 'orders';   -- SECONDARY_LOAD="1"
```

`WEIGHT_COLUMNS` lists `region`, `status`: columns with a collation DuckDB
cannot compare itself (`utf8mb4_0900_ai_ci`, the default) get a hidden
column with MySQL's sort weight, so results follow MySQL's collation.

A table can also get the engine later: `ALTER TABLE t SECONDARY_ENGINE =
duckdb;` then `ALTER TABLE t SECONDARY_LOAD;`.

---

## 4. Queries: InnoDB or DuckDB

### 4.1 The three modes of `use_secondary_engine`

```sql
SET SESSION use_secondary_engine = OFF;      -- always InnoDB
SELECT region, COUNT(*), SUM(amount) FROM orders GROUP BY region ORDER BY region;

SET SESSION use_secondary_engine = FORCED;   -- always DuckDB, or an error
SELECT region, COUNT(*), SUM(amount) FROM orders GROUP BY region ORDER BY region;

SET SESSION use_secondary_engine = ON;       -- default: DuckDB when worth it
SELECT region, COUNT(*), SUM(amount) FROM orders GROUP BY region ORDER BY region;
```

The results are identical; the client shows the time of each. To see which
engine answered, look at the counter before and after:

```sql
SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries';
```

### 4.2 When ON sends a query to DuckDB

With ON a query runs in DuckDB when its tables all have a loaded copy, the
plugin can translate it exactly, and one of these holds:

- MySQL's estimated cost is above `secondary_engine_cost_threshold`
  (default 100000);
- MySQL's plan reads a loaded table of at least `duckdb_offload_min_rows`
  rows (default 1,000,000) by a full scan, full index scan or non-unique
  index lookup.

The table has 300,000 rows, below the default `duckdb_offload_min_rows`,
but the query below reads all of them: MySQL's cost estimate (about
303,000) is above the threshold, so it runs in DuckDB with the defaults
too. Lowering `duckdb_offload_min_rows` matters for cheaper plans, such as
the full scan of section 4.5 (cheaper only because it groups by an integer):

```sql
SET SESSION use_secondary_engine = ON;
SET SESSION duckdb_offload_min_rows = 100000;
SELECT status, COUNT(*), AVG(amount) FROM orders GROUP BY status ORDER BY status;
SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries';
SET SESSION duckdb_offload_min_rows = DEFAULT;
```

Primary key lookups and small index ranges stay on InnoDB, where they are
fast.

### 4.3 See the plan

```sql
SET SESSION use_secondary_engine = FORCED;
EXPLAIN FORMAT=TREE SELECT region, SUM(amount) FROM orders WHERE customer < 100 GROUP BY region;
SHOW WARNINGS;
```

The notes give the DuckDB SQL the plugin generated and DuckDB's own plan.

### 4.4 When a query is not offloaded

```sql
SET SESSION use_secondary_engine = FORCED;
SELECT UPPER(region), COUNT(*) FROM orders WHERE id < 10 GROUP BY UPPER(region);
```

With FORCED the error says why (here `unsupported_function:upper`: DuckDB
maps case differently, `upper('ß')` is `ẞ` there). With ON the same query
runs on InnoDB, and the reason is kept:

```sql
SET SESSION use_secondary_engine = ON;
SET SESSION secondary_engine_cost_threshold = 0;
SELECT UPPER(region) AS r, COUNT(*) FROM orders WHERE id < 10 GROUP BY UPPER(region) ORDER BY r;
SHOW GLOBAL STATUS LIKE 'duckdb_offload_last_refusal';
SHOW GLOBAL STATUS LIKE 'duckdb_offload_refused';
SET SESSION secondary_engine_cost_threshold = DEFAULT;
```

The optimizer trace has the generated SQL or the reason too:

```sql
SET SESSION use_secondary_engine = FORCED, optimizer_trace = 'enabled=on';
SELECT COUNT(*) FROM orders WHERE region = 'NORTH';
SELECT JSON_PRETTY(JSON_EXTRACT(TRACE, '$**.duckdb_offload')) AS duckdb FROM information_schema.OPTIMIZER_TRACE;
SET SESSION optimizer_trace = 'enabled=off';
```

Read the trace right after the query: the next statement (even a `SET`)
replaces it. `region = 'NORTH'` matched `north`: the comparison follows the
column's case-insensitive collation, as on InnoDB; the trace shows how, a
comparison on the hidden weight column `__w_region`.

### 4.5 Change when MySQL uses DuckDB

With ON, MySQL estimates what the query would cost on InnoDB. It sends the
query to DuckDB when that cost is above `secondary_engine_cost_threshold`
(default 100000), or when the plan scans a loaded table of at least
`duckdb_offload_min_rows` rows (default 1,000,000). See the estimate and the
decision:

```sql
SET SESSION use_secondary_engine = OFF;
SELECT customer, SUM(amount) FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SHOW SESSION STATUS LIKE 'Last_query_cost';      -- InnoDB's estimated cost

SET SESSION use_secondary_engine = ON, optimizer_trace = 'enabled=on';
SELECT customer, SUM(amount) FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SELECT JSON_EXTRACT(TRACE, '$**.secondary_engine_not_used') AS not_used FROM information_schema.OPTIMIZER_TRACE;
SET SESSION optimizer_trace = 'enabled=off';
```

`not_used` shows the cost, the threshold and the reason the query stayed
on InnoDB (empty when it went to DuckDB). Lower the limits where they
should apply:

```sql
-- this session
SET SESSION secondary_engine_cost_threshold = 10000;
SELECT customer, SUM(amount) FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries';
SET SESSION secondary_engine_cost_threshold = DEFAULT;

-- one query, with an optimizer hint
SELECT /*+ SET_VAR(secondary_engine_cost_threshold = 0) */ customer, SUM(amount)
  FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SELECT /*+ SET_VAR(duckdb_offload_min_rows = 100000) */ customer, SUM(amount)
  FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SELECT /*+ SET_VAR(use_secondary_engine = FORCED) */ customer, SUM(amount)
  FROM orders GROUP BY customer ORDER BY 2 DESC LIMIT 3;
SHOW GLOBAL STATUS LIKE 'duckdb_offload_queries';
```

A hint on a `duckdb_` variable works on Percona Server, which this
tutorial uses. MySQL does not let `SET_VAR` set plugin variables: there
the plugin refuses the statement (instead of letting the server ignore the
hint), and `SET SESSION` is the way (manual, Queries, "SET_VAR on Percona
Server and MySQL").

For every new session, and after restarts (`SET PERSIST` writes
`mysqld-auto.cnf`):

```sql
SET PERSIST secondary_engine_cost_threshold = 10000;
SET PERSIST duckdb_offload_min_rows = 100000;
-- back to the defaults
RESET PERSIST secondary_engine_cost_threshold;
RESET PERSIST duckdb_offload_min_rows;
SET GLOBAL secondary_engine_cost_threshold = DEFAULT, duckdb_offload_min_rows = DEFAULT;
```

Guidelines: 0 sends every query the plugin can translate to DuckDB (each
pays about a millisecond to start in DuckDB); primary key lookups and short
index ranges are fast on InnoDB and stay there with the defaults;
`duckdb_offload_min_rows = 0` turns its rule off.

### 4.6 Text search with LIKE

LIKE runs in DuckDB under every collation, with MySQL's own rules: the
plugin runs MySQL's LIKE code inside DuckDB (since DWL-09 step 2a). A
small table of names shows what those rules are:

```sql
CREATE TABLE customers (id INT PRIMARY KEY, name VARCHAR(40) NOT NULL, city VARCHAR(40) NOT NULL)
  SECONDARY_ENGINE = duckdb;
INSERT INTO customers VALUES
  (1, 'José García', 'Málaga'), (2, 'jose garcia', 'Malaga'), (3, 'JOSE GARCÍA', 'MÁLAGA'),
  (4, 'Jürgen Groß', 'Straße 5, Köln'), (5, 'Jurgen Gross', 'Strasse 5, Koln'),
  (6, 'Ayşe Yıldız', 'İstanbul'), (7, 'Ayse Yildiz', 'Istanbul'),
  (8, 'Zoë 100% Smith', 'Zürich'), (9, 'Zoe_Smith', 'Zurich');
ALTER TABLE customers SECONDARY_LOAD;
SET SESSION use_secondary_engine = FORCED;   -- DuckDB, or an error
```

The columns have the default collation, `utf8mb4_0900_ai_ci`: accents and
case do not count.

```sql
SELECT id, name FROM customers WHERE name LIKE 'jose%' ORDER BY id;
-- 1 José García, 2 jose garcia, 3 JOSE GARCÍA

SELECT id, city FROM customers WHERE city LIKE 'istanbul' ORDER BY id;
-- 6 İstanbul, 7 Istanbul
```

LIKE compares **character by character**, which is not always what `=`
does. Under this collation `'ß' = 'ss'`, but for LIKE `ß` is one
character and `ss` two:

```sql
SELECT id, city FROM customers WHERE city = 'strasse 5, koln' ORDER BY id;
-- 4 Straße 5, Köln, 5 Strasse 5, Koln          (= : ß equals ss)

SELECT id, city FROM customers WHERE city LIKE 'strasse%' ORDER BY id;
-- 5 Strasse 5, Koln                           (LIKE: ß is not ss)

SELECT id, city FROM customers WHERE city LIKE 'stra_e%' ORDER BY id;
-- 4 Straße 5, Köln                            (_ matches the one character ß)

SELECT id, name FROM customers WHERE name LIKE '%gross' ORDER BY id;
-- 5 Jurgen Gross
```

That is MySQL's behaviour, and InnoDB gives the same rows: compare with
`SET SESSION use_secondary_engine = OFF` and the same queries.

A COLLATE clause changes the rules for one condition, here accents and
case count:

```sql
SELECT id, name FROM customers WHERE name LIKE 'José%' COLLATE utf8mb4_0900_as_cs ORDER BY id;
-- 1 José García
```

`%` and `_` in the data need an escape: `\` by default, or any character
with ESCAPE:

```sql
SELECT id, name FROM customers WHERE name LIKE '%100\%%' ORDER BY id;          -- 8 Zoë 100% Smith
SELECT id, name FROM customers WHERE name LIKE 'Zoe!_%' ESCAPE '!' ORDER BY id; -- 9 Zoe_Smith
```

See what DuckDB runs:

```sql
EXPLAIN FORMAT=TREE SELECT COUNT(*) FROM customers WHERE name LIKE 'jose%';
SHOW WARNINGS;
```

The note `DuckDB SQL` shows the condition as `mysql_like(t0."name",
'\x6A\x6F\x73\x65\x25'::BLOB, 92, 255)`: the pattern (`jose%`, in the
collation's character set), the escape character (92 is `\`) and the
collation (255 is `utf8mb4_0900_ai_ci`). On binary collations
(`utf8mb4_bin`, `latin1_bin` ...) the plugin uses DuckDB's own LIKE,
which is the same there.

What stays on InnoDB (with FORCED, an error with the reason): a pattern
that is not a constant (`name LIKE city`), a pattern with more than 256
`%` (`like_pattern_wildcards`), LIKE on binary strings (`VARBINARY`,
`BLOB`):

```sql
SELECT COUNT(*) FROM customers WHERE name LIKE REPEAT('%', 300);
-- ERROR 3877: ... cannot run this query: like_pattern_wildcards
```

INSTR, LOCATE and POSITION search with the same rules (since DWL-09
step 2d); positions count characters:

```sql
SELECT id, name, LOCATE('garcia', name) AS pos FROM customers WHERE id <= 3 ORDER BY id;
-- 6 for José García, jose garcia and JOSE GARCÍA
SELECT id, city, INSTR(city, 'koln') AS pos FROM customers WHERE id IN (4, 5) ORDER BY id;
-- 11 for Straße 5, Köln (ß is one character), 12 for Strasse 5, Koln
SELECT id, LOCATE('a', name, 5) AS from_5 FROM customers WHERE id <= 3 ORDER BY id;
-- 7: the first a (or á) from the fifth character
SELECT id, name FROM customers WHERE LOCATE('smith', name) > 0 ORDER BY id;
-- 8 Zoë 100% Smith, 9 Zoe_Smith
```

The next section uses the same table.

### 4.7 Text expressions: compare, group and sort by MySQL's rules

Comparing, grouping or sorting a **column** follows its collation in
DuckDB through the column's hidden weight (section 3.3). A text
**expression** (`LEFT(name, 4)`, `SUBSTRING(city, 2)`, `CONCAT(...)`) has
no stored weight: the plugin computes MySQL's weight in DuckDB, with
MySQL's own code (since DWL-09 step 2b). With the table of 4.6:

```sql
SET SESSION use_secondary_engine = FORCED;

SELECT id, name FROM customers WHERE LEFT(name, 4) = 'JOSE' ORDER BY id;
-- 1 José García, 2 jose garcia, 3 JOSE GARCÍA

SELECT id, city FROM customers ORDER BY SUBSTRING(city, 2), id;
-- 1 Málaga, 2 Malaga, 3 MÁLAGA, 6 İstanbul, 7 Istanbul, 4 Straße 5, Köln, ...

SELECT id, CASE city WHEN 'malaga' THEN 'Spain' WHEN 'istanbul' THEN 'Türkiye'
                     ELSE 'other' END AS country
  FROM customers ORDER BY id;
-- 1-3 Spain, 6-7 Türkiye, the others: other
```

`IN (SELECT ...)` too, when both sides have the same collation:

```sql
CREATE TABLE vip (name VARCHAR(40) PRIMARY KEY) SECONDARY_ENGINE = duckdb;
INSERT INTO vip VALUES ('JOSE GARCIA'), ('zoe_smith');
ALTER TABLE vip SECONDARY_LOAD;
SELECT id, name FROM customers WHERE name IN (SELECT name FROM vip) ORDER BY id;
-- 1 José García, 2 jose garcia, 3 JOSE GARCÍA, 9 Zoe_Smith
```

The DuckDB SQL shows the weight being computed:

```sql
EXPLAIN FORMAT=TREE SELECT id FROM customers WHERE LEFT(name, 4) = 'JOSE';
SHOW WARNINGS;
-- ... WHERE (mysql_weight(left(t0."name", 4), 255) = '\x1D\x4C\x1D\xDD\x1E\x71\x1C\xAA'::BLOB)
```

The constant's weight is computed once by MySQL when the query is
planned; the expression's weight row by row in DuckDB, and they are
compared as bytes.

**Grouping shows one spelling per group.** `GROUP BY LEFT(city, 3)` puts
`Mál`, `Mal` and `MÁL` in one group (equal under the collation). Counting
runs in DuckDB:

```sql
SELECT COUNT(*) AS n, MIN(id) FROM customers GROUP BY LEFT(city, 3) ORDER BY MIN(id);
-- 3 1, 2 4, 2 6, 2 8
```

Showing the grouped value is a choice: MySQL shows the spelling of the
first row it meets, which depends on its plan, so `Mál`, `Mal` and `MÁL`
are all correct answers for that group. `duckdb_grouped_spelling` decides
(since 2026-12-02):

```sql
-- ANY (default): DuckDB shows one of the group's spellings
SELECT LEFT(city, 3) AS c, COUNT(*) FROM customers GROUP BY LEFT(city, 3) ORDER BY MIN(id);
-- e.g. Mál 3, Str 2, İst 2, Zür 2  (or Mal 3, ...: the same value for the collation)

-- STRICT: InnoDB's spelling or InnoDB; with FORCED an error
SET SESSION duckdb_grouped_spelling = STRICT;
SELECT LEFT(city, 3) AS c, COUNT(*) FROM customers GROUP BY LEFT(city, 3) ORDER BY MIN(id);
-- FORCED: ERROR 3877: ... grouped_string_value_in_join: a group holds values
--         that are equal under the collation but stored differently ...
SET SESSION use_secondary_engine = ON;
SELECT LEFT(city, 3) AS c, COUNT(*) FROM customers GROUP BY LEFT(city, 3) ORDER BY MIN(id);
-- InnoDB answers: Mál 3, Str 2, İst 2, Zür 2
SET SESSION duckdb_grouped_spelling = DEFAULT, use_secondary_engine = FORCED;
```

Use `STRICT` when results must match InnoDB byte for byte (comparisons,
tests); `ANY` serves more queries from DuckDB and changes no meaning.
With `STRICT`, groups with a single spelling are still shown from
DuckDB.

Not yet in DuckDB (they run on InnoDB): UPPER / LOWER, and `IN (SELECT
...)` mixing two collations. The next section uses the same tables.

### 4.8 DISTINCT, UNION, INTERSECT and EXCEPT on text

`SELECT DISTINCT` and the set operations compare rows, and text compares
by the collation: `Málaga`, `Malaga` and `MÁLAGA` are one value. They run
in DuckDB on the collation keys (since DWL-09 step 2c), with the tables of
4.6 and 4.7:

```sql
SET SESSION use_secondary_engine = FORCED;

SELECT DISTINCT city FROM customers ORDER BY city;
-- İstanbul, Málaga, Straße 5, Köln, Zürich: 4 values (Istanbul and İstanbul,
-- Strasse and Straße are equal under utf8mb4_0900_ai_ci)

SELECT DISTINCT LEFT(city, 3) AS c, COUNT(*) AS n FROM customers GROUP BY city ORDER BY c;
-- İst 2, Mál 3, Str 2, Zür 2     (DISTINCT after GROUP BY and COUNT)

SELECT name FROM customers INTERSECT SELECT name FROM vip ORDER BY 1;
-- José García, Zoe_Smith          (the values come from the left query)

SELECT name FROM customers EXCEPT SELECT name FROM vip ORDER BY 1;
-- Ayse Yildiz, Ayşe Yıldız, Jürgen Groß, Zoë 100% Smith
```

Groß and Gross are one value (`ß` equals `ss` for `=`), shown once; Ayşe
Yıldız and Ayse Yildiz are two: the dotless `ı` is another letter than
`i` under this collation. InnoDB gives the same rows (`SET SESSION
use_secondary_engine = OFF`).

UNION, INTERSECT ALL and EXCEPT ALL too, also chained and mixed with
UNION ALL; NULLs match each other, as in every set operation:

```sql
SELECT COUNT(*) FROM (SELECT name FROM customers UNION SELECT name FROM vip) u;   -- 6
SELECT name FROM customers INTERSECT ALL SELECT name FROM vip ORDER BY 1;          -- José García, Zoe_Smith
```

Which spelling a group shows follows `duckdb_grouped_spelling` (4.7):
with `ANY` one of them, with `STRICT` a group of several spellings sends
the query to InnoDB:

```sql
SET SESSION duckdb_grouped_spelling = STRICT;
SELECT DISTINCT city FROM customers ORDER BY city;
-- FORCED: ERROR 3877: ... grouped_string_value_in_join ...
SET SESSION duckdb_grouped_spelling = DEFAULT, use_secondary_engine = ON;
DROP TABLE customers, vip;
```

### 4.9 Window functions

ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST and NTILE run in
DuckDB (since DWL-09 step 1a), with PARTITION BY and ORDER BY following
MySQL's rules: text partitions and peers by the collation (`'north'` and
`'NORTH'` are one partition under `_ci`), NULLs first in ascending order
and last in descending, ENUM by its index; named windows (`WINDOW w AS
(...)`), windows over a GROUP BY result, and in ORDER BY. With the
`orders` table of section 3:

```sql
SET SESSION use_secondary_engine = FORCED;

-- The two best totals per region, ties included
SELECT region, customer, total, r, dr, rn FROM (
  SELECT region, customer, SUM(amount) AS total,
         RANK()       OVER (PARTITION BY region ORDER BY SUM(amount) DESC) AS r,
         DENSE_RANK() OVER (PARTITION BY region ORDER BY SUM(amount) DESC) AS dr,
         ROW_NUMBER() OVER (PARTITION BY region ORDER BY SUM(amount) DESC, customer) AS rn
  FROM orders GROUP BY region, customer) t
WHERE dr <= 2 ORDER BY region, rn;
-- east  998   5988.00  1  1  1
-- east  1998  5988.00  1  1  2      (five customers tie: RANK 1, DENSE_RANK 1)
-- ...
-- east  994   5964.00  6  2  6      (RANK jumps to 6, DENSE_RANK goes to 2)

-- Quartiles of the amounts per region
SELECT region, quartile, COUNT(*) AS n, MIN(amount) AS lo, MAX(amount) AS hi FROM (
  SELECT region, amount, NTILE(4) OVER (PARTITION BY region ORDER BY amount, id) AS quartile
  FROM orders) t
GROUP BY region, quartile ORDER BY region, quartile;
-- east 1 18750 0.20 25.00, east 2 18750 25.00 49.80, ...

-- Relative position; 'NORTH' finds 'north' (utf8mb4_0900_ai_ci)
SELECT customer, total, PERCENT_RANK() OVER w AS pr, CUME_DIST() OVER w AS cd
FROM (SELECT customer, SUM(amount) AS total FROM orders
      WHERE region = 'NORTH' GROUP BY customer) t
WINDOW w AS (ORDER BY total) ORDER BY total, customer LIMIT 7;
-- 0     0.00   0                     0.004
-- ...
-- 4     24.00  0.0040032025620496394 0.008
```

InnoDB gives the same rows. On a release build the first query takes
0.03 s in DuckDB against 0.62 s on InnoDB, the second 0.22 s against
3.46 s (300,000 rows, 2026-12-04).

ROW_NUMBER and NTILE number the rows that tie in the window's ORDER BY in
an order SQL leaves open: MySQL and DuckDB may number them differently.
End the window's ORDER BY with a unique column (`customer`, `id` above)
when the numbers must be repeatable.

COUNT, SUM, AVG, MIN and MAX run over a window too (since DWL-09 step
1b), with the frames MySQL accepts (ROWS, RANGE with a number, UNBOUNDED,
CURRENT ROW) and the standard's default frame when none is written (with
ORDER BY: from the start of the partition to the current row and its
peers). Over a GROUP BY result, an aggregate of the groups goes inside:

```sql
-- Daily totals, running total, average of the last 7 days
SELECT DATE(placed_at) AS day, SUM(amount) AS total,
       SUM(SUM(amount)) OVER (ORDER BY DATE(placed_at)) AS running,
       AVG(SUM(amount)) OVER (ORDER BY DATE(placed_at)
                              ROWS BETWEEN 6 PRECEDING AND CURRENT ROW) AS avg_7d
FROM orders GROUP BY DATE(placed_at) ORDER BY day LIMIT 3;
-- 2024-01-01  59608.00   59608.00  59608.000000
-- 2024-01-02  78968.00  138576.00  69288.000000
-- 2024-01-03  66328.00  204904.00  68301.333333

-- Share of each customer in the total of the region
SELECT region, customer, total,
       ROUND(100 * total / SUM(total) OVER (PARTITION BY region), 3) AS pct
FROM (SELECT region, customer, SUM(amount) AS total
      FROM orders GROUP BY region, customer) t
ORDER BY total DESC, customer LIMIT 3;
-- west  999   5994.00  0.160
-- west  1999  5994.00  0.160
-- west  2999  5994.00  0.160
```

AVG of a DECIMAL keeps MySQL's exact digits, as without a window. The
first query takes 0.04 s in DuckDB against 0.44 s on InnoDB, the second
0.09 s against 0.65 s (release build, 2026-12-04).

MIN / MAX of a `_ci` text over a window: equal values spelled differently
(`'Paris'`, `'paris'`) tie, and which one is shown follows
`duckdb_grouped_spelling` (4.7): `ANY` one of them, `STRICT` InnoDB.

LEAD / LAG, FIRST_VALUE, LAST_VALUE and NTH_VALUE run in DuckDB too
(since DWL-09 step 1c), and RANGE frames with an INTERVAL on a date:

```sql
-- Day over day: the previous day's total and the change
SELECT day, total, LAG(total) OVER (ORDER BY day) AS prev,
       total - LAG(total, 1, 0) OVER (ORDER BY day) AS change_
FROM (SELECT DATE(placed_at) AS day, SUM(amount) AS total
      FROM orders GROUP BY DATE(placed_at)) t
ORDER BY day LIMIT 3;
-- 2024-01-01  59608.00  NULL       59608.00
-- 2024-01-02  78968.00  59608.00   19360.00
-- 2024-01-03  66328.00  78968.00  -12640.00

-- The best and the second customer of each region
SELECT region, customer, total,
       FIRST_VALUE(customer) OVER w AS best, NTH_VALUE(customer, 2) OVER w AS second_
FROM (SELECT region, customer, SUM(amount) AS total
      FROM orders GROUP BY region, customer) t
WINDOW w AS (PARTITION BY region ORDER BY total DESC, customer
             ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING)
ORDER BY region, total DESC, customer LIMIT 3;
-- east  998   5988.00  998  1998
-- east  1998  5988.00  998  1998
-- east  2998  5988.00  998  1998

-- A rolling week by date, not by rows: days without orders do not count
SELECT day, total,
       SUM(total) OVER (ORDER BY day RANGE BETWEEN INTERVAL 6 DAY PRECEDING
                                           AND CURRENT ROW) AS week_total
FROM (SELECT DATE(placed_at) AS day, SUM(amount) AS total
      FROM orders GROUP BY DATE(placed_at)) t
ORDER BY day LIMIT 8;
-- ... 2024-01-07  79768.00  499816.00
--     2024-01-08  63128.00  503336.00     (2024-01-01 has left the week)
```

The three take 0.02-0.04 s in DuckDB against 0.35-0.66 s on InnoDB
(release build, 2026-12-05). LEAD / LAG give their default only beyond
the partition (a NULL value stays NULL); a default of another type is
converted as MySQL converts it (`LAG(d, 1, 'none')` on a DATE gives text).
Months in an INTERVAL clamp to the month's end, as in MySQL.

Not yet in DuckDB (they run on InnoDB): a LEAD / LAG default
that MySQL would print as the text of a DOUBLE or of fractional seconds;
JSON_ARRAYAGG / JSON_OBJECTAGG over a window (with the JSON functions).

### 4.10 Date differences, and MySQL's warnings

TIMESTAMPDIFF runs in DuckDB with MySQL's own rules (since DWL-09 step
3a). Up to WEEK it counts elapsed time; MONTH, QUARTER and YEAR count
complete calendar months, MySQL's way: a month is complete only when the
later day of month is not smaller (Jan 31 to Feb 29 is 0 months, although
DATE_ADD of one month to Jan 31 gives Feb 29):

```sql
SET SESSION use_secondary_engine = FORCED;

SELECT TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-02-29') AS jan31_feb29,
       TIMESTAMPDIFF(MONTH, '2024-01-31', '2024-03-01') AS jan31_mar1,
       TIMESTAMPDIFF(DAY,   '2024-01-31', '2024-03-01') AS days
FROM orders WHERE id = 1;
-- 0  1  30

-- Orders by age, in 30-day buckets
SELECT TIMESTAMPDIFF(DAY, placed_at, '2024-07-01') DIV 30 AS age_bucket,
       COUNT(*) AS n, SUM(amount) AS total
FROM orders GROUP BY age_bucket ORDER BY age_bucket LIMIT 4;
-- 0 81120 4057136.00, 1 43200 2163460.00, ...
```

The second query takes 0.02 s in DuckDB against 0.39 s on InnoDB
(release build, 2026-12-05).

Where MySQL gives NULL with a warning, a query run in DuckDB raises the
same warning (since step 3a): `SHOW WARNINGS` shows MySQL's code and
text, and the error log gets one Note line per such statement
(`log_error_verbosity = 3`):

```sql
SELECT id, DATE_ADD(placed_at, INTERVAL 7976 YEAR) AS far
FROM orders WHERE id IN (1, 300000) ORDER BY id;
-- 1  NULL
-- 300000  NULL
SHOW WARNINGS;
-- Warning 1441 Datetime function: datetime field overflow   (twice)
SET SESSION use_secondary_engine = ON;
```

With several warnings their order can differ from InnoDB's (DuckDB reads
rows in parallel). DuckDB raises each warning once per row; MySQL raises
it each time its plan evaluates the expression, which can be twice for an
expression in GROUP BY: DuckDB's count is then half of InnoDB's.

STR_TO_DATE runs in DuckDB too (since DWL-09 step 3c), through MySQL's own
parser: lenient as MySQL (`'5/1/2024'` matches `%d/%m/%Y`), English names,
week and day-of-year codes, and the same warnings. With imported dates
written as text:

```sql
CREATE TABLE imports (id BIGINT PRIMARY KEY, raw_date VARCHAR(30) NOT NULL,
                      amount DECIMAL(10,2) NOT NULL) SECONDARY_ENGINE = duckdb;
INSERT INTO imports
SELECT id, CASE WHEN id % 1000 = 0
                THEN CONCAT(DATE_FORMAT(placed_at, '%d/%m/%Y'), ' x')
                ELSE DATE_FORMAT(placed_at, '%e/%c/%Y') END, amount
FROM orders;
ALTER TABLE imports SECONDARY_LOAD;

SET SESSION use_secondary_engine = FORCED;
SELECT DATE_FORMAT(STR_TO_DATE(raw_date, '%d/%m/%Y'), '%Y-%m') AS month,
       COUNT(*) AS n, SUM(amount) AS total
FROM imports GROUP BY month ORDER BY month LIMIT 3;
-- 2024-01 44639 2218248.00, 2024-02 41760 2085432.00, 2024-03 44640 2239848.00

SELECT COUNT(*) AS n, COUNT(STR_TO_DATE(raw_date, '%d/%m/%Y')) AS parsed FROM imports;
-- 300000 300000, 300 warnings 1292 "Truncated incorrect date value"
--   (the ' x' after the date is ignored, as MySQL does)
SET SESSION use_secondary_engine = ON;
DROP TABLE imports;
```

`'1/1/2024'` matches `%d/%m/%Y` (one digit is enough, as in MySQL). The
grouped query takes 0.15 s in DuckDB against 0.46 s on InnoDB (release
build, 2026-12-07); on InnoDB it raises 600 warnings, as MySQL evaluates
the grouped expression twice per row, and in DuckDB 600 as well (checked
2026-12-17).

### 4.11 GROUP_CONCAT, BIT and statistical aggregates

GROUP_CONCAT runs in DuckDB with MySQL's rules (since DWL-09 step 6b):
values as MySQL prints them, ORDER BY and DISTINCT by the collation, the
separator, and the cut at `group_concat_max_len` (1024 bytes by default)
with warning 1260:

```sql
SET SESSION use_secondary_engine = FORCED;

-- The orders of each customer, newest first
SELECT customer, GROUP_CONCAT(id ORDER BY placed_at DESC SEPARATOR ' ') AS last_orders
FROM orders WHERE customer < 3 GROUP BY customer ORDER BY customer;
-- 0  300000 295000 290000 ...   (60 ids, about 420 bytes: under the cut)

-- Statuses per region, BIT_OR of the customers, spread of the amounts
SELECT region, GROUP_CONCAT(DISTINCT status ORDER BY status) AS statuses,
       BIT_OR(customer) AS any_bits, STDDEV_POP(amount) AS sd
FROM orders GROUP BY region ORDER BY region;
-- east   shipped   8190  28.867282518449798
-- north  new       8188  28.867282518449795   (InnoDB: 28.86728251845002)
-- ...
SET SESSION use_secondary_engine = ON;
```

The first query takes 0.02 s in DuckDB against 0.17 s on InnoDB, the
second 0.05 s against 0.68 s (release build, 2026-12-07).

STDDEV / VARIANCE are floating point in both engines, each with its own
running algorithm: the last digits differ (from the 14th significant
digit here; InnoDB's four regions, the same data, differ among themselves
there too). `duckdb_offload_float_aggregates = REFUSE` keeps them on
InnoDB. BIT_AND of no row is all ones (18446744073709551615) and BIT_OR /
BIT_XOR 0, as MySQL.

Without ORDER BY, GROUP_CONCAT follows the primary key on one table
(InnoDB's order in a plain scan); with several tables its order is
DuckDB's under `duckdb_grouped_spelling = ANY`, refused under STRICT. The
"Row N" of warning 1260 counts the values of the cut group, where MySQL
counts the rows of the whole statement in its own reading order.

### 4.12 Subtotals: WITH ROLLUP and GROUPING()

`WITH ROLLUP` (or `ROLLUP(...)`) adds a subtotal row for each level and a
grand total; `GROUPING(col)` is 1 in the rows where `col` is rolled up.
They run in DuckDB (since DWL-09 item 5), in MySQL's order when the query
has no ORDER BY (keys sorted, a subtotal after its group, the grand total
last):

```sql
SET SESSION use_secondary_engine = FORCED;

SELECT region, status, COUNT(*) AS n, SUM(amount) AS total,
       GROUPING(region, status) AS g
FROM orders GROUP BY region, status WITH ROLLUP;
-- east   shipped   75000   3750000.00  0
-- east   NULL      75000   3750000.00  1    (subtotal of east)
-- ...
-- west   NULL      75000   3757500.00  1
-- NULL   NULL     300000  14985000.00  3    (grand total)

SELECT IF(GROUPING(region) = 1, 'all regions', region) AS region_label,
       SUM(amount) AS total
FROM orders GROUP BY region WITH ROLLUP;
-- east 3750000.00, north 3735000.00, south 3742500.00, west 3757500.00,
-- all regions 14985000.00
SET SESSION use_secondary_engine = ON;
```

The first query takes 0.03 s in DuckDB against 0.57 s on InnoDB (release
build, 2026-12-08). Text keys roll up by the collation (`'b'` and `'B'`
are one group under `_ci`, one spelling shown, as for GROUP BY).

Over a join, an ENUM key of a ROLLUP needs an ORDER BY that names it:
MySQL's own order of such rows depends on its plan ([SQL support](https://tusamarco.github.io/percona-server-duckdb-se/using/sql-support/)).

`CUBE(...)` and `GROUPING SETS (...)`: MySQL 9.7 runs them only in a
secondary engine (error 6033 "not supported" on InnoDB); they run in
DuckDB (since DWL-09 step 5b):

```sql
SET SESSION use_secondary_engine = ON;

SELECT region, status, COUNT(*) AS n, GROUPING(region, status) AS g
FROM orders GROUP BY CUBE(region, status);
-- east   shipped   75000  0
-- east   NULL      75000  1    (subtotal of east)
-- ...
-- NULL   new       75000  2    (subtotal of new, all regions)
-- ...
-- NULL   NULL     300000  3    (grand total)

SELECT region, status, COUNT(*) AS n
FROM orders GROUP BY GROUPING SETS ((region), (status), ());
-- east NULL 75000 ... west NULL 75000, NULL new 75000 ... NULL returned
-- 75000, NULL NULL 300000
```

Without ORDER BY the rows come in the same order as ROLLUP's, extended to
every key (MySQL defines none: InnoDB cannot run these statements).

---

## 5. Changes: how DuckDB follows InnoDB

Write to the table as always; InnoDB is the only place data is written.
After the commit, the applier reads the transaction from the binary log and
applies it to the copy, usually within a second.

```sql
UPDATE orders SET amount = amount + 1 WHERE id <= 1000;
DELETE FROM orders WHERE id BETWEEN 1001 AND 2000;
INSERT INTO orders VALUES (900001, 1, 'north', 'new', 5.00, NOW());

SET SESSION use_secondary_engine = FORCED;
SELECT COUNT(*), SUM(amount) FROM orders;
SET SESSION use_secondary_engine = OFF;
SELECT COUNT(*), SUM(amount) FROM orders;
```

Same numbers. A query sent to DuckDB right after your own commit waits until
the applier has applied it (`duckdb_offload_wait_applied`, at most
`duckdb_offload_wait_timeout_ms`, 5 s by default).
Inside a transaction that has written, queries run on InnoDB (they must see
your uncommitted rows).

What the applier did:

```sql
SELECT VARIABLE_NAME, VARIABLE_VALUE FROM performance_schema.global_status
 WHERE VARIABLE_NAME IN ('duckdb_apply_reader_state', 'duckdb_apply_transactions_read',
   'duckdb_apply_changes', 'duckdb_apply_batches', 'duckdb_apply_rows_written',
   'duckdb_applied_gtid');
```

`duckdb_apply_reader_state` = `idle` means everything in the binary log is
in DuckDB.

### 5.1 No waiting needed

The copy follows InnoDB through the binary log, a little later. You do not
have to wait for it yourself:

- After your own DML, a query that runs in DuckDB first waits until your
  last commit is in the copy (`duckdb_offload_wait_applied`, section 10).
- After a DDL on a table with a copy, the applier follows it. RENAME, and
  column changes that keep the stored rows (ADD COLUMN with a constant
  default, DROP COLUMN, RENAME COLUMN, MODIFY with the same type), change
  the copy in place, in moments. Other DDL (a new type, TRUNCATE, DROP
  PARTITION ...) reloads the copy on the applier's refresh worker, which
  takes as long as a SECONDARY_LOAD; the other tables keep being applied.
  Your **next statement** waits until the copy is ready
  (`duckdb_ddl_wait_refresh`, section 10); the DDL itself returns at once.

While a statement waits, another session sees what for:

```sql
SHOW PROCESSLIST;     -- State: Waiting for DuckDB copy refresh of tut.orders: N of about M rows (P%), S s
SELECT TABLE_NAME, STATE, REFRESH_ROWS_DONE, REFRESH_ROWS_TOTAL
  FROM information_schema.DUCKDB_TABLES WHERE TABLE_SCHEMA = 'tut';
```

---

## 6. A table with history

A **history copy** keeps, next to the live rows, the rows you purge from
InnoDB: InnoDB stays small, DuckDB keeps everything for analysis.

### 6.1 Create and load

```sql
CREATE TABLE readings (
  id       BIGINT PRIMARY KEY,
  sensor   INT NOT NULL,
  read_at  DATETIME NOT NULL,
  value    DOUBLE NOT NULL
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';

SET SESSION cte_max_recursion_depth = 1000000;
INSERT INTO readings
WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 100000)
SELECT n, n % 50, TIMESTAMP '2024-01-01 00:00:00' + INTERVAL n MINUTE, (n % 997) / 10 FROM s;

ALTER TABLE readings SECONDARY_LOAD;
SELECT TABLE_NAME, STATE, RETAIN_HISTORY FROM information_schema.DUCKDB_TABLES WHERE TABLE_SCHEMA = 'tut';
```

### 6.2 Live rows and full history

`duckdb_history_scope` decides what a query sees in a history table:

- `LIVE` (default): the rows InnoDB has. Results are the same on both
  engines.
- `FULL`: live rows and archived rows. Only DuckDB has archived rows, so
  under FULL a query on a history table always runs in DuckDB, or fails
  with the reason (the `duckdb_guard` plugin sees to it).

FULL needs the privilege `DUCKDB_HISTORY_READER` (nobody has it until it is
granted, root included). Grant it, then reconnect (`m tut` again):

```sql
GRANT DUCKDB_HISTORY_READER ON *.* TO root@localhost;
```

---

## 7. Delete without and with archiving

### 7.1 Plain DELETE: the rows are gone everywhere

```sql
DELETE FROM readings WHERE id <= 100;

SET SESSION use_secondary_engine = ON, duckdb_history_scope = FULL;
SELECT COUNT(*) FROM readings;          -- 99900: deleted rows are not kept
SET SESSION duckdb_history_scope = LIVE;
```

A plain DELETE is a real delete, also on a history table.

### 7.2 Purge: delete from InnoDB, archive in DuckDB

A purge is a delete in a transaction whose GTID carries the tag
`duckdb_avoid_purge`. The rows leave InnoDB and stay in DuckDB as archived
rows (with the time of the purge). Setting a GTID tag needs the
`TRANSACTION_GTID_TAG` privilege.

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM readings WHERE read_at < '2024-02-01';
SET gtid_next = 'AUTOMATIC';
```

The tag covers exactly one transaction: the statement above, or everything
between `BEGIN` and `COMMIT` after the `SET`. Set it back to `AUTOMATIC`
right after, as above.

```sql
SET SESSION use_secondary_engine = OFF;
SELECT COUNT(*), MIN(read_at) FROM readings;                -- InnoDB: live rows only

SET SESSION use_secondary_engine = ON, duckdb_history_scope = LIVE;
SELECT COUNT(*), MIN(read_at) FROM readings;                -- the same

SET SESSION duckdb_history_scope = FULL;
SELECT COUNT(*), MIN(read_at) FROM readings;                -- live + archived
SELECT DATE(read_at) AS day, COUNT(*), AVG(value)
  FROM readings GROUP BY day ORDER BY day LIMIT 5;          -- history of January

SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ COUNT(*) FROM readings;   -- per query (Percona Server)
SET SESSION duckdb_history_scope = LIVE;
SHOW GLOBAL STATUS LIKE 'duckdb_apply_purge_transactions';
SHOW GLOBAL STATUS LIKE 'duckdb_apply_archived_rows';
```

Under FULL, what cannot run in DuckDB is stopped instead of running on
InnoDB with only the live rows:

```sql
SET SESSION duckdb_history_scope = FULL, use_secondary_engine = OFF;
SELECT COUNT(*) FROM readings;          -- error: FULL requires DuckDB execution
SET SESSION use_secondary_engine = ON;
UPDATE readings SET value = 0 WHERE id = 5000;   -- error: FULL is a read scope
SET SESSION duckdb_history_scope = LIVE;
```

A plain UPDATE never reaches archived rows: they are history. To correct
them, see 7.3.

### 7.3 Remove obsolete history

Archived rows are only in DuckDB, so no DELETE reaches them. The plugin's
functions do it, with the WHERE evaluated exactly as MySQL would. They need
the `DUCKDB_HISTORY_ADMIN` privilege (root does not have it either):

```sql
GRANT DUCKDB_HISTORY_ADMIN ON *.* TO root@localhost;

-- how many archived rows the statement would delete (nothing changes)
SELECT duckdb_history_count('DELETE FROM readings WHERE read_at < ''2024-01-15''', FALSE);

-- delete them from this server's copy
SELECT duckdb_history_delete('DELETE FROM readings WHERE read_at < ''2024-01-15''', FALSE);
-- -> request 1: N rows deleted

SET SESSION use_secondary_engine = ON, duckdb_history_scope = FULL;
SELECT COUNT(*), MIN(read_at) FROM readings;                -- history now starts on Jan 15
SET SESSION duckdb_history_scope = LIVE;

-- correct archived values (constants only)
SELECT duckdb_history_update('UPDATE readings SET value = 0 WHERE read_at < ''2024-01-20'' AND value < 0', FALSE);

SELECT ID, KIND, ROWS_CHANGED, REQUESTED_BY, STATEMENT
  FROM INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS;
```

- `FALSE` is `force`: only archived rows. With `TRUE` the live rows that
  match are changed in the copy too; InnoDB still has them, so the copy is
  marked `DIVERGED` and its queries run on InnoDB until you load it again
  (`ALTER TABLE readings SECONDARY_LOAD`).
- The change is made only on this server and is not in the binary log: run
  the same call on each replica. Or add `TRUE` as a third argument
  (replicated mode): the request goes through the binary log and every
  server with a copy of the table applies it.
- A statement without WHERE is never run; ORDER BY, LIMIT, joins and
  subqueries are refused; inside an open transaction the call is refused.
- UPDATE takes constant values and converts them as MySQL would; a value
  that does not fit the column exactly is refused.
- Undo is off unless the table asks for it. With
  `SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true,
  "history_undo_days": 1}'` (no reload of the copy), a request can be undone
  for one day: `SELECT duckdb_history_undo(<id>)`; after that, or with
  `duckdb_history_undo_purge(<id>)`, it is final.

---

## 8. Archiving with partitions

A partitioned table can have a copy; DuckDB stores it as one table. The
usual way to retire old data, `ALTER TABLE ... DROP PARTITION`, archives
the partition's rows **when it runs in a transaction tagged
`duckdb_avoid_purge`**, as a purge does. Untagged, the applier refreshes
the copy from InnoDB and the rows of the dropped partition are gone from
DuckDB too.

### 8.1 A partitioned history table

```sql
CREATE TABLE sales (
  id       BIGINT NOT NULL,
  sold_at  DATE NOT NULL,
  region   VARCHAR(20) NOT NULL,
  amount   DECIMAL(10,2) NOT NULL,
  PRIMARY KEY (id, sold_at)
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}'
PARTITION BY RANGE COLUMNS (sold_at) (
  PARTITION p2023 VALUES LESS THAN ('2024-01-01'),
  PARTITION p2024 VALUES LESS THAN ('2025-01-01'),
  PARTITION pmax  VALUES LESS THAN (MAXVALUE));

INSERT INTO sales VALUES (1, '2023-03-01', 'north', 10.00), (2, '2023-07-01', 'south', 20.00),
  (3, '2024-02-01', 'north', 30.00), (4, '2024-09-01', 'south', 40.00), (5, '2025-01-15', 'north', 50.00);
ALTER TABLE sales SECONDARY_LOAD;
```

### 8.2 Archive the partition p2023

```sql
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
ALTER TABLE sales DROP PARTITION p2023;
SET gtid_next = 'AUTOMATIC';
```

The applier refreshes the copy after the statement and keeps the
partition's rows as archived rows, with the statement's commit time.
Once the refresh is done (under FULL a query cannot fall back to
InnoDB: during the refresh it waits up to `duckdb_offload_wait_timeout_ms`,
then fails because the copy is being refreshed):

```sql
SET SESSION use_secondary_engine = OFF;
SELECT id, sold_at FROM sales ORDER BY id;          -- InnoDB: 3, 4, 5

SET SESSION use_secondary_engine = ON, duckdb_history_scope = FULL;
SELECT id, sold_at FROM sales ORDER BY id;          -- DuckDB: 1, 2 (archived), 3, 4, 5
SET SESSION duckdb_history_scope = LIVE;
```

### 8.3 What not to do

```sql
ALTER TABLE sales DROP PARTITION p2024;             -- not tagged

SET SESSION duckdb_history_scope = FULL;
SELECT id, sold_at FROM sales ORDER BY id;          -- 1, 2, 5: rows 3 and 4 are lost
SET SESSION duckdb_history_scope = LIVE;
```

The same holds for `ALTER TABLE ... TRUNCATE PARTITION` and `TRUNCATE
TABLE`: tagged, they archive the rows; untagged, the rows are gone.

### 8.4 A monthly routine

Add the next period before it starts, by splitting the last partition:

```sql
ALTER TABLE sales REORGANIZE PARTITION pmax INTO (
  PARTITION p2025 VALUES LESS THAN ('2026-01-01'),
  PARTITION pmax  VALUES LESS THAN (MAXVALUE));
SELECT id, sold_at FROM sales PARTITION (p2025);              -- row 5 moved there

SET SESSION use_secondary_engine = ON, duckdb_history_scope = FULL;
SELECT id, sold_at FROM sales ORDER BY id;                    -- archived 1, 2 still there
SET SESSION duckdb_history_scope = LIVE;
```

Retire the oldest one as in 8.2. A template (replace `p_oldest` with its
name):

```text
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
ALTER TABLE sales DROP PARTITION p_oldest;
SET gtid_next = 'AUTOMATIC';
```

Notes:

- DROP PARTITION and TRUNCATE PARTITION refresh the copy: the live rows
  are loaded again from InnoDB and the archived rows are kept. On a large
  table this takes as long as a SECONDARY_LOAD; it runs on the applier's
  refresh worker, so the changes of the other tables keep being applied
  meanwhile. ADD, REORGANIZE and COALESCE PARTITION move rows between
  partitions without changing them: the copy has no partitions, so it
  stays as it is (`duckdb_apply_ddl_refreshes` does not move).
- Purging the partition first (`DELETE ... PARTITION (p)` in a tagged
  transaction), then dropping it, gives the same history; it is the way
  for versions without archiving by DROP PARTITION.
- If tagged and untagged partition statements removed rows of the table
  before its refresh ran, every removed row is kept, with a warning
  (`duckdb_history_ddl_mixed_windows`); see the manual, History tables.

---

## 9. DDL, unload, drop

### 9.1 DDL on a table with a copy

```sql
ALTER TABLE orders ADD COLUMN channel VARCHAR(10) NOT NULL DEFAULT 'web';
SHOW GLOBAL STATUS LIKE 'duckdb_apply_ddl_in_place';   -- 1: changed in place, no reload
RENAME TABLE orders TO orders2;       -- waits until the copy has the new column
SELECT TABLE_NAME, STATE FROM information_schema.DUCKDB_TABLES WHERE TABLE_SCHEMA = 'tut';
RENAME TABLE orders2 TO orders;
```

DDL never blocks: the applier follows RENAME TABLE, changes the copy in
place for column changes that keep the stored rows (ADD COLUMN with a
constant default as above, DROP COLUMN, RENAME COLUMN, MODIFY / CHANGE with
the same type), and reloads it from InnoDB on its refresh worker after
other column changes, TRUNCATE, DROP / TRUNCATE PARTITION (history tables
keep their archived rows, converted to the new column types); the other
tables keep being applied meanwhile. It ignores what does not change the
data (indexes, comments, ADD / REORGANIZE PARTITION). A copy that cannot
follow is marked `STALE` (shown in `DUCKDB_TABLES`, reason in the error
log); queries then run on InnoDB.

### 9.2 Unload

```sql
ALTER TABLE orders SECONDARY_UNLOAD;      -- classic copy: removed from the lake
ALTER TABLE orders SECONDARY_LOAD;        -- and back
```

A history copy holds rows that exist nowhere else, so unloading it needs a
confirmation:

```sql
SET SESSION duckdb_unload_history_confirm = ON;
-- ALTER TABLE readings SECONDARY_UNLOAD;   -- would delete the archived rows
SET SESSION duckdb_unload_history_confirm = OFF;
```

### 9.3 Drop

`DROP TABLE` of a classic table removes its copy too. `DROP TABLE` of a
history table does **not** delete its history: the copy stays in the lake,
marked `STALE`, with a warning. The archived rows exist only there, so they
are never deleted by accident.

A table to try it on:

```sql
CREATE TABLE old_h (id INT PRIMARY KEY, v INT) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
INSERT INTO old_h VALUES (1, 10), (2, 20), (3, 30);
ALTER TABLE old_h SECONDARY_LOAD;
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM old_h WHERE id = 1;                 -- archived in DuckDB
SET gtid_next = 'AUTOMATIC';
```

**Drop the table, keep the history** (the default):

```sql
DROP TABLE old_h;
SHOW WARNINGS;      -- DuckDB copy of tut.old_h kept and marked stale
SELECT TABLE_NAME, STATE FROM information_schema.DUCKDB_TABLES
 WHERE TABLE_SCHEMA = 'tut' AND TABLE_NAME = 'old_h';      -- STALE
```

From here the history can come back: create the table again with the same
structure and run `SECONDARY_LOAD` (it reattaches the archived rows), or
give it to a table with another name with
`SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true, "adopt_history_from": "tut.old_h"}'`
([Detach and reattach](https://tusamarco.github.io/percona-server-duckdb-se/using/detach-reattach/)).

**Delete the history for good** (after the DROP):

```sql
SET SESSION duckdb_unload_history_confirm = ON;
SET GLOBAL duckdb_discard_stale_copy = 'tut.old_h';
SET SESSION duckdb_unload_history_confirm = OFF;
SELECT COUNT(*) FROM information_schema.DUCKDB_TABLES
 WHERE TABLE_SCHEMA = 'tut' AND TABLE_NAME = 'old_h';      -- 0: gone
```

**Drop the table and its history in one go**: unload with the confirmation
first, then drop:

```sql
CREATE TABLE gone_h (id INT PRIMARY KEY, v INT) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
INSERT INTO gone_h VALUES (1, 10), (2, 20);
ALTER TABLE gone_h SECONDARY_LOAD;
SET SESSION duckdb_unload_history_confirm = ON;
ALTER TABLE gone_h SECONDARY_UNLOAD;   -- copy and archived rows deleted
SET SESSION duckdb_unload_history_confirm = OFF;
DROP TABLE gone_h;
SELECT COUNT(*) FROM information_schema.DUCKDB_TABLES
 WHERE TABLE_SCHEMA = 'tut' AND TABLE_NAME = 'gone_h';     -- 0: nothing left
```

**Any other stale copy** is removed the same way, with
`duckdb_discard_stale_copy`: a history table detached with
`SECONDARY_ENGINE = NULL` (the table still exists, `SECONDARY_UNLOAD` is no
longer possible), or a copy that became stale because a refresh after DDL
failed. A classic (non-history) stale copy needs no confirmation. If the
MySQL table still has `SECONDARY_ENGINE = duckdb`, it is simply not loaded
afterwards: `SECONDARY_LOAD` makes a new copy.

To see every stale copy:

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, RETAIN_HISTORY FROM information_schema.DUCKDB_TABLES
 WHERE STATE = 'STALE';
```

---

## 10. System variables, one by one

List them with `SHOW GLOBAL VARIABLES LIKE 'duckdb%';`. Global variables
marked "my.cnf" go in the configuration file with the `loose-` prefix.

### Lake and resources

**`duckdb_enable`** (global, dynamic, default ON). Opens or closes the lake
and starts or stops the applier. OFF: the server behaves as if the plugin
were not loaded (queries run on InnoDB, loads are refused); nothing is
deleted. Back to ON, the applier continues where it stopped.

```sql
SET GLOBAL duckdb_enable = OFF;
SET GLOBAL duckdb_enable = ON;
```

**`duckdb_data_path`** (global, my.cnf only, default empty =
`<datadir>/duckdb_data`). The lake directory. Not the datadir itself, not
inside a schema directory, not world-writable.

**`duckdb_memory_limit`** (global, dynamic, mandatory, at least 256M).
Memory DuckDB may use. Changes apply at once.

```sql
SET GLOBAL duckdb_memory_limit = 4 * 1024 * 1024 * 1024;
```

**`duckdb_threads`** (global, dynamic, mandatory, 1 to the CPUs
available; above them in the configuration file: lowered at startup). DuckDB's own worker threads for one query.

```sql
SET GLOBAL duckdb_threads = 4;
```

The CPUs available are counted at startup: the smaller of the CPU affinity
(`taskset`, cpusets) and the cgroup CPU quota (`docker --cpus`, Kubernetes
CPU limits), so in a container the plugin sizes itself for the CPUs it
may use, not the host's. A `duckdb_threads` or `duckdb_executor_threads`
in the configuration file above that count is lowered at startup, so the
value in use no longer matches the file; the error log explains it in
warnings starting with `duckdb_threads LOWERED` (what, why, why not an
error, how to remove the warning). `SET GLOBAL` above the count is refused.
The error log shows the count and what it sized:

```sql
SELECT DATA FROM performance_schema.error_log
WHERE DATA LIKE '%CPUs available%' ORDER BY LOGGED DESC LIMIT 1;
```

**`duckdb_checkpoint_threshold`** (global, dynamic, default 256M, 1M to
64G). When DuckDB's WAL (`repository.duckdb.wal`) has grown past it, the
next commit writes the changes into `repository.duckdb` and empties the
WAL: a checkpoint, which costs seconds and stops the applier while it
runs. DuckDB's own default, 16M, made the applier checkpoint every few
seconds under heavy writes; 256M halved its commit time (measured
2026-12-19). A larger value holds more changes in DuckDB's memory and
makes a restart after a crash longer: keep it at most about an eighth of
`duckdb_memory_limit`. `duckdb_wal_bytes` shows the WAL now.

```sql
SET GLOBAL duckdb_checkpoint_threshold = 256 * 1024 * 1024;
SHOW GLOBAL STATUS LIKE 'duckdb_wal_bytes';
```

**`duckdb_executor_threads`** (global, dynamic, default 0 = one per CPU
available).
Threads that run DuckDB calls (loads, queries, applier commits): at most
this many DuckDB operations at the same time; others wait in a queue
(`duckdb_executor_queue_length`). Above the CPUs available: lowered at
startup with `duckdb_executor_threads LOWERED` warnings, refused by `SET GLOBAL`.

**`duckdb_executor_stack_size`** (global, my.cnf only, default 8M, 2M to
64M). Stack of those threads.

**`duckdb_max_concurrent_queries`** (global, dynamic, default 0 =
max(2, CPUs available / 4)). Offloaded queries that compute in DuckDB at the same
time; the others wait (SHOW PROCESSLIST: `Waiting to run in DuckDB: ...`;
`duckdb_query_waits`). KILL QUERY and `max_execution_time` end the wait;
EXPLAIN is not counted.

**Lanes** (since 2026-12-18): `duckdb_short_queries_reserved` (global,
dynamic, default 1) of those are kept for short queries, so that a
short query does not wait behind heavy ones. A statement is short when its
earlier runs (same shape: values replaced by `?`) took less than
`duckdb_short_query_time` (500 ms) on average; a first run is short when
the cost of its InnoDB plan is below `duckdb_short_query_cost` (0, the
default: not used), else heavy. `duckdb_query_lane` (AUTO, SHORT, HEAVY;
session, also a hint) chooses the lane by hand. The optimizer trace shows
the lane and why.

```sql
SHOW GLOBAL VARIABLES LIKE 'duckdb_max_concurrent_queries';
SHOW GLOBAL VARIABLES LIKE 'duckdb_short%';
SHOW GLOBAL STATUS LIKE 'duckdb_quer%';   -- running and waits, per lane too
SET SESSION optimizer_trace = 'enabled=on';
SELECT /*+ SET_VAR(use_secondary_engine = FORCED) SET_VAR(duckdb_query_lane = SHORT) */
       status, COUNT(*) FROM orders GROUP BY status ORDER BY status;
SELECT JSON_EXTRACT(TRACE, '$**.duckdb_lane') FROM information_schema.OPTIMIZER_TRACE;
SET SESSION optimizer_trace = 'enabled=off';
```

**`duckdb_tmp_path`** (global, my.cnf only, default empty =
`<duckdb_data_path>/tmp`). Where DuckDB spills large sorts, joins and
aggregates. Same location checks as `duckdb_data_path`; leftover spill
files are removed at startup.

**`duckdb_files_path`** (global, my.cnf only, default empty = no files).
Where `duckdb_export` writes Parquet, CSV and JSON files and
`duckdb_import` and `duckdb_history_import` read them. Apart from the
datadir, the lake directory and the spill directory; the functions also
need the `FILE` privilege (manual: Import and export).

**`duckdb_restore_path`** (global, my.cnf only, default empty = no
restores). Where `duckdb_history_restore` reads backup copies of the
repository, for example a backup volume mounted read-only (manual: Backup
and restore).

**`duckdb_encryption`** (global, my.cnf only, default OFF). Not supported in
this version: ON keeps the plugin from loading.

### Applier

**`duckdb_apply_batch_max_trx`** (global, dynamic, default 1000).
**`duckdb_apply_batch_max_rows`** (global, dynamic, default 100000).
**`duckdb_apply_batch_max_delay_ms`** (global, dynamic, default 1000).
The applier groups transactions into one DuckDB commit (a batch) until one
limit is reached. Larger batches apply faster; the delay bounds how late
DuckDB can be under light load. A transaction with more rows than
`duckdb_apply_batch_max_rows` is applied in pieces inside one DuckDB
transaction.

```sql
SET GLOBAL duckdb_apply_batch_max_delay_ms = 200;     -- fresher, more commits
```

**`duckdb_apply_batch_max_bytes`** (global, dynamic, default 1G, 0 to 64G;
0 = no cap). The limits above count transactions and rows; this one bounds
the estimated memory of a batch, which matters with wide rows (large TEXT
or JSON values). A batch is committed before it would pass the cap, and a
larger transaction is applied in pieces of about this size. Plan mysqld's
memory as the buffer pool + `duckdb_memory_limit` + twice this cap.
`duckdb_apply_batch_memory_max` shows the largest batch so far,
`duckdb_apply_batches_closed_by_bytes` how often the cap closed one.

```sql
SET GLOBAL duckdb_apply_batch_max_bytes = 256 * 1024 * 1024;
SHOW GLOBAL STATUS LIKE 'duckdb_apply_batch%';
SET GLOBAL duckdb_apply_batch_max_bytes = DEFAULT;
```

**`duckdb_apply_gap_action`** (global, dynamic, default STOP). When binary
logs the applier still needed were purged (purged while the applier was off,
server down too long, short `binlog_expire_logs_seconds`; a running applier
keeps the server from purging them): STOP stops the applier in error state;
FIRST_AVAILABLE warns and continues at the first available binary log (the
tables named in the error log then miss changes: reload them).

**`duckdb_apply_start_position`** (global, dynamic, a command). Restarts the
applier at the start of a binary log: a file name, FIRST or CURRENT. Used to
repair after a gap (section 12.4). It reads back as empty.

```sql
-- SET GLOBAL duckdb_apply_start_position = 'FIRST';
```

**`duckdb_apply_debug_log`** (global, dynamic, default OFF). Testing aid:
one error log line per change applied, with DuckDB row counts (needs
`log_error_verbosity = 3`). Do not leave it on with real traffic.

### Queries

**`duckdb_offload_min_rows`** (session, global or `SET_VAR` hint, default
1000000; section 4.5). Also
try DuckDB when MySQL's plan reads a loaded table of at least this many
rows by a full scan, full index scan or non-unique index lookup, whatever
the estimated cost. 0: only `secondary_engine_cost_threshold` decides.

**`duckdb_decimal_overflow`** (session, global or `SET_VAR` hint, default
FALLBACK). MySQL declares DECIMAL results up to 65 digits, DuckDB computes up
to 38: such results are computed as DECIMAL(38, scale), exact while the
values fit, and the statement runs in DuckDB first. If a value does not fit:
FALLBACK runs the query on InnoDB (identical results; FORCED: an error),
ROUND runs it again in DuckDB with fewer decimals and a warning, ERROR fails
with DuckDB's error.

```sql
SET SESSION duckdb_decimal_overflow = ROUND;
SET SESSION duckdb_decimal_overflow = DEFAULT;
```

**`duckdb_offload_wait_applied`** (session, global or `SET_VAR` hint, default ON).
Before a query
runs in DuckDB, wait until the applier has applied this connection's last
commit (at most `duckdb_offload_wait_timeout_ms`; after that the query runs
on InnoDB). OFF: a query may miss a commit made less than about a second
before.

**`duckdb_offload_wait_timeout_ms`** (session, global or `SET_VAR` hint, default
5000, 0 to 3600000). How long that wait lasts, in milliseconds.

```sql
SELECT /*+ SET_VAR(duckdb_offload_wait_timeout_ms = 20000) */ COUNT(*) FROM orders;
```

**`duckdb_ddl_wait_refresh`** (session, global or `SET_VAR` hint, default ON). After a
DDL on a table with a copy, your next statement waits until the applier
has reloaded the copy (section 5.1), so it sees the copy in DuckDB. Turn it
off before a series of DDL statements:

```sql
SET SESSION duckdb_ddl_wait_refresh = OFF;
-- several ALTER TABLE ...
SET SESSION duckdb_ddl_wait_refresh = ON;
```

**`duckdb_ddl_wait_refresh_timeout`** (session, global or `SET_VAR` hint, default 0 = no
limit). The longest wait, in seconds. A timeout or `KILL QUERY` stops only
the wait: the DDL is committed and the copy is still reloaded; meanwhile
queries on the table run on InnoDB.

**`duckdb_grouped_spelling`** (session, global or `SET_VAR` hint, default
ANY, since 2026-12-02). A grouped `_ci` or PAD SPACE string whose group
holds values equal under the collation but spelled differently
(`'Paris'`, `'paris'`): MySQL shows the first one it meets, which depends
on its plan. ANY: DuckDB shows one of them (the same value for the
collation). STRICT: such queries run on InnoDB, so results match
InnoDB's bytes (section 4.7).

```sql
SELECT /*+ SET_VAR(duckdb_grouped_spelling = STRICT) */ region, COUNT(*)
  FROM orders GROUP BY region ORDER BY region;   -- one spelling per region: DuckDB
```

**`duckdb_offload_float_aggregates`** (session, global or `SET_VAR` hint,
default APPROXIMATE). SUM and AVG of FLOAT and DOUBLE values: DuckDB adds
them in parallel in no fixed order, so the last digits can differ from
InnoDB's (and from one run to the next). APPROXIMATE: they run in DuckDB.
REFUSE: such queries run on InnoDB (under `duckdb_history_scope = FULL` they
fail). SUM and AVG of integers and DECIMAL are always exact.

```sql
SELECT /*+ SET_VAR(duckdb_offload_float_aggregates = REFUSE) */ sensor, AVG(value)
  FROM readings GROUP BY sensor ORDER BY sensor LIMIT 3;   -- InnoDB's digits
```

**`duckdb_offload_ungrouped_columns`** (session, global or `SET_VAR` hint,
default REFUSE). Without `ONLY_FULL_GROUP_BY` in `sql_mode`, MySQL accepts
a column that is neither grouped nor aggregated and shows the value of a
row its plan chooses. REFUSE: such queries run on InnoDB (under
`duckdb_history_scope = FULL` they fail). ANY_VALUE: they run in DuckDB
with the value of the row with the smallest primary key, which may not be
InnoDB's (with ORDER BY on that column and LIMIT, the rows returned can
differ). The same for a column beside aggregates in a query without
GROUP BY.

**`duckdb_history_scope`** (session, global, `SET_VAR` hint; default LIVE).
LIVE or FULL (section 7). FULL needs `DUCKDB_HISTORY_READER` and the active
`duckdb_guard` plugin.

Server variables that decide offload: **`use_secondary_engine`** (OFF, ON,
FORCED; section 4) and **`secondary_engine_cost_threshold`** (default
100000; section 4.5). Both also work as `SET_VAR` hints.

### History copies

**`duckdb_unload_history_confirm`** (session or global, default OFF). Must be ON to
unload a history copy or discard a stale history copy (the archived rows
are deleted).

**`duckdb_discard_stale_copy`** (global, a command). `'db.table'`: drops
a stale copy (after `DROP TABLE` or `SECONDARY_ENGINE = NULL` of a history
table, or after a refresh that failed), whether the MySQL table still exists
or not. A history copy needs `duckdb_unload_history_confirm = ON`. Reads
back as empty. Example in section 9.3.

**`duckdb_history_check_only`** (session or global, default OFF). ON: SECONDARY_LOAD
of a history table only checks whether it can take over an existing
history copy (reattach, resync, adopt) and ends with an error that gives
the result; nothing is loaded.

```sql
SET SESSION duckdb_history_check_only = ON;
ALTER TABLE readings SECONDARY_LOAD;    -- error with the check result
SET SESSION duckdb_history_check_only = OFF;
```

**`duckdb_history_undo`** (session or global, default ON). OFF: this
session's history requests (`duckdb_history_delete` / `_update`, section
7.3) keep no undo, even on a table with `history_undo_days` (legal
erasure: the data must really go). The bypass is recorded in
`DUCKDB_HISTORY_REQUESTS` and the error log.

**`duckdb_history_undo_max_retention_days`** (global, dynamic, default 1,
1 to 3650). Upper limit of the `history_undo_days` table attribute: how
many days a history request can be undone.

**`duckdb_history_request_wait_timeout`** (session or global, default 300
seconds, 0 = no limit). How long `duckdb_history_delete` / `_update` wait
for the applier.

```sql
SHOW VARIABLES LIKE 'duckdb_history_%';
```

### Server variables the plugin requires

`log_bin`, `binlog_format=ROW`, `binlog_row_image=FULL`,
`binlog_row_metadata=FULL`, `gtid_mode=ON`, `binlog_order_commits=ON`;
`sync_binlog=1` and `innodb_flush_log_at_trx_commit=1` for history tables
(recommended for all; while history copies exist the plugin refuses to
change them, and a server started without them stops writes);
`binlog_encryption=OFF`.
SECONDARY_LOAD refuses with a message naming the setting.

---

## 11. Status variables, one by one

All at once:

```sql
SELECT VARIABLE_NAME, VARIABLE_VALUE FROM performance_schema.global_status
 WHERE VARIABLE_NAME LIKE 'duckdb%' ORDER BY VARIABLE_NAME;
```

Counters restart at 0 when the server starts.

### State

| Variable | Meaning | Normal |
|---|---|---|
| `duckdb_enabled` | The lake is open. | ON |
| `duckdb_lake_path` | Lake directory in use. | your path |

### Executor (DuckDB calls)

| Variable | Meaning | Normal |
|---|---|---|
| `duckdb_executor_threads_busy` | Executor threads running a DuckDB call now. | up to `duckdb_executor_threads` |
| `duckdb_executor_queue_length` | Calls waiting for a thread. | 0; often above 0: raise `duckdb_executor_threads` |
| `duckdb_executor_tasks` | Calls run since start. | grows |
| `duckdb_executor_queue_waits` / `duckdb_executor_queue_wait_us` | Calls that waited more than 1 ms for an executor thread, and their total wait. | low |
| `duckdb_queries_running` | Offloaded queries running now; `_short` / `_heavy` per lane. | up to `duckdb_max_concurrent_queries` |
| `duckdb_queries_short` / `duckdb_queries_heavy` | Offloaded queries admitted in each lane. | grow |
| `duckdb_query_waits` / `duckdb_query_wait_us` | Queries that waited to run, and their total wait; `_short` / `_heavy` per lane. | low; short-lane waits: raise `duckdb_short_queries_reserved` |
| `duckdb_lane_history_hits` / `_misses` / `_entries` / `_bytes` | Lanes chosen from earlier runs of the same shape, shapes not seen before, shapes kept, their bytes (`duckdb_lane_history_size`, 1 MB). | hits grow with repeated reports |

### Applier

| Variable | Meaning | Normal |
|---|---|---|
| `duckdb_apply_reader_state` | `idle` (all applied), `reading`, `waiting to commit` (a batch waits for its delay), `committing`, `refreshing db.t` (a change in place), `error: <reason>`, `stopped` (`duckdb_enable = OFF`). Reloads after DDL run on the refresh worker: see `duckdb_apply_refresh_queue`. | `idle` most of the time |
| `duckdb_apply_reader_file`, `duckdb_apply_reader_position` | Next binary log position to read. | the end of the binary log (`SHOW BINARY LOG STATUS`) |
| `duckdb_applied_file`, `duckdb_applied_position`, `duckdb_applied_gtid` | What DuckDB contains: the last applied position and GTID. | close to the reader position |
| `duckdb_apply_last_gtid` | Last transaction read that changes a loaded table. | |
| `duckdb_apply_transactions_read` | Transactions read that change loaded tables. | grows with writes |
| `duckdb_apply_row_events_read`, `duckdb_apply_rows_decoded` | Row events and rows of loaded tables decoded. | |
| `duckdb_apply_changes` | Net changes after collapsing the changes of one batch per primary key. | ≤ rows decoded |
| `duckdb_apply_batches`, `duckdb_apply_rows_written` | DuckDB commits made, rows written. | |
| `duckdb_apply_large_transactions`, `duckdb_apply_pieces` | Transactions applied in pieces, pieces written. | |
| `duckdb_apply_purge_transactions`, `duckdb_apply_archived_rows` | Tagged purges on loaded tables; rows kept as archived rows. | grows with purges |
| `duckdb_apply_ddl_refreshes` | Copies refreshed after a DDL. | |
| `duckdb_apply_ddl_renames` | Copies renamed after RENAME TABLE. | |
| `duckdb_apply_ddl_deferred` | Refreshes waiting for a later RENAME (a table renamed right after its DDL). | |
| `duckdb_apply_ddl_failures` | Copies marked stale by a DDL. | 0; above 0: see the error log |
| `duckdb_apply_ddl_in_place` | Column changes made in place, without a reload (since DWL-11 11d). | grows with ADD / DROP / RENAME COLUMN |
| `duckdb_apply_refresh_queue` | Refreshes after DDL queued or running on the refresh worker. | 0 |
| `duckdb_apply_last_batch` | The last committed batch: `transactions,rows,milliseconds`. | small numbers when caught up |
| `duckdb_apply_batch_scale` | Factor of the batch size limits: 1 when caught up, doubling after each batch while behind, up to 16. | 1 |
| `duckdb_apply_out_of_memory_retries` | Batch commits, and large transactions applied in pieces, retried because DuckDB ran out of memory (the applier waits, state `waiting for DuckDB memory`, instead of stopping). | 0; growing: raise `duckdb_memory_limit` |
| `duckdb_apply_batch_memory_max` | Estimated bytes of the largest batch since the applier started; two can be in memory at once (one filling, one committing). At most about `duckdb_apply_batch_max_bytes`. | well below `duckdb_memory_limit` |
| `duckdb_apply_batches_closed_by_bytes` | Batches and pieces closed by `duckdb_apply_batch_max_bytes`. | 0 or slow growth; fast growth: wide rows, check memory |
| `duckdb_apply_time_read_us`, `_write_us`, `_commit_us`, `_refresh_us` | Where the applier's time goes, in microseconds: reading and decoding, writing batches in DuckDB, DuckDB commits, its own changes in place. | commit grows fastest under load |
| `duckdb_apply_time_wait_commit_us` | Time the reader waited for the committer thread (a batch is committed while the next is read). | grows during a catch-up |
| `duckdb_apply_time_refresh_worker_us` | Time of the refresh worker's reloads. | grows with DDL |

How late is DuckDB? Compare the reader with the binary log end:

```sql
SHOW BINARY LOG STATUS;
SHOW GLOBAL STATUS LIKE 'duckdb_apply_reader%';
SHOW GLOBAL STATUS LIKE 'duckdb_applied%';
```

### Queries and the guard

| Variable | Meaning | Normal |
|---|---|---|
| `duckdb_offload_queries` | Queries run in DuckDB to the end (EXPLAIN and statements that failed during execution are not counted). | grows with analytic queries |
| `duckdb_offload_explained` | EXPLAIN of statements that would run in DuckDB. | |
| `duckdb_offload_waits` / `duckdb_offload_wait_timeouts` | Waits for the connection's last commit (`duckdb_offload_wait_applied`), and those that reached `duckdb_offload_wait_timeout_ms` (the query ran on InnoDB). | timeouts near 0; growing: the applier is behind |
| `duckdb_offload_decimal_reruns` | Runs again with fewer decimals (`duckdb_decimal_overflow = ROUND`). | |
| `duckdb_offload_out_of_memory` | Statements DuckDB could not run for lack of memory (reason `out_of_memory`; InnoDB answers with `ON`). | 0; growing: raise `duckdb_memory_limit` or run fewer heavy queries at once |
| `duckdb_offload_time_us` | Total time in DuckDB of the queries it ran, in microseconds. Divide by `duckdb_offload_queries` for the average. | grows with offloaded queries |
| `duckdb_version` | Plugin version, git commit of the build (`-dirty`: uncommitted changes) and DuckDB version. Check it after a rebuild. | `0.1 (commit ..., DuckDB v2.0.1)` |
| `duckdb_apply_lag_seconds` | How far DuckDB is behind: age of the oldest commit not yet applied. | 0, or below 1-2 s under load |
| `duckdb_apply_lag_bytes` | The same in binary log bytes, across files. | near 0 |
| `duckdb_apply_reader_state_code` | Applier state as a number (0 idle ... 5 error, 6 stopped, 7 waiting for DuckDB memory). | 0 to 3; 5 is an alert, 7 a warning |
| `duckdb_memory_used_bytes` | DuckDB memory in use (sampled every ~5 s). | below `duckdb_memory_limit` |
| `duckdb_temp_spill_bytes` | Data DuckDB moved to disk for lack of memory. | 0; growing: raise the memory limit |
| `duckdb_wal_bytes` | Size of DuckDB's WAL now; drops to 0 at each checkpoint. | up to about `duckdb_checkpoint_threshold`; far above it for long: checkpoints skipped (long queries or loads) |
| `duckdb_offload_refused` | Queries the plugin refused (they ran on InnoDB, or failed with FORCED). | |
| `duckdb_offload_last_refusal` | Reason of the last refusal (section 12.3). | |
| `duckdb_guard_forced` | Statements on history tables under FULL sent to DuckDB only. | |
| `duckdb_guard_rejected` | Statements under FULL stopped (OFF, not a SELECT, stale copy...). | |
| `duckdb_history_requests` / `duckdb_history_request_rows` / `duckdb_history_request_failures` | History requests done on this server (section 7.3), the rows they changed, the requests refused or failed. | |
| `duckdb_history_undo_rows_final` | Rows made final at the end of an undo window. | |

### Tables

`INFORMATION_SCHEMA.DUCKDB_TABLES` (needs the PROCESS privilege) lists every
copy in the lake:

```sql
SELECT * FROM information_schema.DUCKDB_TABLES;
```

| Column | Meaning |
|---|---|
| `TABLE_SCHEMA`, `TABLE_NAME` | The MySQL table. |
| `STATE` | `LOADED` (kept current), `REFRESHING` (being reloaded after a DDL), `STALE` (no longer updated: a dropped history table, or a DDL the copy could not follow), `REFRESH_PENDING` (a refresh waits for a later RENAME). |
| `RETAIN_HISTORY` | YES for history copies. |
| `PRIMARY_KEY`, `WEIGHT_COLUMNS` | Key columns; columns with a hidden weight column. |
| `CLUSTER_BY`, `CLUSTER_RUNS` | The column the rows were sorted by at the load (the `cluster_by` attribute) and the number of sorted runs (1: fully sorted); NULL: primary key order. |
| `LOAD_BINLOG_FILE`, `LOAD_BINLOG_POSITION`, `LOAD_GTID_SET` | Where the load was taken: the applier starts from there for this table. |
| `REFRESH_ROWS_DONE`, `REFRESH_ROWS_TOTAL` | While `REFRESHING`: rows reloaded so far, rows expected (section 5.1); NULL otherwise. |
| `HISTORY_UNDO_DAYS` | The table's `history_undo_days` attribute (0: no undo of history requests). |
| `APPLY_LAG_SECONDS` | How far behind this copy is, in seconds: 0 when nothing of this table waits to be applied. Never lower than the real lag (the binary log not read yet counts for every table). NULL when the applier is stopped or the copy is stale. |
| `APPLIED_ROWS` | Rows written in this copy by the applier since the server started (an UPDATE counts 2: a delete and an insert). |

---

## 12. Debugging

### 12.1 The plugin does not load

```bash
grep -i -E "duckdb|plugin" "$BASE/error.log" | tail -20
```

Common causes: `duckdb_memory_limit` or `duckdb_threads` missing ("is not
set ... Plugin not loaded"); `plugin-dir` or the `.so` link wrong; a
`duckdb_*` option without `loose-` while the plugin is missing (the server
does not start); `duckdb_encryption=ON`; a DuckLake lake of a version
before 2026-11-25 (`catalog.ducklake`): start once with the tag
`duckdb-ducklake-migration` to migrate it ([Upgrading](https://tusamarco.github.io/percona-server-duckdb-se/install/upgrading/)).

### 12.2 SECONDARY_LOAD is refused

The error names the reason. Typical: a server setting from section 10
missing; no primary key; a column type not supported (VECTOR); a cascading foreign key with `innodb_native_foreign_keys = ON`;
DECIMAL with more than 38 digits; zero dates; a
history table whose structure differs from its stale copy (`SHOW WARNINGS`
lists every difference; `duckdb_history_check_only` checks without
loading).

### 12.3 A query does not run in DuckDB

1. Run it with `use_secondary_engine = FORCED`: the error gives the reason.
2. Or `SHOW GLOBAL STATUS LIKE 'duckdb_offload_last_refusal'` after it ran
   with ON.
3. With ON and no refusal, it was not even tried: its cost is under
   `secondary_engine_cost_threshold` and it reads no table of
   `duckdb_offload_min_rows` rows by a scan. Lower one of them in the
   session.
4. `table not loaded` / error 3889: a table of the query has no copy.
5. Inside a transaction that has written: InnoDB by design.

Common reasons:

| Reason | Meaning |
|---|---|
| `unsupported_function:<name>`, `unsupported_aggregate:<name>` | Not translated yet: InnoDB answers. |
| `collation:<column> (...)` | An operation on a string whose collation DuckDB cannot reproduce exactly (e.g. LIKE on `_ci`). |
| `grouped_string_value_in_join` | With `duckdb_grouped_spelling = STRICT`: a grouped `_ci` or PAD SPACE string shown in a join, or a grouped string expression (`GROUP BY CONCAT(name, '')`, also on one table), where a group of the result holds values equal under the collation but stored differently (`'a'` and `'a '`, `'A'` and `'a'`, `'Köln'` and `'Koln'`): InnoDB shows the first one it meets, which depends on its plan. Groups with one stored value are offloaded (checked in the query, 2026-11-22; expressions under `_ci` since DWL-09 2b). The name is kept for compatibility. |
| `arithmetic_on_unsigned` | Unsigned arithmetic that could leave 0..2^64-1 (MySQL error 1690). |
| `ungrouped_column:<name>` | A column neither grouped nor aggregated in a grouped query (or beside aggregates without GROUP BY) while `sql_mode` lacks `ONLY_FULL_GROUP_BY`: MySQL shows some row's value. With the mode (the default) such a column is dependent on the GROUP BY columns and runs in DuckDB. Without it, `duckdb_offload_ungrouped_columns = ANY_VALUE` (session or `SET_VAR`) runs the query in DuckDB with the value of the row with the smallest primary key, which may not be InnoDB's. |
| `column_type_in_function:<name>` | A TIME, ENUM, SET, YEAR or BIT column inside a function the plugin does not translate for that type. |
| `applier_behind` | The copy is not yet current for this connection's last commit (5 s wait expired). |
| `not_loaded:<table>` | That table has no copy. |
| `window_function:<name>`, `interval_value_with_warning`, `window_default_type`, `unsupported_item:...` | A window function not translated yet (JSON_ARRAYAGG / JSON_OBJECTAGG), an INTERVAL value MySQL reads with a warning (`'x1' DAY`), a LEAD / LAG default MySQL would print as the text of a DOUBLE or of fractional seconds, and other constructs. |

### 12.4 The applier is behind or stopped

```sql
SHOW GLOBAL STATUS LIKE 'duckdb_apply_reader_state';
```

- `refreshing db.t` for long: a refresh after DDL on a large table; wait.
- `error: <reason>`: look at the error log
  (`grep -i "binlog applier" "$BASE/error.log" | tail`).
- Binary logs the applier still needs are not purged while it runs (also
  in `error:` state): `PURGE BINARY LOGS` stops at its file with warning
  1867. Fix the cause and the files are freed as it moves on;
  `SET GLOBAL duckdb_enable = OFF` frees them at once (purging them then
  makes a gap).
- Binary logs purged before the applier read them (while it was off, or
  the server was down too long): the error log names the tables that miss
  changes. Reload them and restart the applier:

```sql
-- ALTER TABLE <each named classic table> SECONDARY_UNLOAD;
-- ALTER TABLE <each named classic table> SECONDARY_LOAD;
-- ALTER TABLE <each named history table> SECONDARY_LOAD;   -- resync, history kept
-- SET GLOBAL duckdb_apply_start_position = 'FIRST';
```

- `error: ... is not in this server's gtid_executed` or `... is after the
  end of ...`: the binary log is not the one the copies follow (after a
  CLONE, `RESET BINARY LOGS AND GTIDS`, or InnoDB restored without its
  copies). Restore the copies that belong to this InnoDB, or restart the
  applier with `SET GLOBAL duckdb_apply_start_position = 'FIRST'` and
  reload the classic copies (manual: Troubleshooting, "The binary log is
  not the one the copies follow").

### 12.5 A copy is STALE

```sql
SELECT TABLE_SCHEMA, TABLE_NAME, STATE FROM information_schema.DUCKDB_TABLES WHERE STATE <> 'LOADED';
```

The error log tells why (`refresh after DDL failed`, `kept and marked
stale`). Classic table: `SECONDARY_UNLOAD` + `SECONDARY_LOAD`. History
table: `SECONDARY_LOAD` reattaches if the structure still matches; a table
dropped for good: `duckdb_discard_stale_copy` (with confirmation).

### 12.6 Compare InnoDB and DuckDB for a query

```sql
SET SESSION use_secondary_engine = OFF;
SELECT region, COUNT(*), SUM(amount) FROM orders GROUP BY region ORDER BY region;
SET SESSION use_secondary_engine = FORCED;
SELECT region, COUNT(*), SUM(amount) FROM orders GROUP BY region ORDER BY region;
```

For many queries: `project_duckdb/duckdb_offload_compare.sh` runs a file of
queries both ways and reports the differences.

To check a whole copy against InnoDB, row by row (DWL-10):

```sql
SELECT duckdb_check_copy('tut.orders');
-- tut.orders: identical, N rows in InnoDB and in the copy at binlog.000002:...
SELECT duckdb_check_copy('tut.readings');
-- ... identical, N rows ... (M archived rows not compared)
```

It waits for the applier, blocks writes on the table while it reads it
(as a SECONDARY_LOAD does), and compares every column both ways. A history
copy compares its live rows only: the archived rows have no InnoDB
counterpart. `DIFFERENT` names the first differing keys and is a bug to
report; the repair is a reload ([Troubleshooting](https://tusamarco.github.io/percona-server-duckdb-se/operations/troubleshooting/)). Use it after a crash or
any doubt.

### 12.7 More detail

- `log_error_verbosity = 3`: the plugin's notes (loads, refreshes, applier
  start and stop).
- `SET GLOBAL duckdb_apply_debug_log = ON`: one line per applied change
  (testing only).
- The optimizer trace (section 4.4) for the generated DuckDB SQL.
- With the server stopped, read the lake itself with `duckq` (section 13).

### 12.8 Replicas

Load copies on a replica with `SET sql_log_bin = 0` (and `super_read_only =
OFF` for the operation), grant `DUCKDB_HISTORY_READER` the same way: these
statements are written to the binary log by the server and would otherwise
be errant GTIDs. Read [Replicas](https://tusamarco.github.io/percona-server-duckdb-se/config/replicas/) before using a
replica.

---

## 13. Read the lake when MySQL is down

The copies are an ordinary DuckDB database file, `repository.duckdb`: with MySQL
stopped, DuckDB reads it directly, for example to get data out while the
server cannot start. The tool `duckq` (`project_duckdb/tools/duckq.c`) is
built from the same DuckDB libraries as the plugin, so the versions match.

### 13.1 Build duckq (once)

```bash
L="$BUILD/extra/duckdb/install/lib"
clang++-21 -x c "$SRC/project_duckdb/tools/duckq.c" -x none \
  -I"$BUILD/extra/duckdb/install/include" -o "$BASE/duckq" \
  -Wl,--start-group $(ls "$L"/lib*.a) -Wl,--end-group -lpthread -ldl
```

### 13.2 Stop MySQL and read

While mysqld runs it holds a lock on the lake file, and the attach fails with
`Could not set lock on file ... Conflicting lock is held in .../mysqld`.

```bash
"$BASE/stop"
LAKE="$BASE/duckdb_data"
A="ATTACH '$LAKE/repository.duckdb' AS lake (READ_ONLY)"

# the tables in the lake and their state
"$BASE/duckq" :memory: "$A" \
  "SELECT db, tbl, state, retain_history FROM lake.__mysql.tables ORDER BY 1, 2"

# a query: each argument is one statement, results are tab-separated
"$BASE/duckq" :memory: "$A" \
  "SELECT region, COUNT(*), SUM(amount) FROM lake.tut.orders GROUP BY region ORDER BY region"

# a history table: live rows (what InnoDB has) and archived rows
"$BASE/duckq" :memory: "$A" \
  "SELECT COUNT(*) FILTER (WHERE \"__archived_at\" IS NULL) AS live,
          COUNT(*) FILTER (WHERE \"__archived_at\" IS NOT NULL) AS archived
     FROM lake.tut.readings"

# export to Parquet or CSV
"$BASE/duckq" :memory: "$A" \
  "COPY (SELECT * FROM lake.tut.readings) TO '$BASE/readings.parquet' (FORMAT parquet)" \
  "COPY (SELECT id, region, amount FROM lake.tut.orders) TO '$BASE/orders.csv' (HEADER)"
"$BASE/start"
```

### 13.3 What you see

| In the lake | Meaning |
|---|---|
| `lake.<db>.<table>` | The copy of MySQL table `<db>.<table>`. |
| `lake.__mysql.tables` | The registry: one row per copy (state, history flag, load position). |
| `__archived_at` | History tables: NULL for live rows, the purge time for archived rows. |
| `__w_<column>` | MySQL's sort weight of a string column (collations DuckDB cannot compare). |
| `__n_<column>` | ENUM index or SET bitmask. |
| strings | UTF-8; CHAR without trailing spaces. |
| TIMESTAMP | UTC. |
| TIME | Signed microseconds (`t / 1000000` = seconds). |
| YEAR, BIT | Numbers. |

Always attach with `READ_ONLY`: a change made directly in the lake is not
in InnoDB and not known to the applier, and the copy would no longer match
the table. To read while MySQL runs, query through MySQL, or copy the whole
`duckdb_data` directory while MySQL is stopped and read the copy.

---

## 14. What can and cannot be done

### Can

- Keep a DuckDB copy of InnoDB tables, current within about a second,
  through the binary log; on a source or on a replica (the source does not
  need the plugin).
- Run analytic SELECTs in DuckDB with exactly InnoDB's results: filters,
  joins (inner, LEFT, RIGHT, semi and anti joins), subqueries (IN, EXISTS,
  scalar, correlated), derived tables, views, CTEs, UNION / INTERSECT /
  EXCEPT, GROUP BY, HAVING, ORDER BY, LIMIT, window functions
  (ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE, COUNT /
  SUM / AVG / MIN / MAX over a window, LEAD / LAG, FIRST / LAST / NTH_VALUE,
  ROWS and RANGE frames, also with an INTERVAL: 4.9), COUNT / SUM / AVG / MIN / MAX
  (also DISTINCT), BIT_AND / BIT_OR / BIT_XOR, STD / VARIANCE (POP and SAMP),
  GROUP_CONCAT (4.11), WITH ROLLUP and GROUPING() (4.12), arithmetic and
  exact decimal division, CASE / IF /
  IFNULL / COALESCE / NULLIF, LIKE (every collation, MySQL's rules: 4.6), EXTRACT and date
  parts, DATE_ADD / DATE_SUB / INTERVAL arithmetic, DATEDIFF, TO_DAYS,
  TIMESTAMPDIFF (4.10), LAST_DAY, FLOOR / CEILING / SIGN / TRUNCATE / SQRT
  / LN / LOG,
  GREATEST / LEAST, CONCAT / CONCAT_WS, SUBSTRING / LEFT / RIGHT, TRIM,
  REPLACE, REVERSE, LPAD / RPAD, INSTR / LOCATE, CHAR_LENGTH / LENGTH,
  CAST / CONVERT of numbers and dates, DATE_FORMAT with a constant format,
  NOW() / CURDATE() / CURTIME() and the UTC_ variants (the statement's
  fixed value), prepared statement parameters and user variables.
- DECIMAL results beyond 38 digits: InnoDB answers, or rounded with a
  warning, or an error (`duckdb_decimal_overflow`).
- Follow every collation in comparisons, grouping and ordering (`_ci`,
  `_as_cs`, `general_ci`, latin1 ...).
- Column types: integers, DECIMAL up to 38 digits, FLOAT, DOUBLE, CHAR,
  VARCHAR, TEXT, BINARY, VARBINARY, BLOB, DATE, DATETIME, TIMESTAMP, YEAR,
  BIT, TIME, ENUM, SET; JSON and spatial with limits (below).
- Keep history: purge rows from InnoDB and keep them in DuckDB; query live
  or full history; archive partitions by purging them before dropping them.
- Survive DDL: ALTER, RENAME, TRUNCATE, partition changes without stopping
  replication or the applier.
- Read your own writes; KILL QUERY and `max_execution_time` stop a DuckDB
  query.
- Back up online with XtraBackup (`duckdb_backup_begin` /
  `duckdb_backup_end`), provision a replica with CLONE, recover to a point
  in time, restore one table's history (`duckdb_history_restore`), export
  the copies to Parquet, CSV or JSON and import them (`duckdb_export`,
  `duckdb_import`, `duckdb_history_import`); manual: Backup and restore,
  Import and export.

### Cannot (in this version)

- Write to DuckDB directly: all writes go to InnoDB.
- Offload everything: UPPER / LOWER, CAST of strings,
  DATE_FORMAT week codes (%U %u %V %v %X %x), SYSDATE(), REGEXP, `<=>`,
  bit operators, JSON functions, recursive CTEs, LATERAL; with
  `duckdb_grouped_spelling = STRICT`, a grouped string whose group holds
  'a' and 'A' (or 'a '). They run on InnoDB.
- Column type VECTOR, DECIMAL above 38 digits: the table cannot be loaded.
  JSON and spatial columns load (2026-11-23), but only selecting them,
  `IS NULL` and `COUNT` run in DuckDB; JSON / spatial functions and
  comparisons run on InnoDB.
- Tables without a primary key, with zero dates; with
  `innodb_native_foreign_keys = ON`, children of cascading foreign keys
  (with the default OFF every foreign key works).
- UPDATE / DELETE statements on archived rows, or on a history table under
  FULL scope: archived rows are changed only through
  `duckdb_history_delete` / `duckdb_history_update`.
- `binlog_encryption=ON`, `duckdb_encryption`, XA transactions on loaded
  tables.
- Reclaim the space of dropped copies and old versions (later phase).
- Refresh after DDL incrementally: the whole table is loaded again.

---

## 15. Clean up

First remove the history copies: dropping the database would leave them in
the lake as stale copies (that is their purpose).

```sql
SET SESSION duckdb_unload_history_confirm = ON;
ALTER TABLE tut.readings SECONDARY_UNLOAD;
ALTER TABLE tut.sales SECONDARY_UNLOAD;
SET SESSION duckdb_unload_history_confirm = OFF;
```

Then drop the database and stop the server:

```bash
m -e "DROP DATABASE tut"
"$BASE/stop"
# rm -rf "$BASE"        # everything, including the lake
```
