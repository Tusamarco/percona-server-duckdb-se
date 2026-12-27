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

#ifndef STORAGE_DUCKDB_DUCKDB_SESSION_H_
#define STORAGE_DUCKDB_DUCKDB_SESSION_H_

#include <string>
#include <vector>

class THD;
class Security_context;
class Srv_session;

namespace duckdb_se {

/** The plugin's st_plugin_int, needed to attach threads to the session
    service. Set at plugin init. */
void set_session_plugin(const void *plugin);

/**
  Attaches the calling thread to the session service, once for the life of
  the thread and at the top of its stack (the service records the stack start
  for overrun checks). true on error. The caller keeps the result: no
  thread_local here, the plugin's static TLS space is used up by DuckDB
  (initial-exec TLS model; dlopen fails with "cannot allocate memory in
  static TLS block").
*/
bool session_thread_attach();

/**
  Detaches the thread if it was attached, and ends it for mysys
  (srv_session_deinit_thread() calls my_thread_end()). Called last, in place
  of my_thread_end().
*/
void session_thread_end(bool attached);

/**
  Runs statements in an internal server session, on the calling thread (the
  binlog reader; DWL#4 step 4d), which must be attached. The session has the
  privileges of the
  replication applier without PRIVILEGE_CHECKS_USER (skip_grants,
  sql/rpl_rli.cc) and runs with sql_log_bin=0: nothing it does is written to
  the binary log, so nothing is replicated and no GTID is created. Stops at
  the first error. true on error; *sql_errno gets the MySQL error number (0
  if the statement did not run).
*/
/**
  Runs setup statements as run_internal_statements() does, then `query`
  with the privileges of `as` (the security context of a client session,
  with its active roles): whatever `query` reads or calls is checked
  against that account, not the internal one (DWL#8: a history request's
  WHERE comes from the user). The client session must not change while
  this runs (its thread waits). true on error.
*/
bool run_statements_as(const std::vector<std::string> &setup,
                       const std::string &query, const Security_context *as,
                       std::string *err, unsigned *sql_errno);

/**
  A session that runs statements as a client account (the live import,
  DWL#14 14g-3, writes InnoDB rows through it). The setup statements run
  first with the internal privileges (session variables the caller chose,
  such as its sql_log_bin); then the session takes the client's security
  context with its active roles, so MySQL checks every later statement
  against that account. It is never marked internal: read_only and
  super_read_only apply to it as to the client. Opened and used on the
  client's own thread, which waits. Closed by the destructor.
*/
class ClientSession {
 public:
  ClientSession() = default;
  ClientSession(const ClientSession &) = delete;
  ClientSession &operator=(const ClientSession &) = delete;
  ~ClientSession() { close(); }

  /* true on error (*err, *sql_errno). */
  bool open(const Security_context *as, const std::vector<std::string> &setup,
            std::string *err, unsigned *sql_errno);
  /* One statement; *affected gets its affected rows. true on error. */
  bool run(const std::string &sql, unsigned long long *affected,
           std::string *err, unsigned *sql_errno);
  void close();

 private:
  Srv_session *session_{nullptr};
};

bool run_internal_statements(const std::vector<std::string> &statements,
                             std::string *err, unsigned *sql_errno,
                             bool log_bin = false);

/* Whether the server accepts internal sessions now (false while it starts,
   before it is ready for connections, and while it shuts down). */
bool internal_statements_available();
/* log_bin = true (DWL#8 replicated history requests): the statements are
   written to the binary log with their own GTID, so they replicate. */

/**
  The THD is one of our internal sessions while run_internal_statements()
  runs. Used by the duckdb_guard plugin to let these statements pass
  read_only / super_read_only (they write only to DuckDB, never to the binary
  log): the server clears THD::skip_readonly_check at the start of every
  statement, so the guard sets it again at the pre-parse event, which comes
  after that reset and before the read-only check. One atomic load when no
  internal session is open.
*/
bool is_internal_session(const THD *thd);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_SESSION_H_
