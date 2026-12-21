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

#include "storage/duckdb/duckdb_cpus.h"

#include <climits>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

namespace duckdb_se {

namespace {

// quota / period rounded up, as DuckDB does (cgroups.cpp): 1.5 CPUs allow
// two threads to make progress.
unsigned cpus_of(long long quota, long long period) {
  if (quota <= 0 || period <= 0) return 0;
  const long long n = (quota + period - 1) / period;
  return n > static_cast<long long>(UINT_MAX) ? UINT_MAX
                                              : static_cast<unsigned>(n);
}

bool parse_ll(const std::string &text, long long *v) {
  char extra = 0;
  return std::sscanf(text.c_str(), "%lld %c", v, &extra) == 1;
}

// Paths from `path` up to "/" ("/a/b", "/a", "/").
std::vector<std::string> self_and_ancestors(std::string path) {
  std::vector<std::string> out;
  if (path.empty() || path[0] != '/') path = "/" + path;
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  for (;;) {
    out.push_back(path);
    if (path == "/") break;
    const size_t slash = path.rfind('/');
    path = slash == 0 ? "/" : path.substr(0, slash);
  }
  return out;
}

std::string dir_of(const std::string &root, const std::string &path) {
  return path == "/" ? root : root + path;
}

void keep_smaller(unsigned n, unsigned *best) {
  if (n != 0 && (*best == 0 || n < *best)) *best = n;
}

}  // namespace

unsigned parse_cpu_max(const std::string &text) {
  char quota[32] = {0};
  long long period = 0;
  if (std::sscanf(text.c_str(), "%31s %lld", quota, &period) != 2) return 0;
  long long q = 0;
  if (!parse_ll(quota, &q)) return 0;  // "max": no quota
  return cpus_of(q, period);
}

unsigned parse_cfs_quota(const std::string &quota, const std::string &period) {
  long long q = 0, p = 0;
  if (!parse_ll(quota, &q) || !parse_ll(period, &p)) return 0;
  return cpus_of(q, p);  // -1: no quota
}

unsigned cgroup_cpu_quota(const std::string &proc_self_cgroup,
                          const FileReader &read) {
  unsigned best = 0;
  std::istringstream lines(proc_self_cgroup);
  std::string line;
  while (std::getline(lines, line)) {
    // "<hierarchy id>:<controllers>:<path>"; cgroup v2 is "0::<path>".
    const size_t c1 = line.find(':');
    const size_t c2 = c1 == std::string::npos ? c1 : line.find(':', c1 + 1);
    if (c2 == std::string::npos) continue;
    const std::string controllers = line.substr(c1 + 1, c2 - c1 - 1);
    const std::string path = line.substr(c2 + 1);
    if (controllers.empty()) {
      for (const std::string &p : self_and_ancestors(path)) {
        std::string text;
        if (read(dir_of("/sys/fs/cgroup", p) + "/cpu.max", &text))
          keep_smaller(parse_cpu_max(text), &best);
      }
      continue;
    }
    // cgroup v1: the hierarchy with the "cpu" controller.
    bool has_cpu = false;
    std::istringstream names(controllers);
    std::string name;
    while (std::getline(names, name, ','))
      if (name == "cpu") has_cpu = true;
    if (!has_cpu) continue;
    for (const std::string &p : self_and_ancestors(path)) {
      const std::string dir = dir_of("/sys/fs/cgroup/cpu", p);
      std::string quota, period;
      if (read(dir + "/cpu.cfs_quota_us", &quota) &&
          read(dir + "/cpu.cfs_period_us", &period))
        keep_smaller(parse_cfs_quota(quota, period), &best);
    }
  }
  return best;
}

unsigned cgroup_cpu_quota() {
  const FileReader read = [](const std::string &path, std::string *out) {
    std::ifstream in(path);
    if (!in) return false;
    std::ostringstream s;
    s << in.rdbuf();
    *out = s.str();
    return true;
  };
  std::string self;
  if (!read("/proc/self/cgroup", &self)) return 0;
  return cgroup_cpu_quota(self, read);
}

}  // namespace duckdb_se
