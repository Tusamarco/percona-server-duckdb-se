/* Copyright (c) 2026-present, Marco Tusa. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef STORAGE_DUCKDB_DUCKDB_DDL_H_
#define STORAGE_DUCKDB_DUCKDB_DDL_H_

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace duckdb_se {

/** Column renames of a refresh: (old name, new name), in order. */
using ColumnRenames = std::vector<std::pair<std::string, std::string>>;

/** One column clause of an ALTER TABLE (DWL#11 11d), in statement order:
    ADD [COLUMN] c, DROP [COLUMN] c, RENAME COLUMN a TO b, MODIFY c (and
    CHANGE a b: RENAME a b, then MODIFY b). */
struct ColumnOp {
  enum class Kind { ADD, DROP, RENAME, MODIFY };
  Kind kind;
  std::string name;
  std::string new_name;  // RENAME only
};
using ColumnOps = std::vector<ColumnOp>;

/** A table named by a statement, with the default database applied. */
struct TableName {
  std::string db;
  std::string table;
  bool operator==(const TableName &o) const {
    return db == o.db && table == o.table;
  }
};

/**
  What a DDL statement from the binary log does to the tables it names, as far
  as the DuckDB copies are concerned (DWL#4 step 4d). We do not need the full
  MySQL grammar: only which tables change shape or data, which are renamed,
  and which columns are renamed (to keep archived rows of history tables).
*/
struct DdlStatement {
  /** Tables whose copy must be rebuilt from InnoDB (after the renames). */
  std::vector<TableName> refresh;
  /** Table renames, in statement order: RENAME TABLE, ALTER ... RENAME TO. */
  std::vector<std::pair<TableName, TableName>> renames;
  /** Column renames of the refreshed table (old name, new name). */
  ColumnRenames column_renames;
  /** The refreshed table's column clauses (DWL#11 11d) and whether every
      change of the statement is one of them: then the copy may be changed
      in place instead of rebuilt (the load decides, the table open). */
  ColumnOps column_ops;
  bool in_place_candidate{false};
  /** Tables whose only change is SECONDARY_ENGINE_ATTRIBUTE (DWL#8): the
      load decides whether a rebuild is needed (retain_history) or only
      metadata (history_undo_days). */
  std::vector<TableName> attribute_only;
  /** Tables whose rows the statement removes without row events (DWL#17
      17a): TRUNCATE TABLE, ALTER TABLE ... DROP / TRUNCATE PARTITION. Each
      is in `refresh` too. In a duckdb_avoid_purge transaction a history
      copy keeps the removed rows as archived rows. */
  std::vector<TableName> removes_rows;

  bool empty() const {
    return refresh.empty() && renames.empty() && attribute_only.empty();
  }
};

/**
  Reads a query event's statement. Statements that do not concern table copies
  (DML, BEGIN, CREATE TABLE, DROP TABLE, which the server already sends to the
  plugin, SECONDARY_LOAD / SECONDARY_UNLOAD, index-only changes) give an empty
  result. Unknown ALTER TABLE clauses count as changes (a needless refresh is
  safe, a missed one is not). lower_case_names: lower_case_table_names is not
  0, names are compared in lower case.
*/
DdlStatement parse_ddl(std::string_view query, const std::string &default_db,
                       bool lower_case_names);

/**
  The tables a DML statement written to the binary log as text writes
  (INSERT, REPLACE, UPDATE, DELETE, LOAD DATA; binlog_format STATEMENT or
  MIXED in the writing session). Empty for anything else. May include a
  table a multi-table statement only reads (safe for marking copies stale).
*/
std::vector<TableName> parse_dml_targets(std::string_view query,
                                         const std::string &default_db,
                                         bool lower_case_names);

/**
  The renames of `first` followed by those of `then`, as one mapping from the
  names before `first` (a->b then b->c gives a->c). A refresh that waits for a
  later RENAME collects the column renames of every DDL until then.
*/
ColumnRenames compose_renames(const ColumnRenames &first,
                              const ColumnRenames &then);

/** Renames as text, for lake.__mysql.tables.pending_renames, and back. */
std::string encode_renames(const ColumnRenames &renames);
ColumnRenames decode_renames(std::string_view text);

/**
  Where a copy stopped being applied before its refresh (a binary log
  position) and the names its table had since then (DWL#11 11c-1): the
  refresh reads that range for the table's purges, whose rows are no longer
  in InnoDB and must become archived rows of the new copy.
*/
struct RefreshFrom {
  std::string file;
  unsigned long long pos{0};
  std::vector<TableName> names;
  /** DWL#17 17a: the statement at `file:pos` (the first of the refresh)
      removes rows of the table, in a transaction tagged duckdb_avoid_purge
      or not, committed at `first_time` (microseconds since the epoch). The
      later statements of the refresh are read from the binary log. */
  bool first_removes{false};
  bool first_tagged{false};
  unsigned long long first_time{0};
  bool empty() const { return file.empty(); }
};
/** For lake.__mysql.tables.pending_from, and back (empty if invalid). */
std::string encode_refresh_from(const RefreshFrom &from);
RefreshFrom decode_refresh_from(std::string_view text);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_DDL_H_
