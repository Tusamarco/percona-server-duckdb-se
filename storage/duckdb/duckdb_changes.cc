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

#include "storage/duckdb/duckdb_changes.h"

#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

namespace duckdb_se {

namespace {

std::string row_to_string(const Row &row) {
  std::string out = "(";
  for (size_t i = 0; i < row.size(); i++) {
    if (i > 0) out += ", ";
    out += row[i].to_string();
  }
  return out + ")";
}

}  // namespace

std::string KeyChange::to_string() const {
  std::string out = "original=";
  switch (original) {
    case Original::KEEP:
      out += "KEEP";
      break;
    case Original::DELETE:
      out += "DELETE";
      break;
    case Original::ARCHIVE:
      out += "ARCHIVE";
      break;
  }
  for (const ArchivedRow &a : archived_rows)
    out += " archived=" + row_to_string(a.row);
  if (has_live_row) out += " live=" + row_to_string(live_row);
  return out;
}

namespace {

void append_bytes(std::string *key, const void *p, size_t n) {
  key->append(static_cast<const char *>(p), n);
}

// One key value, exactly: the kind, then the value. Strings carry their
// length, so two values never run into each other in a composite key.
void append_key_value(std::string *key, const Value &v) {
  key->push_back(static_cast<char>(v.kind));
  switch (v.kind) {
    case Value::Kind::NUL:
      break;
    case Value::Kind::INT:
    case Value::Kind::DATE:
    case Value::Kind::TIMESTAMP:
      append_bytes(key, &v.i, sizeof(v.i));
      break;
    case Value::Kind::UINT:
      append_bytes(key, &v.u, sizeof(v.u));
      break;
    case Value::Kind::DOUBLE: {
      // InnoDB compares numerically: -0 and 0 are the same key.
      const double d = v.d == 0 ? 0.0 : v.d;
      append_bytes(key, &d, sizeof(d));
      break;
    }
    case Value::Kind::TEXT:
    case Value::Kind::BLOB: {
      // TEXT: the bytes the row image holds, as before (the images carry the
      // stored value, so one row always shows the same bytes).
      const uint64_t n = v.s.size();
      append_bytes(key, &n, sizeof(n));
      key->append(v.s);
      break;
    }
  }
}

}  // namespace

std::string TableChanges::key_of(const Row &row) const {
  std::string key;
  for (const unsigned int column : m_pk) {
    // A missing column (never in a FULL row image) still makes a key of its
    // own: a type byte no value has.
    if (column < row.size())
      append_key_value(&key, row[column]);
    else
      key.push_back('?');
  }
  return key;
}

std::string TableChanges::readable_key(const Row &row) const {
  return key_text(key_values(row));
}

std::string TableChanges::key_text(const Row &key_values) {
  std::string key = "(";
  for (size_t i = 0; i < key_values.size(); i++) {
    if (i > 0) key += ", ";
    key += key_values[i].to_string();
  }
  return key + ")";
}

Row TableChanges::key_values(const Row &row) const {
  Row key;
  key.reserve(m_pk.size());
  for (const unsigned int column : m_pk)
    key.push_back(column < row.size() ? row[column] : Value());
  return key;
}

bool TableChanges::insert(Row &&row, std::string *err) {
  m_input_rows++;
  return insert_row(std::move(row), err);
}

bool TableChanges::update(const Row &before, Row &&after, std::string *err) {
  m_input_rows++;
  remove_row(before, /*purge=*/false, 0);
  return insert_row(std::move(after), err);
}

void TableChanges::remove(const Row &before, bool purge, uint64_t time) {
  m_input_rows++;
  remove_row(before, purge, time);
}

bool TableChanges::insert_row(Row &&row, std::string *err) {
  KeyChange &c = m_changes[key_of(row)];
  if (c.has_live_row) {
    *err = "duplicate insert of key " + readable_key(row) +
           " in one change set";
    return true;
  }
  if (c.key_row.empty()) c.key_row = key_values(row);
  c.has_live_row = true;
  c.live_row = std::move(row);
  return false;
}

void TableChanges::remove_row(const Row &before, bool purge, uint64_t time) {
  KeyChange &c = m_changes[key_of(before)];
  if (c.key_row.empty()) c.key_row = key_values(before);
  remove_from(&c, purge, time);
}

void TableChanges::remove_from(KeyChange *c, bool purge, uint64_t time) const {
  // A purge keeps the row in DuckDB only on retain_history tables (DWL#5).
  const bool archive = purge && m_history;
  if (c->has_live_row) {
    // The live row was inserted in this change set.
    if (archive) c->archived_rows.push_back({std::move(c->live_row), time});
    c->has_live_row = false;
    c->live_row.clear();
    return;
  }
  // Removing a key that has no live row any more (already deleted or archived
  // in this change set) changes nothing.
  if (c->original == KeyChange::Original::KEEP) {
    c->original =
        archive ? KeyChange::Original::ARCHIVE : KeyChange::Original::DELETE;
    if (archive) c->original_archived_at = time;
  }
}

bool TableChanges::merge(TableChanges &&later, std::string *err) {
  m_input_rows += later.m_input_rows;
  for (auto it = later.m_changes.begin(); it != later.m_changes.end();) {
    auto here = m_changes.find(it->first);
    if (here == m_changes.end()) {
      // A key new here: applying `later` after nothing is `later` itself.
      auto next = std::next(it);
      m_changes.insert(later.m_changes.extract(it));
      it = next;
      continue;
    }
    KeyChange &c = it->second;
    KeyChange &b = here->second;
    // What `later` does to the row that existed before it is a removal on top
    // of our state: it removes our live row, or the original row.
    if (c.original != KeyChange::Original::KEEP)
      remove_from(&b, c.original == KeyChange::Original::ARCHIVE,
                  c.original_archived_at);
    for (ArchivedRow &a : c.archived_rows)
      b.archived_rows.push_back(std::move(a));
    if (c.has_live_row) {
      if (b.has_live_row) {
        *err = "duplicate insert of key " + key_text(b.key_row) +
               " in one batch";
        return true;
      }
      b.has_live_row = true;
      b.live_row = std::move(c.live_row);
    }
    ++it;
  }
  later.m_changes.clear();
  return false;
}

unsigned long long TableChanges::net_changes() const {
  unsigned long long n = 0;
  for (const auto &entry : m_changes)
    if (entry.second.has_effect()) n++;
  return n;
}

}  // namespace duckdb_se
