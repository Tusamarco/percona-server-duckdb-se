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

#include "storage/duckdb/duckdb_backup.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "my_sys.h"
#include "mysql/binlog/event/binlog_event.h"
#include "mysql/binlog/event/control_events.h"  // Format_description_event
#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"  // FILE_ACL
#include "sql/auth/sql_security_ctx.h"
#include "sql/binlog.h"         // mysql_bin_log, Log_info
#include "sql/binlog_reader.h"  // Binlog_file_reader
#include "sql/log_event.h"      // Previous_gtids_log_event
#include "sql/mysqld.h"  // is_secure_file_path, opt_bin_log, lower_case_table_names
#include "sql/rpl_gtid.h"  // Gtid_set, gtid_state
#include "sql/sql_class.h"
#include "storage/duckdb/duckdb_applier.h"  // read_applied_position
#include "storage/duckdb/duckdb_binlog_reader.h"
#include "storage/duckdb/duckdb_ddl.h"   // parse_ddl
#include "storage/duckdb/duckdb_load.h"  // gtid_executed_set
#include "storage/duckdb/duckdb_lake.h"  // udf_error_text
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_udf.h"
#include "storage/duckdb/duckdb_types.h"  // quote_literal

namespace duckdb_se {

namespace {

namespace fs = std::filesystem;
namespace bev = mysql::binlog::event;

constexpr const char *kBegin = "duckdb_backup_begin";
constexpr const char *kEnd = "duckdb_backup_end";
constexpr const char *kLakeFile = "repository.duckdb";
constexpr const char *kSegment = "binlog_segment";
constexpr const char *kManifest = "manifest";
constexpr const char *kManifestHeader = "duckdb_backup_segment 1";
/** How long duckdb_backup_end waits for the applier to reach the end. */
constexpr unsigned long long kWaitAppliedMs = 60000;

// The backup begun and not ended. One at a time; a new begin replaces it.
struct Pending {
  bool active{false};
  std::string dir;
  BinlogPos start;
  std::string fingerprint;
  std::set<std::pair<std::string, std::string>> tables;
  Log_info *hold{nullptr};
  std::string since;
};

std::mutex g_state_mutex;  // g_pending
Pending g_pending;
// One begin or end at a time (they take long: file copies).
std::mutex g_op_mutex;

struct UdfState {
  bool done{false};
  bool failed{false};
  std::string text;
};

bool current_binlog_end(BinlogPos *pos, std::string *err) {
  Log_info info;
  if (mysql_bin_log.get_current_log(&info) != 0) {
    *err = "cannot read the current binary log position";
    return true;
  }
  *pos = BinlogPos{binlog_base_name(info.log_file_name), info.pos};
  return false;
}

std::string now_text() {
  const std::time_t t = std::time(nullptr);
  char buf[32];
  std::tm tm;
  localtime_r(&t, &tm);
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  return buf;
}

std::string pos_text(const BinlogPos &p) {
  return p.file + ":" + std::to_string(p.pos);
}

// The file (or directory) reaches the disk before we report it written.
bool sync_path(const fs::path &path, std::string *err) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    *err = "cannot open " + path.string() + " to sync it";
    return true;
  }
  const bool failed = ::fsync(fd) != 0;
  ::close(fd);
  if (failed) *err = "cannot sync " + path.string();
  return failed;
}

// Copies the first `bytes` bytes of `from` (all of it when bytes is 0).
bool copy_prefix(const fs::path &from, const fs::path &to,
                 unsigned long long bytes, std::string *err) {
  std::ifstream in(from, std::ios::binary);
  std::ofstream out(to, std::ios::binary | std::ios::trunc);
  if (!in || !out) {
    *err = "cannot copy " + from.string() + " to " + to.string();
    return true;
  }
  std::vector<char> buf(1 << 20);
  unsigned long long left = bytes;
  while (bytes == 0 || left > 0) {
    const std::streamsize want =
        bytes == 0 ? static_cast<std::streamsize>(buf.size())
                   : static_cast<std::streamsize>(
                         std::min<unsigned long long>(buf.size(), left));
    in.read(buf.data(), want);
    const std::streamsize got = in.gcount();
    if (got > 0) out.write(buf.data(), got);
    if (!out) {
      *err = "cannot write " + to.string();
      return true;
    }
    if (bytes != 0) left -= static_cast<unsigned long long>(got);
    if (got < want) break;
  }
  if (bytes != 0 && left != 0) {
    *err = from.string() + " is shorter than " + std::to_string(bytes) +
           " bytes";
    return true;
  }
  out.close();
  if (!out) {
    *err = "cannot write " + to.string();
    return true;
  }
  return sync_path(to, err);
}

// Holds a binary log (and every later one) against purge, as a reading
// replica's dump thread does.
bool hold_binlog(const std::string &file, Log_info **hold, std::string *err) {
  char name[FN_REFLEN];
  mysql_bin_log.make_log_name(name, file.c_str());
  auto *info = new Log_info();
  if (mysql_bin_log.find_log_pos(info, name, /*need_lock_index=*/true) != 0) {
    delete info;
    *err = "binary log " + file + " is not in the binary log index";
    return true;
  }
  info->thread_id = 0;
  mysql_bin_log.register_log_info(info);
  *hold = info;
  return false;
}

void release_hold(Log_info **hold) {
  if (*hold == nullptr) return;
  mysql_bin_log.unregister_log_info(*hold);
  delete *hold;
  *hold = nullptr;
}

// What a table copy is, for "nothing changed during the backup": DDL, a
// load, an unload, a drop or a rename changes it. History requests (rows of
// an InnoDB table, replayed like any change) and their marks are left out.
std::string registry_fingerprint(
    std::set<std::pair<std::string, std::string>> *tables) {
  std::string fp;
  for (const Registry::Listed &l : Registry::instance().list()) {
    if (tables != nullptr) tables->insert({l.db, l.table});
    fp += l.db + "." + l.table + "|" + (l.state.retain_history ? "h" : "c") +
          (l.state.stale ? "s" : "-") + (l.state.refresh_pending ? "p" : "-") +
          (l.state.refreshing ? "r" : "-") + "|" +
          pos_text(l.state.load_position) + "|" + l.state.pk_columns + "|" +
          l.state.weight_columns + "|" + std::to_string(l.state.undo_days) +
          "\n";
  }
  return fp;
}

bool common_checks(THD *thd, std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
    return true;
  }
  Security_context *sctx = thd->security_context();
  if (!sctx->has_global_grant(STRING_WITH_LEN("BACKUP_ADMIN")).first ||
      !sctx->check_access(FILE_ACL)) {
    *err = "the BACKUP_ADMIN and FILE privileges are required";
    return true;
  }
  if (!opt_bin_log) {
    *err = "the binary log is disabled";
    return true;
  }
  if (!Lake::instance().is_open()) {
    *err = "the DuckDB repository is not open (duckdb_enable)";
    return true;
  }
  return false;
}

bool check_directory(const std::string &dir_arg, fs::path *dir,
                     std::string *err) {
  *dir = fs::path(dir_arg);
  std::error_code ec;
  if (!dir->is_absolute() || !fs::is_directory(*dir, ec)) {
    *err = "'" + dir_arg + "' is not an existing directory (absolute path)";
    return true;
  }
  if (!is_secure_file_path(dir->c_str())) {
    *err = opt_secure_file_priv == nullptr
               ? std::string("secure_file_priv is NULL: the server writes no "
                             "files; set it to the backup directory or a "
                             "parent of it")
               : "'" + dir_arg + "' is outside secure_file_priv (" +
                     opt_secure_file_priv + ")";
    return true;
  }
  return false;
}

std::string same_dir_key(const fs::path &dir) {
  std::error_code ec;
  const fs::path canon = fs::weakly_canonical(dir, ec);
  return ec ? dir.lexically_normal().string() : canon.string();
}

// Under the apply mutex: nothing writes the lake while we record the cut,
// checkpoint and copy the file. Offloaded queries go on reading; InnoDB
// commits go on (the applier catches up after).
bool cut_and_copy(THD *thd, const fs::path &target, BinlogPos *start,
                  std::string *fingerprint,
                  std::set<std::pair<std::string, std::string>> *tables,
                  Log_info **hold, unsigned long long *bytes,
                  std::string *err) {
  std::lock_guard<std::mutex> guard(Lake::instance().apply_mutex());
  auto con = Lake::instance().connect(thd, err);
  if (!con) return true;
  std::string applied_gtid;
  if (read_applied_position(*con, start, &applied_gtid, err)) return true;
  if (start->empty()) {
    *err = "the binlog applier has no applied position yet: try again when "
           "duckdb_applied_file is set";
    return true;
  }
  // A refresh resumed at restore would read InnoDB at the backup's point
  // while the replay is still before it.
  for (const Registry::Listed &l : Registry::instance().list()) {
    if (l.state.refreshing || l.state.refresh_pending) {
      *err = "the copy of " + l.db + "." + l.table +
             " is being refreshed after a DDL: try again when "
             "INFORMATION_SCHEMA.DUCKDB_TABLES shows it LOADED";
      return true;
    }
  }
  if (con->run("BEGIN TRANSACTION", err)) return true;
  if (con->run("DELETE FROM lake.__mysql.backup_cut", err) ||
      con->run("INSERT INTO lake.__mysql.backup_cut (id, gtid_set, "
               "binlog_file, binlog_pos, created_at, state) VALUES (1, " +
                   quote_literal(gtid_executed_set()) + ", " +
                   quote_literal(start->file) + ", " +
                   std::to_string(start->pos) + ", now(), 'cut')",
               err) ||
      con->run("COMMIT", err)) {
    std::string ignored;
    con->run("ROLLBACK", &ignored);
    return true;
  }
  // Only the copy keeps the marker: on this server it would make a later
  // start take the lake for a restored one.
  auto drop_marker = [&con]() {
    std::string ignored;
    con->run("DELETE FROM lake.__mysql.backup_cut", &ignored);
  };
  // The WAL is written into the file; nothing writes the lake until we
  // release the apply mutex, so the file does not change while we copy it.
  if (con->run("CHECKPOINT lake", err)) {
    drop_marker();
    return true;
  }
  const fs::path lake = fs::path(Lake::instance().path());
  std::error_code ec;
  const fs::path wal = lake / (std::string(kLakeFile) + ".wal");
  if (fs::exists(wal, ec) && fs::file_size(wal, ec) > 0) {
    drop_marker();
    *err = "the DuckDB WAL is not empty after the checkpoint: try again";
    return true;
  }
  const fs::path tmp = target.string() + ".tmp";
  fs::remove(tmp, ec);
  if (copy_prefix(lake / kLakeFile, tmp, 0, err)) {
    fs::remove(tmp, ec);
    drop_marker();
    return true;
  }
  fs::rename(tmp, target, ec);
  if (ec) {
    *err = "cannot rename " + tmp.string() + ": " + ec.message();
    fs::remove(tmp, ec);
    drop_marker();
    return true;
  }
  drop_marker();
  *bytes = fs::file_size(target, ec);
  if (ec) *bytes = 0;
  *fingerprint = registry_fingerprint(tables);
  // Still under the apply mutex: the applier cannot move past P's file and
  // release it before we hold it.
  if (hold_binlog(start->file, hold, err)) {
    fs::remove(target, ec);
    return true;
  }
  return false;
}

bool run_begin(THD *thd, const std::string &dir_arg, std::string *text,
               std::string *err) {
  if (common_checks(thd, err)) return true;
  fs::path dir;
  if (check_directory(dir_arg, &dir, err)) return true;
  const fs::path target = dir / kLakeFile;
  std::error_code ec;
  if (fs::exists(target, ec) || fs::exists(dir / kSegment, ec)) {
    *err = "'" + dir_arg + "' holds a backup already (" + kLakeFile + " or " +
           kSegment + ")";
    return true;
  }
  std::unique_lock<std::mutex> op(g_op_mutex, std::try_to_lock);
  if (!op.owns_lock()) {
    *err = "another duckdb_backup_begin or duckdb_backup_end is running";
    return true;
  }
  BinlogPos start;
  std::string fingerprint;
  std::set<std::pair<std::string, std::string>> tables;
  Log_info *hold = nullptr;
  unsigned long long bytes = 0;
  if (cut_and_copy(thd, target, &start, &fingerprint, &tables, &hold, &bytes,
                   err))
    return true;
  std::string replaced;
  {
    std::lock_guard<std::mutex> g(g_state_mutex);
    if (g_pending.active) {
      replaced = " (the backup begun at " + g_pending.since + " into " +
                 g_pending.dir + " was not ended and is replaced)";
      DUCKDB_LOG_WARNING(
          "%s: the backup begun at %s into %s was not ended "
          "(duckdb_backup_end): it is replaced, and cannot be restored",
          kBegin, g_pending.since.c_str(), g_pending.dir.c_str());
      release_hold(&g_pending.hold);
    }
    g_pending.active = true;
    g_pending.dir = same_dir_key(dir);
    g_pending.start = start;
    g_pending.fingerprint = std::move(fingerprint);
    g_pending.tables = std::move(tables);
    g_pending.hold = hold;
    g_pending.since = now_text();
  }
  *text = "backup begun at " + pos_text(start) + ": " + target.string() +
          " (" + std::to_string(bytes) +
          " bytes). Run the InnoDB backup now (XtraBackup), then "
          "SELECT duckdb_backup_end('" +
          dir_arg + "')" + replaced;
  DUCKDB_LOG_INFO("%s: %s", kBegin, text->c_str());
  return false;
}

// Calls `fn` for every event of a binary log file, from `from` (0: the
// start) to its end, with the event's own position. `fn` returns true to
// stop with *err set, or sets *done to stop without error.
bool walk_events(
    const fs::path &path, unsigned long long from,
    const std::function<bool(const unsigned char *data,
                             unsigned long long at,
                             const bev::Format_description_event &fde,
                             bool *done, std::string *err)> &fn,
    std::string *err) {
  Binlog_file_reader reader(true /* verify checksums */);
  if (reader.open(path.c_str(), from)) {
    *err = "cannot open binary log " + path.string() + ": " +
           reader.get_error_str();
    return true;
  }
  while (true) {
    const unsigned long long at = reader.position();
    unsigned char *data = nullptr;
    unsigned int length = 0;
    if (reader.read_event_data(&data, &length)) {
      if (reader.get_error_type() == Binlog_read_error::READ_EOF) return false;
      *err = "cannot read binary log " + path.string() + ": " +
             reader.get_error_str();
      return true;
    }
    const auto type = static_cast<bev::Log_event_type>(data[EVENT_TYPE_OFFSET]);
    // read_event_data() does not record the format description (its checksum
    // setting decodes the next event): we record it ourselves.
    if (type == bev::FORMAT_DESCRIPTION_EVENT) {
      bev::Format_description_event fde(reinterpret_cast<const char *>(data),
                                        &reader.format_description_event());
      const bool valid = fde.header()->get_is_valid();
      if (valid) reader.set_format_description_event(fde);
      reader.allocator()->deallocate(data);
      if (!valid) {
        *err = "invalid format description event in " + path.string();
        return true;
      }
      continue;
    }
    bool done = false;
    const bool failed =
        fn(data, at, reader.format_description_event(), &done, err);
    reader.allocator()->deallocate(data);
    if (failed) return true;
    if (done) return false;
  }
}

// DDL in the segment on a table with a copy: the replay could not follow it
// (a refresh would read InnoDB at the backup's point, after the DDL).
bool segment_ddl(const fs::path &path, unsigned long long from,
                 const std::set<std::pair<std::string, std::string>> &tables,
                 std::string *found, std::string *err) {
  return walk_events(
      path, from,
      [&](const unsigned char *data, unsigned long long,
          const bev::Format_description_event &fde, bool *done,
          std::string *) {
        if (data[EVENT_TYPE_OFFSET] != bev::QUERY_EVENT) return false;
        bev::Query_event ev(reinterpret_cast<const char *>(data), &fde,
                            bev::QUERY_EVENT);
        if (!ev.header()->get_is_valid()) return false;
        const std::string query(ev.query, ev.q_len);
        if (query == "BEGIN" || query == "COMMIT" || query == "ROLLBACK" ||
            query.compare(0, 9, "SAVEPOINT") == 0 ||
            query.compare(0, 11, "ROLLBACK TO") == 0)
          return false;
        const std::string db =
            ev.db != nullptr ? std::string(ev.db, ev.db_len) : std::string();
        const DdlStatement ddl =
            parse_ddl(query, db, lower_case_table_names != 0);
        std::vector<TableName> named = ddl.refresh;
        for (const auto &r : ddl.renames) {
          named.push_back(r.first);
          named.push_back(r.second);
        }
        for (const TableName &t : ddl.attribute_only) named.push_back(t);
        for (const TableName &t : named) {
          if (tables.count({t.db, t.table}) > 0) {
            *found = t.db + "." + t.table + " (" +
                     query.substr(0, std::min<size_t>(query.size(), 120)) +
                     ")";
            *done = true;
            return false;
          }
        }
        return false;
      },
      err);
}

bool write_manifest(const fs::path &dir, const SegmentManifest &m,
                    std::string *err) {
  const fs::path file = dir / kManifest;
  {
    std::ofstream out(file, std::ios::trunc);
    out << kManifestHeader << "\n";
    out << "start " << m.start.file << " " << m.start.pos << "\n";
    out << "end " << m.end.file << " " << m.end.pos << "\n";
    out << "purged " << (m.purged.empty() ? "-" : m.purged) << "\n";
    for (const auto &f : m.files) out << "file " << f.first << " " << f.second << "\n";
    out.close();
    if (!out) {
      *err = "cannot write " + file.string();
      return true;
    }
  }
  return sync_path(file, err);
}

bool run_end(THD *thd, const std::string &dir_arg, std::string *text,
             std::string *err) {
  if (common_checks(thd, err)) return true;
  fs::path dir;
  if (check_directory(dir_arg, &dir, err)) return true;
  std::unique_lock<std::mutex> op(g_op_mutex, std::try_to_lock);
  if (!op.owns_lock()) {
    *err = "another duckdb_backup_begin or duckdb_backup_end is running";
    return true;
  }
  Pending pending;
  {
    std::lock_guard<std::mutex> g(g_state_mutex);
    if (!g_pending.active) {
      *err = "no backup begun: run duckdb_backup_begin first (a backup begun "
             "before a restart of mysqld cannot be ended)";
      return true;
    }
    if (g_pending.dir != same_dir_key(dir)) {
      *err = "the backup was begun into " + g_pending.dir + ", not '" +
             dir_arg + "'";
      return true;
    }
    pending = g_pending;
  }
  // From here the backup is ended, successfully or not: the hold goes.
  auto forget = []() {
    std::lock_guard<std::mutex> g(g_state_mutex);
    release_hold(&g_pending.hold);
    g_pending = Pending();
  };
  std::error_code ec;
  const fs::path final_dir = dir / kSegment;
  const fs::path tmp_dir = dir / (std::string(kSegment) + ".tmp");
  if (fs::exists(final_dir, ec)) {
    *err = final_dir.string() + " exists already";
    return true;
  }
  // The registry shows a DDL, load or unload once the applier has read it.
  BinlogPos end;
  if (current_binlog_end(&end, err)) return true;
  bool not_running = false;
  if (BinlogReader::instance().wait_applied(end, thd, &not_running, err,
                                            kWaitAppliedMs))
    return true;
  if (not_running) {
    *err = "the binlog applier is not running (duckdb_apply_reader_state)";
    return true;
  }
  if (registry_fingerprint(nullptr) != pending.fingerprint) {
    forget();
    *err = "a table with a DuckDB copy was changed by DDL, loaded, unloaded "
           "or dropped during the backup: take the backup again (XtraBackup "
           "with --lock-ddl=ON, no load or unload meanwhile)";
    return true;
  }
  const std::vector<std::string> index = binlog_files();
  std::vector<std::string> files;
  for (const std::string &f : index)
    if (!(f < pending.start.file) && !(end.file < f)) files.push_back(f);
  if (files.empty() || files.front() != pending.start.file) {
    forget();
    *err = "binary log " + pending.start.file +
           " is not in the binary log index any more";
    return true;
  }
  fs::remove_all(tmp_dir, ec);
  fs::create_directory(tmp_dir, ec);
  if (ec) {
    *err = "cannot create " + tmp_dir.string() + ": " + ec.message();
    return true;
  }
  SegmentManifest manifest;
  manifest.start = pending.start;
  manifest.end = end;
  {
    // Purged GTIDs all come before P's file (held since the begin).
    char *buf = nullptr;
    gtid_state->get_lost_gtids()->to_string(&buf, true);
    for (const char *c = buf; c != nullptr && *c != '\0'; ++c)
      if (*c != '\n') manifest.purged += *c;
    my_free(buf);
  }
  unsigned long long total = 0;
  for (const std::string &f : files) {
    const fs::path src = binlog_full_path(f);
    // The last file may be the active one: we copy it up to the committed
    // end we waited for.
    const unsigned long long bytes =
        f == end.file ? end.pos : fs::file_size(src, ec);
    if (ec || copy_prefix(src, tmp_dir / f, bytes, err)) {
      if (ec) *err = "cannot read the size of " + src.string();
      fs::remove_all(tmp_dir, ec);
      return true;
    }
    std::string ddl;
    const unsigned long long from = f == pending.start.file ? pending.start.pos : 0;
    if (segment_ddl(tmp_dir / f, from, pending.tables, &ddl, err)) {
      fs::remove_all(tmp_dir, ec);
      return true;
    }
    if (!ddl.empty()) {
      fs::remove_all(tmp_dir, ec);
      forget();
      *err = "DDL on a table with a DuckDB copy during the backup: " + ddl +
             ". Take the backup again (XtraBackup with --lock-ddl=ON)";
      return true;
    }
    manifest.files.emplace_back(f, bytes);
    total += bytes;
  }
  if (write_manifest(tmp_dir, manifest, err) || sync_path(tmp_dir, err)) {
    fs::remove_all(tmp_dir, ec);
    return true;
  }
  fs::rename(tmp_dir, final_dir, ec);
  if (ec) {
    *err = "cannot rename " + tmp_dir.string() + ": " + ec.message();
    fs::remove_all(tmp_dir, ec);
    return true;
  }
  if (sync_path(dir, err)) return true;
  forget();
  *text = "binary log segment " + pos_text(pending.start) + " to " +
          pos_text(end) + " (" + std::to_string(files.size()) + " files, " +
          std::to_string(total) + " bytes): " + final_dir.string() +
          ". Restore it with the InnoDB backup: " + kLakeFile + " and " +
          kSegment + " into the lake directory";
  DUCKDB_LOG_INFO("%s: %s", kEnd, text->c_str());
  return false;
}

using Runner = bool (*)(THD *, const std::string &, std::string *,
                        std::string *);

bool udf_init(UDF_INIT *initid, UDF_ARGS *args, char *message,
              const char *name) {
  udf_result_text(initid);
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('<directory>'): one constant argument", name);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  try {
    initid->ptr = reinterpret_cast<char *>(new UdfState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", name);
    return true;
  }
  return false;
}

void udf_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<UdfState *>(initid->ptr);
  initid->ptr = nullptr;
}

char *udf_main(UDF_INIT *initid, UDF_ARGS *args, unsigned long *length,
               unsigned char *is_null, unsigned char *error, const char *name,
               Runner run) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed =
          run(thd, std::string(args->args[0], args->lengths[0]), &st->text,
              &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), name, udf_error_text(err).c_str());
  }
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  *is_null = 0;
  *length = st->text.size();
  return const_cast<char *>(st->text.data());
}

bool begin_init(UDF_INIT *i, UDF_ARGS *a, char *m) {
  return udf_init(i, a, m, kBegin);
}
char *begin_main(UDF_INIT *i, UDF_ARGS *a, char *, unsigned long *l,
                 unsigned char *n, unsigned char *e) {
  return udf_main(i, a, l, n, e, kBegin, run_begin);
}
bool end_init(UDF_INIT *i, UDF_ARGS *a, char *m) {
  return udf_init(i, a, m, kEnd);
}
char *end_main(UDF_INIT *i, UDF_ARGS *a, char *, unsigned long *l,
               unsigned char *n, unsigned char *e) {
  return udf_main(i, a, l, n, e, kEnd, run_end);
}

bool registered_begin = false;
bool registered_end = false;

bool previous_gtids(const fs::path &path, std::string *set, std::string *err) {
  bool found = false;
  if (walk_events(
          path, 0,
          [&](const unsigned char *data, unsigned long long,
              const bev::Format_description_event &fde, bool *done,
              std::string *e) {
            if (data[EVENT_TYPE_OFFSET] != bev::PREVIOUS_GTIDS_LOG_EVENT) {
              // Previous_gtids follows the format description at once.
              *done = true;
              return false;
            }
            Previous_gtids_log_event ev(reinterpret_cast<const char *>(data),
                                        &fde);
            char *str = ev.is_valid() ? ev.get_str(nullptr, nullptr) : nullptr;
            if (str == nullptr) {
              *e = "cannot decode the Previous_gtids event of " + path.string();
              return true;
            }
            *set = str;
            my_free(str);
            found = true;
            *done = true;
            return false;
          },
          err))
    return true;
  if (!found) {
    *err = "no Previous_gtids event at the start of " + path.string();
    return true;
  }
  return false;
}

}  // namespace

const char *const *backup_cut_sql() {
  static const char *const statements[] = {
      "CREATE TABLE IF NOT EXISTS lake.__mysql.backup_cut (id INTEGER, "
      "gtid_set VARCHAR, binlog_file VARCHAR, binlog_pos UBIGINT, "
      "created_at TIMESTAMP)",
      // DWL#14 14b (2026-12-22): the replay of the binary log segment.
      "ALTER TABLE lake.__mysql.backup_cut ADD COLUMN IF NOT EXISTS "
      "state VARCHAR",
      "ALTER TABLE lake.__mysql.backup_cut ADD COLUMN IF NOT EXISTS "
      "stop_file VARCHAR",
      "ALTER TABLE lake.__mysql.backup_cut ADD COLUMN IF NOT EXISTS "
      "stop_pos UBIGINT",
      "ALTER TABLE lake.__mysql.backup_cut ADD COLUMN IF NOT EXISTS "
      "restart_file VARCHAR",
      nullptr};
  return statements;
}

bool read_backup_cut(Lake::Connection &con, bool *found, BackupCut *cut,
                     std::string *err) {
  *found = false;
  std::string count;
  if (con.query_value("SELECT COUNT(*) FROM lake.__mysql.backup_cut", &count,
                      err))
    return true;
  if (count == "0") return false;
  std::string pos;
  std::string stop_pos;
  auto value = [&](const char *column, std::string *v) {
    return con.query_value(std::string("SELECT COALESCE(CAST(") + column +
                               " AS VARCHAR), '') FROM lake.__mysql.backup_cut",
                           v, err);
  };
  if (value("gtid_set", &cut->gtid_set) ||
      value("binlog_file", &cut->position.file) ||
      value("binlog_pos", &pos) || value("state", &cut->state) ||
      value("stop_file", &cut->stop.file) || value("stop_pos", &stop_pos) ||
      value("restart_file", &cut->restart_file))
    return true;
  cut->position.pos = std::strtoull(pos.c_str(), nullptr, 10);
  cut->stop.pos = std::strtoull(stop_pos.c_str(), nullptr, 10);
  if (cut->state.empty()) cut->state = "cut";
  *found = true;
  return false;
}

std::string segment_dir() {
  return (fs::path(Lake::instance().path()) / kSegment).string();
}

bool read_segment_manifest(const std::string &dir, bool *found,
                           SegmentManifest *manifest, std::string *err) {
  *found = false;
  const fs::path file = fs::path(dir) / kManifest;
  std::error_code ec;
  if (!fs::exists(file, ec)) return false;
  std::ifstream in(file);
  std::string line;
  if (!std::getline(in, line) || line != kManifestHeader) {
    *err = file.string() + " is not a binary log segment manifest";
    return true;
  }
  while (std::getline(in, line)) {
    if (line.compare(0, 7, "purged ") == 0) {
      manifest->purged = line.substr(7);
      if (manifest->purged == "-") manifest->purged.clear();
      continue;
    }
    std::istringstream words(line);
    std::string kind, name;
    unsigned long long n = 0;
    if (!(words >> kind >> name >> n)) {
      *err = file.string() + ": unreadable line '" + line + "'";
      return true;
    }
    if (kind == "start")
      manifest->start = BinlogPos{name, n};
    else if (kind == "end")
      manifest->end = BinlogPos{name, n};
    else if (kind == "file")
      manifest->files.emplace_back(name, n);
  }
  if (manifest->files.empty() || manifest->start.empty() ||
      manifest->end.empty() ||
      manifest->files.front().first != manifest->start.file ||
      manifest->files.back().first != manifest->end.file) {
    *err = file.string() + " is incomplete";
    return true;
  }
  for (const auto &f : manifest->files) {
    const fs::path p = fs::path(dir) / f.first;
    if (!fs::exists(p, ec) || fs::file_size(p, ec) != f.second) {
      *err = "binary log segment file " + p.string() +
             " is missing or has not the size of the manifest";
      return true;
    }
  }
  *found = true;
  return false;
}

bool binlog_gtids_before(const std::string &path, std::string *set,
                         std::string *err) {
  std::string previous;
  if (previous_gtids(path, &previous, err)) return true;
  char *buf = nullptr;
  gtid_state->get_lost_gtids()->to_string(&buf, true);
  const std::string purged = buf != nullptr ? buf : "";
  my_free(buf);
  Tsid_map map(nullptr);
  Gtid_set before(&map);
  if (before.add_gtid_text(previous.c_str()) != RETURN_STATUS_OK ||
      before.add_gtid_text(purged.c_str()) != RETURN_STATUS_OK) {
    *err = "cannot read the GTID sets of " + path + " ('" + previous +
           "', purged '" + purged + "')";
    return true;
  }
  char *text = nullptr;
  before.to_string(&text);
  *set = text != nullptr ? text : "";
  my_free(text);
  return false;
}

bool gtids_at_position(const BinlogPos &at, const std::string &last,
                       std::string *set, std::string *err) {
  set->clear();
  if (at.empty()) return false;  // nothing applied yet
  const std::string path = binlog_full_path(at.file);
  std::string before;
  if (binlog_gtids_before(path, &before, err)) return true;
  Tsid_map map(nullptr);
  Gtid_set gtids(&map);
  if (gtids.add_gtid_text(before.c_str()) != RETURN_STATUS_OK) {
    *err = "cannot read the GTID set '" + before + "'";
    return true;
  }
  // The applied position is the end of the last transaction applied: every
  // transaction that starts before it is in the copies.
  if (at.pos > 0 &&
      walk_events(
          path, 0,
          [&](const unsigned char *data, unsigned long long pos,
              const bev::Format_description_event &fde, bool *done,
              std::string *e) {
            if (pos >= at.pos) {
              *done = true;
              return false;
            }
            const auto type = data[EVENT_TYPE_OFFSET];
            if (type != bev::GTID_LOG_EVENT &&
                type != bev::GTID_TAGGED_LOG_EVENT)
              return false;
            bev::Gtid_event ev(reinterpret_cast<const char *>(data), &fde);
            if (!ev.header()->get_is_valid()) {
              *e = "invalid GTID event in " + at.file;
              return true;
            }
            const rpl_sidno sidno = map.add_tsid(ev.get_tsid());
            if (sidno <= 0 || gtids.ensure_sidno(sidno) != RETURN_STATUS_OK) {
              *e = "out of memory reading GTIDs";
              return true;
            }
            gtids._add_gtid(sidno, ev.get_gno());
            return false;
          },
          err))
    return true;
  if (!last.empty()) {
    Gtid_set one(&map);
    if (one.add_gtid_text(last.c_str()) != RETURN_STATUS_OK) {
      *err = "cannot read the GTID '" + last + "'";
      return true;
    }
    if (!one.is_subset(&gtids)) {
      *err = "the last transaction applied, " + last +
             ", is not before the applied position " + at.file + ":" +
             std::to_string(at.pos) +
             " in this server's binary log (not the binary log the copies "
             "follow)";
      return true;
    }
  }
  char *text = nullptr;
  gtids.to_string(&text);
  std::string s = text != nullptr ? text : "";
  my_free(text);
  s.erase(std::remove(s.begin(), s.end(), '\n'), s.end());
  *set = s;
  return false;
}

bool match_segment(const std::string &dir, const SegmentManifest &manifest,
                   const std::string &x, const BinlogPos &from, bool *matched,
                   BinlogPos *stop, std::string *why, std::string *err) {
  *matched = false;
  Tsid_map map(nullptr);
  Gtid_set want(&map);
  Gtid_set seen(&map);
  if (want.add_gtid_text(x.c_str()) != RETURN_STATUS_OK) {
    *err = "cannot read the GTID set '" + x + "'";
    return true;
  }
  const fs::path base(dir);
  std::string first_previous;
  if (previous_gtids(base / manifest.files.front().first, &first_previous,
                     err))
    return true;
  if (seen.add_gtid_text(first_previous.c_str()) != RETURN_STATUS_OK ||
      seen.add_gtid_text(manifest.purged.c_str()) != RETURN_STATUS_OK) {
    *err = "cannot read the GTID sets '" + first_previous + "' and '" +
           manifest.purged + "'";
    return true;
  }
  if (!seen.is_subset(&want)) {
    *why = "the segment starts after that set";
    return false;
  }
  bool stopped = false;
  for (const auto &f : manifest.files) {
    if (walk_events(
            base / f.first, 0,
            [&](const unsigned char *data, unsigned long long at,
                const bev::Format_description_event &fde, bool *done,
                std::string *e) {
              const auto type = data[EVENT_TYPE_OFFSET];
              if (type != bev::GTID_LOG_EVENT &&
                  type != bev::GTID_TAGGED_LOG_EVENT)
                return false;
              bev::Gtid_event ev(reinterpret_cast<const char *>(data), &fde);
              if (!ev.header()->get_is_valid()) {
                *e = "invalid GTID event in " + f.first;
                return true;
              }
              const rpl_sidno sidno = map.add_tsid(ev.get_tsid());
              if (sidno <= 0 || want.ensure_sidno(sidno) != RETURN_STATUS_OK ||
                  seen.ensure_sidno(sidno) != RETURN_STATUS_OK) {
                *e = "out of memory reading GTIDs";
                return true;
              }
              if (!want.contains_gtid(sidno, ev.get_gno())) {
                *stop = BinlogPos{f.first, at};
                stopped = true;
                *done = true;
                return false;
              }
              seen._add_gtid(sidno, ev.get_gno());
              return false;
            },
            err))
      return true;
    if (stopped) break;
  }
  if (!stopped) *stop = manifest.end;
  if (*stop < from) {
    *why = "the copy is after that set (it holds transactions that set does "
           "not)";
    return false;
  }
  if (!seen.equals(&want)) {
    *why = stopped ? "the set is not a prefix of the segment"
                   : "the segment ends before that set";
    return false;
  }
  *matched = true;
  return false;
}

std::string backup_state() {
  std::lock_guard<std::mutex> g(g_state_mutex);
  if (!g_pending.active) return "";
  return "begun " + g_pending.since + " into " + g_pending.dir +
         ", binary logs held from " + g_pending.start.file;
}

bool register_backup_functions(SERVICE_TYPE(registry) * reg) {
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kBegin, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(begin_main), begin_init,
                        udf_deinit))
    return true;
  registered_begin = true;
  if (udf->udf_register(kEnd, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(end_main), end_init,
                        udf_deinit))
    return true;
  registered_end = true;
  return false;
}

void unregister_backup_functions(SERVICE_TYPE(registry) * reg) {
  {
    // A backup begun and not ended cannot be ended after the plugin stops.
    std::lock_guard<std::mutex> g(g_state_mutex);
    release_hold(&g_pending.hold);
    g_pending = Pending();
  }
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  int was_present = 0;
  if (registered_begin && udf.is_valid())
    udf->udf_unregister(kBegin, &was_present);
  if (registered_end && udf.is_valid()) udf->udf_unregister(kEnd, &was_present);
  registered_begin = false;
  registered_end = false;
}

}  // namespace duckdb_se
