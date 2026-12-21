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

#ifndef STORAGE_DUCKDB_DUCKDB_CHANGES_H_
#define STORAGE_DUCKDB_DUCKDB_CHANGES_H_

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "storage/duckdb/duckdb_row_decoder.h"

namespace duckdb_se {

using Row = std::vector<Value>;

/** A row inserted and then purge-deleted in a change set (DWL#5). */
struct ArchivedRow {
  Row row;
  /** Commit time of the purge, in microseconds since the epoch. */
  uint64_t archived_at{0};
};

/**
  Net effect of a transaction (4b) or a batch (4c) on one primary key of one
  table, relative to the state before the change set.
*/
struct KeyChange {
  enum class Original { KEEP, DELETE, ARCHIVE };
  /** What happens to the row that existed before the change set. Deleting a
      key that does not exist in DuckDB is a no-op, so DELETE is always safe. */
  Original original{Original::KEEP};
  /** Archive time of the original row, when original == ARCHIVE. */
  uint64_t original_archived_at{0};
  /** The typed primary-key values for DuckDB, in primary-key order (only
      the key columns: DWL#11 11g). */
  Row key_row;
  /** Rows inserted and then purge-deleted in the change set: they are added
      with __archived_at set (history tables only). */
  std::vector<ArchivedRow> archived_rows;
  bool has_live_row{false};
  /** Final live row to insert. */
  Row live_row;

  bool has_effect() const {
    return original != Original::KEEP || has_live_row ||
           !archived_rows.empty();
  }
  std::string to_string() const;
};

/** Changes to one table, collapsed per primary key (DWL#4, DWL#5). */
class TableChanges {
 public:
  TableChanges(std::vector<unsigned int> primary_key, bool retain_history)
      : m_pk(std::move(primary_key)), m_history(retain_history) {}

  /** Rows are taken (moved): the reader decodes each row image once and
      hands it over (DWL#11 11g). */
  bool insert(Row &&row, std::string *err);
  /** An update is a real delete of the old key and an insert of the new row. */
  bool update(const Row &before, Row &&after, std::string *err);
  /**
    purge=true: delete in a duckdb_avoid_purge transaction committed at `time`
    (microseconds since the epoch), the archive time.
  */
  void remove(const Row &before, bool purge, uint64_t time);
  /**
    Adds the changes of a later change set of the same table on top of these:
    the result is what applying both in order does. `later` is consumed: its
    keys new here move over as they are, the others give up their rows.
    true on error.
  */
  bool merge(TableChanges &&later, std::string *err);

  using Changes = std::unordered_map<std::string, KeyChange>;
  /** Keyed by key_of(), in no particular order. */
  const Changes &changes() const { return m_changes; }
  const std::vector<unsigned int> &primary_key() const { return m_pk; }
  bool retain_history() const { return m_history; }
  /** Row operations received (an update counts once). */
  unsigned long long input_rows() const { return m_input_rows; }
  /** Keys with an effect after collapse. */
  unsigned long long net_changes() const;

  /**
    The collapse key: the primary-key part of a row, encoded exactly (a type
    byte, then the value's bytes; strings with their length). Two rows have
    the same key exactly when their key columns hold the same values. Not
    readable: messages use readable_key().
  */
  std::string key_of(const Row &row) const;
  /** The primary-key part of a row as text, for messages. */
  std::string readable_key(const Row &row) const;
  /** Key values (a KeyChange's key_row) as text, for messages and the debug
      log. */
  static std::string key_text(const Row &key_values);

 private:
  /** The primary-key values of a row, in primary-key order. */
  Row key_values(const Row &row) const;
  bool insert_row(Row &&row, std::string *err);
  void remove_row(const Row &before, bool purge, uint64_t time);
  /** A removal on the change of one key (remove_row() after the lookup). */
  void remove_from(KeyChange *c, bool purge, uint64_t time) const;

  std::vector<unsigned int> m_pk;
  bool m_history;
  Changes m_changes;
  unsigned long long m_input_rows{0};
};

/**
  Estimated heap bytes of one decoded row (DWL#12 step 6): the values and
  the strings they own (libstdc++ keeps up to 15 bytes inside the string).
  The same estimate as duckdb_apply_batch_memory_max.
*/
inline unsigned long long row_memory(const Row &row) {
  unsigned long long b = row.capacity() * sizeof(Value);
  for (const Value &v : row) {
    if (v.s.capacity() > 15) b += v.s.capacity() + 1;
    if (v.w.capacity() > 15) b += v.w.capacity() + 1;
  }
  return b;
}

/** Estimated bytes of one change besides its rows: the KeyChange, its map
    node and its key text (DWL#12 step 6). */
constexpr unsigned long long kChangeMemory = sizeof(KeyChange) + 64;

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_CHANGES_H_
