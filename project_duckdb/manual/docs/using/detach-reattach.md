# Detach and reattach

This page describes how we detach a table from its DuckDB copy and attach it
again: for a classic table the copy is simply dropped and rebuilt; for a
history table the copy, with its archived rows, is kept and can be
reattached by the same table, or adopted by a table with another name. A
takeover of archived rows requires the same table structure, and we can
check it without loading anything.

## Classic table

```sql
ALTER TABLE orders SECONDARY_UNLOAD;      -- detach: copy dropped
ALTER TABLE orders SECONDARY_LOAD;        -- attach again: full copy from InnoDB
-- or remove the engine altogether:
ALTER TABLE orders SECONDARY_ENGINE = NULL;   -- copy dropped
```

## History table: detach and keep the history {#history-detach}

```sql
ALTER TABLE orders_h SECONDARY_ENGINE = NULL;
-- warning: DuckDB copy of shop.orders_h kept and marked stale: it holds archived rows
```

The copy is no longer updated. To delete it instead (the table stays), use
`duckdb_discard_stale_copy` with the confirmation (see
[Delete a history table and its history](load-unload.md#delete-history)).

To reattach it later, with the live rows from InnoDB and the archived rows
kept:

```sql
ALTER TABLE orders_h SECONDARY_ENGINE = duckdb,
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';
ALTER TABLE orders_h SECONDARY_LOAD;      -- log: reattached shop.orders_h ...
```

The same works after `DROP TABLE` followed by `CREATE TABLE` with the same
name.

## The structure must be the same {#structure-check}

Reattach, resync and adopt take over existing archived rows, so the table
must have exactly the structure of the copy:

- the same columns, by name (the order does not matter);
- the same type for each column;
- the same primary key columns. A different primary key is always refused.

Any difference refuses the load, and every difference is listed:

```sql
ALTER TABLE orders_h SECONDARY_LOAD;
-- ERROR 3877: shop.orders_h: the structure does not match the history copy
--   shop.orders_h (2 differences, see SHOW WARNINGS); nothing loaded
SHOW WARNINGS;
-- column note: in the history copy, missing in the new table (1200 archived values)
-- column amount: type DECIMAL(12,2) in the history copy, INTEGER in the new table
```

### Check without loading

With [`duckdb_history_check_only`](../reference/variables.md#duckdb_history_check_only)
the load only runs the structure check:

```sql
SET SESSION duckdb_history_check_only = ON;
ALTER TABLE orders_h SECONDARY_LOAD;
-- always an error, giving the result, e.g.:
-- structure check passed: shop.orders_h can reattach its history copy;
--   nothing loaded (duckdb_history_check_only=ON)
SET SESSION duckdb_history_check_only = OFF;
```

!!! tip
    With `mysql -e "...; SHOW WARNINGS"` the statements after an error are
    skipped. Run the check in an interactive session, or with a
    here-document and `--force`.

!!! note "Copies loaded by older versions"
    Copies loaded before the primary key was recorded have no recorded
    primary key until their first change after the upgrade. Until then a
    takeover is refused with `primary key: unknown for the history copy`.

## Give the history to a table with another name (adopt_history_from) {#adopt-history-from}

When the old table no longer exists (it was dropped, or its engine was
removed) and a table with another name should continue its history, we use
the `adopt_history_from` key of `SECONDARY_ENGINE_ATTRIBUTE` (see
[SECONDARY_ENGINE_ATTRIBUTE](tables.md#secondary-engine-attribute)):

```sql
CREATE TABLE orders_v2 (
  id BIGINT PRIMARY KEY, amount DECIMAL(12,2), created_at DATETIME
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE =
    '{"retain_history": true, "adopt_history_from": "shop.orders_h"}';
-- optional: SET SESSION duckdb_history_check_only = ON; ALTER ... SECONDARY_LOAD;
ALTER TABLE orders_v2 SECONDARY_LOAD;
-- log: loaded (adopting the history copy shop.orders_h) shop.orders_v2 in the lake
```

Conditions:

- The source copy exists, has `retain_history` and is stale. A copy still
  used by its table is refused: rename that table with `RENAME TABLE`
  instead (see [DDL](ddl.md)).
- The new table has no copy of its own.
- The structure is the same (see [above](#structure-check)).

After the load the source copy no longer exists. The attribute is ignored as
long as the table has its own copy.
