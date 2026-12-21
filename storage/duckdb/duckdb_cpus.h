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

#ifndef STORAGE_DUCKDB_DUCKDB_CPUS_H_
#define STORAGE_DUCKDB_DUCKDB_CPUS_H_

/*
  The cgroup CPU quota (DWL#12 step 7): docker --cpus, Kubernetes CPU limits.
  The server's my_num_vcpus() counts the CPU affinity only; we take the
  smaller of the two. Plain C++, no server code: the unit tests link it.
*/

#include <functional>
#include <string>

namespace duckdb_se {

/**
  CPUs allowed by a cgroup v2 `cpu.max` ("<quota> <period>" or "max
  <period>"), rounded up. 0: no quota, or text we do not understand.
*/
unsigned parse_cpu_max(const std::string &text);

/**
  CPUs allowed by cgroup v1 `cpu.cfs_quota_us` and `cpu.cfs_period_us`,
  rounded up. 0: no quota (-1), or text we do not understand.
*/
unsigned parse_cfs_quota(const std::string &quota, const std::string &period);

/** Reads a whole file into *out; false if it cannot be read. */
using FileReader =
    std::function<bool(const std::string &path, std::string *out)>;

/**
  The smallest CPU quota of this process's cgroup and its ancestors, from
  the contents of /proc/self/cgroup; 0 when no quota is set. We walk up to
  the root: a quota may be set on a parent (a Kubernetes pod), and inside a
  container without its own cgroup namespace the path is the host's while
  the container's cgroup is mounted at the root.
*/
unsigned cgroup_cpu_quota(const std::string &proc_self_cgroup,
                          const FileReader &read);

/** The same, reading /proc/self/cgroup and /sys/fs/cgroup. */
unsigned cgroup_cpu_quota();

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_CPUS_H_
