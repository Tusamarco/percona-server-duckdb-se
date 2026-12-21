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

#include "storage/duckdb/duckdb_lanes.h"

#include <atomic>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "sql/sql_class.h"
#include "sql/sql_digest.h"
#include "sql/sql_digest_stream.h"

namespace duckdb_se {

namespace {

using Key = std::array<unsigned char, 32>;

struct KeyHash {
  size_t operator()(const Key &k) const {
    size_t h;
    memcpy(&h, k.data(), sizeof(h));  // the key is already a hash
    return h;
  }
};

// The bytes the history allocates (list and hash nodes, bucket array),
// counted exactly; malloc's own overhead per allocation is not in it.
std::atomic<unsigned long long> g_bytes{0};

template <class T>
struct CountingAlloc {
  using value_type = T;
  CountingAlloc() = default;
  template <class U>
  CountingAlloc(const CountingAlloc<U> &) noexcept {}
  T *allocate(size_t n) {
    T *p = std::allocator<T>().allocate(n);
    g_bytes += n * sizeof(T);
    return p;
  }
  void deallocate(T *p, size_t n) noexcept {
    g_bytes -= n * sizeof(T);
    std::allocator<T>().deallocate(p, n);
  }
  template <class U>
  bool operator==(const CountingAlloc<U> &) const noexcept {
    return true;
  }
};

// The shapes seen, least recently used last, within duckdb_lane_history_size
// bytes (DWL#12). Not touched by writes: a run time stays valid when rows
// change.
struct Shape {
  Key key;
  double avg_ms;
};
using ShapeList = std::list<Shape, CountingAlloc<Shape>>;
std::mutex g_mutex;
ShapeList g_lru;
std::unordered_map<Key, ShapeList::iterator, KeyHash, std::equal_to<Key>,
                   CountingAlloc<std::pair<const Key, ShapeList::iterator>>>
    g_index;
std::atomic<unsigned long long> g_hits{0};
std::atomic<unsigned long long> g_misses{0};
std::atomic<unsigned long long> g_entries{0};

// One unusual run (other values, a cold cache) moves the average, not the
// lane: each new run counts for 30%.
constexpr double kNewRunWeight = 0.3;

// Under g_mutex. Drops the least recently used shapes until the history
// fits in `limit` bytes. The bytes include the index's bucket array: when it
// is sized for many more shapes than are left (after a lowered limit, or on
// a server that saw many shapes), we shrink it first. Evicting shapes to pay
// for empty buckets would empty the history, the most recent shape included.
void trim(unsigned long long limit) {
  while (g_bytes > limit) {
    if (g_index.bucket_count() > 2 * g_index.size() + 16) {
      g_index.rehash(0);
      if (g_bytes <= limit) break;
    }
    if (g_lru.empty()) {
      decltype(g_index)().swap(g_index);  // a new map allocates nothing
      break;
    }
    g_index.erase(g_lru.back().key);
    g_lru.pop_back();
  }
  g_entries = g_lru.size();
}

// The statement's shape: MySQL's digest (values replaced by '?') and the
// current database (the same text reads other tables in another database).
// None when the digest is off (max_digest_length = 0), truncated (longer
// than max_digest_length: two statements could share it) or missing
// (prepared statements, to verify).
bool shape_key(THD *thd, Key *key) {
  if (thd->m_digest == nullptr) return false;
  const sql_digest_storage &d = thd->m_digest->m_digest_storage;
  if (d.is_empty() || d.m_full) return false;
  compute_digest_hash(&d, key->data());
  const LEX_CSTRING &db = thd->db();
  const size_t h =
      std::hash<std::string>()(std::string(db.str != nullptr ? db.str : "",
                                           db.str != nullptr ? db.length : 0));
  unsigned char hb[sizeof(h)];
  memcpy(hb, &h, sizeof(h));
  for (size_t i = 0; i < sizeof(h); i++) (*key)[i] ^= hb[i];
  return true;
}

bool lookup(const Key &key, double *avg_ms) {
  std::lock_guard<std::mutex> g(g_mutex);
  auto it = g_index.find(key);
  if (it == g_index.end()) return false;
  g_lru.splice(g_lru.begin(), g_lru, it->second);
  *avg_ms = it->second->avg_ms;
  return true;
}

// The InnoDB plan cost of each session's statement, from the InnoDB
// planning pass to the lane choice (same query_id).
struct Cost {
  query_id_t query_id;
  double cost;
};
std::mutex g_cost_mutex;
std::unordered_map<const THD *, Cost> g_costs;

}  // namespace

void lane_history_record(const Key &key, double ms) {
  const unsigned long long limit = lane_history_size();
  std::lock_guard<std::mutex> g(g_mutex);
  if (limit == 0) {
    trim(0);
    return;
  }
  auto it = g_index.find(key);
  if (it != g_index.end()) {
    Shape &s = *it->second;
    s.avg_ms = s.avg_ms * (1 - kNewRunWeight) + ms * kNewRunWeight;
    g_lru.splice(g_lru.begin(), g_lru, it->second);
  } else {
    g_lru.push_front(Shape{key, ms});
    g_index.emplace(key, g_lru.begin());
  }
  trim(limit);
}

LaneChoice choose_lane(THD *thd, double innodb_cost) {
  LaneChoice c;
  c.cost = innodb_cost;
  c.has_key = shape_key(thd, &c.key);
  switch (query_lane(thd)) {
    case 1:
      c.lane = Lane::SHORT;
      c.reason = "duckdb_query_lane=SHORT";
      return c;
    case 2:
      c.lane = Lane::HEAVY;
      c.reason = "duckdb_query_lane=HEAVY";
      return c;
    default:
      break;
  }
  const unsigned int short_ms = short_query_time_ms();
  if (c.has_key && short_ms > 0 && lane_history_size() > 0) {
    if (lookup(c.key, &c.history_ms)) {
      g_hits++;
      c.lane = c.history_ms < short_ms ? Lane::SHORT : Lane::HEAVY;
      c.reason = "average time of earlier runs (duckdb_short_query_time)";
      return c;
    }
    g_misses++;
  }
  const unsigned long long short_cost = short_query_cost();
  if (innodb_cost >= 0 && short_cost > 0) {
    c.lane = innodb_cost < static_cast<double>(short_cost) ? Lane::SHORT
                                                            : Lane::HEAVY;
    c.reason = "cost of the InnoDB plan (duckdb_short_query_cost)";
    return c;
  }
  c.lane = Lane::HEAVY;
  c.reason = innodb_cost < 0
                 ? "first run, no InnoDB plan (FORCED or FULL scope)"
                 : "first run, duckdb_short_query_cost is 0";
  return c;
}

void remember_innodb_cost(THD *thd, double cost) {
  std::lock_guard<std::mutex> g(g_cost_mutex);
  g_costs[thd] = Cost{thd->query_id, cost};
}

double take_innodb_cost(THD *thd) {
  std::lock_guard<std::mutex> g(g_cost_mutex);
  auto it = g_costs.find(thd);
  if (it == g_costs.end()) return -1;
  const double cost = it->second.query_id == thd->query_id ? it->second.cost
                                                           : -1;
  g_costs.erase(it);
  return cost;
}

void forget_innodb_cost(THD *thd) {
  std::lock_guard<std::mutex> g(g_cost_mutex);
  g_costs.erase(thd);
}

unsigned long long lane_history_hits() { return g_hits.load(); }
unsigned long long lane_history_misses() { return g_misses.load(); }
unsigned long long lane_history_entries() { return g_entries.load(); }
unsigned long long lane_history_bytes() { return g_bytes.load(); }

void lane_history_resize() {
  std::lock_guard<std::mutex> g(g_mutex);
  trim(lane_history_size());
}

}  // namespace duckdb_se
