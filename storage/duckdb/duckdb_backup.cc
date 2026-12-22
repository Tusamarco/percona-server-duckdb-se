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

#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>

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
#include "sql/mysqld.h"         // is_secure_file_path, opt_bin_log
#include "sql/rpl_gtid.h"       // Gtid_set, gtid_state
#include "sql/sql_class.h"
#include "storage/duckdb/duckdb_applier.h"  // read_applied_position
#include "storage/duckdb/duckdb_binlog_reader.h"
#include "storage/duckdb/duckdb_load.h"  // gtid_executed_set
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_types.h"  // quote_literal

namespace duckdb_se {

namespace {

namespace fs = std::filesystem;

constexpr const char *kName = "duckdb_backup_begin";
constexpr const char *kLakeFile = "repository.duckdb";
/** How long we wait for the applier to apply what is committed. */
constexpr unsigned long long kWaitAppliedMs = 60000;

struct BackupState {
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

// The file reaches the disk before we report the backup as taken.
bool sync_file(const fs::path &file, std::string *err) {
  const File fd = my_open(file.c_str(), O_RDONLY, MYF(0));
  if (fd < 0) {
    *err = "cannot open " + file.string() + " to sync it";
    return true;
  }
  const bool failed = my_sync(fd, MYF(0)) != 0;
  my_close(fd, MYF(0));
  if (failed) *err = "cannot sync " + file.string();
  return failed;
}

const char *kNotQuiesced =
    "transactions were committed meanwhile: duckdb_backup_begin needs a "
    "server where nothing commits (STOP REPLICA SQL_THREAD on a replica, or "
    "the writes stopped on a source)";

// Under the apply mutex: nothing writes the lake while we record the cut,
// checkpoint and copy the file. Offloaded queries go on reading.
bool cut_and_copy(THD *thd, const std::string &gtids, const BinlogPos &end,
                  const fs::path &target, std::string *text,
                  std::string *err) {
  std::lock_guard<std::mutex> guard(Lake::instance().apply_mutex());
  BinlogPos end_now;
  if (current_binlog_end(&end_now, err)) return true;
  if (gtid_executed_set() != gtids || end < end_now) {
    *err = kNotQuiesced;
    return true;
  }
  auto con = Lake::instance().connect(thd, err);
  if (!con) return true;
  BinlogPos applied;
  std::string applied_gtid;
  if (read_applied_position(*con, &applied, &applied_gtid, err)) return true;
  if (con->run("BEGIN TRANSACTION", err)) return true;
  if (con->run("DELETE FROM lake.__mysql.backup_cut", err) ||
      con->run("INSERT INTO lake.__mysql.backup_cut VALUES (1, " +
                   quote_literal(gtids) + ", " +
                   quote_literal(applied.file) + ", " +
                   std::to_string(applied.pos) + ", now())",
               err) ||
      con->run("COMMIT", err)) {
    std::string ignored;
    con->run("ROLLBACK", &ignored);
    return true;
  }
  // The WAL is written into the file; nothing writes the lake until we
  // release the apply mutex, so the file does not change while we copy it.
  if (con->run("CHECKPOINT lake", err)) return true;
  const fs::path lake = fs::path(Lake::instance().path());
  std::error_code ec;
  const fs::path wal = lake / (std::string(kLakeFile) + ".wal");
  if (fs::exists(wal, ec) && fs::file_size(wal, ec) > 0) {
    *err = "the DuckDB WAL is not empty after the checkpoint: try again";
    return true;
  }
  const fs::path tmp = target.string() + ".tmp";
  fs::remove(tmp, ec);
  if (!fs::copy_file(lake / kLakeFile, tmp, ec) || ec) {
    *err = "cannot copy " + (lake / kLakeFile).string() + " to " +
           tmp.string() + ": " + ec.message();
    fs::remove(tmp, ec);
    return true;
  }
  if (sync_file(tmp, err)) {
    fs::remove(tmp, ec);
    return true;
  }
  fs::rename(tmp, target, ec);
  if (ec) {
    *err = "cannot rename " + tmp.string() + ": " + ec.message();
    fs::remove(tmp, ec);
    return true;
  }
  // A commit during the copy would make the InnoDB backup later than the
  // copy: we refuse now rather than at restore.
  if (gtid_executed_set() != gtids) {
    fs::remove(target, ec);
    *err = kNotQuiesced;
    return true;
  }
  const auto bytes = fs::file_size(target, ec);
  *text = "backup cut at " + applied.file + ":" + std::to_string(applied.pos) +
          ", GTID set '" + gtids + "': " + target.string() + " (" +
          std::to_string(ec ? 0 : bytes) +
          " bytes). Take the InnoDB backup now, with no writes, and restore "
          "this file as " +
          kLakeFile + " in the lake directory";
  return false;
}

bool run_backup(THD *thd, const std::string &dir_arg, std::string *text,
                std::string *err) {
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
  const fs::path dir(dir_arg);
  std::error_code ec;
  if (!dir.is_absolute() || !fs::is_directory(dir, ec)) {
    *err = "'" + dir_arg + "' is not an existing directory (absolute path)";
    return true;
  }
  if (!is_secure_file_path(dir.c_str())) {
    *err = opt_secure_file_priv == nullptr
               ? std::string("secure_file_priv is NULL: the server writes no "
                             "files; set it to the backup directory or a "
                             "parent of it")
               : "'" + dir_arg + "' is outside secure_file_priv (" +
                     opt_secure_file_priv + ")";
    return true;
  }
  const fs::path target = dir / kLakeFile;
  if (fs::exists(target, ec)) {
    *err = target.string() + " exists already";
    return true;
  }
  // Everything committed must be in the copy before the cut.
  BinlogPos end;
  if (current_binlog_end(&end, err)) return true;
  const std::string gtids = gtid_executed_set();
  bool not_running = false;
  if (BinlogReader::instance().wait_applied(end, thd, &not_running, err,
                                            kWaitAppliedMs))
    return true;
  if (not_running) {
    *err = "the binlog applier is not running (duckdb_apply_reader_state)";
    return true;
  }
  if (cut_and_copy(thd, gtids, end, target, text, err)) return true;
  DUCKDB_LOG_INFO("%s: %s", kName, text->c_str());
  return false;
}

bool backup_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s('<directory>'): one constant argument", kName);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  try {
    initid->ptr = reinterpret_cast<char *>(new BackupState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", kName);
    return true;
  }
  return false;
}

void backup_deinit(UDF_INIT *initid) {
  delete reinterpret_cast<BackupState *>(initid->ptr);
  initid->ptr = nullptr;
}

char *backup_main(UDF_INIT *initid, UDF_ARGS *args, char * /*result*/,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  auto *st = reinterpret_cast<BackupState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    try {
      st->failed = run_backup(
          thd, std::string(args->args[0], args->lengths[0]), &st->text, &err);
    } catch (const std::exception &e) {
      st->failed = true;
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      st->failed = true;
      err = "internal error";
    }
    if (st->failed && !thd->is_error())
      my_error(ER_UDF_ERROR, MYF(0), kName, err.c_str());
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

bool registered = false;

}  // namespace

const char *backup_cut_create_sql() {
  return "CREATE TABLE IF NOT EXISTS lake.__mysql.backup_cut ("
         "id INTEGER, gtid_set VARCHAR, binlog_file VARCHAR, "
         "binlog_pos UBIGINT, created_at TIMESTAMP)";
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
  if (con.query_value("SELECT gtid_set FROM lake.__mysql.backup_cut",
                      &cut->gtid_set, err) ||
      con.query_value("SELECT binlog_file FROM lake.__mysql.backup_cut",
                      &cut->position.file, err) ||
      con.query_value("SELECT binlog_pos FROM lake.__mysql.backup_cut", &pos,
                      err))
    return true;
  cut->position.pos = std::strtoull(pos.c_str(), nullptr, 10);
  *found = true;
  return false;
}

bool binlog_previous_gtids(const std::string &path, std::string *set,
                           std::string *err) {
  Binlog_file_reader reader(true /* verify checksums */);
  if (reader.open(path.c_str())) {
    *err = "cannot open binary log " + path + ": " + reader.get_error_str();
    return true;
  }
  // Every binary log starts with its format description, then the
  // Previous_gtids event. read_event_data() does not record the format
  // description (its checksum setting decodes the next event), so we record
  // it ourselves, as BinlogReader::read_file() does.
  for (int i = 0; i < 4; ++i) {
    unsigned char *data = nullptr;
    unsigned int length = 0;
    if (reader.read_event_data(&data, &length)) break;
    const auto type =
        static_cast<mysql::binlog::event::Log_event_type>(data[EVENT_TYPE_OFFSET]);
    if (type == mysql::binlog::event::FORMAT_DESCRIPTION_EVENT) {
      mysql::binlog::event::Format_description_event fde(
          reinterpret_cast<const char *>(data),
          &reader.format_description_event());
      const bool valid = fde.header()->get_is_valid();
      if (valid) reader.set_format_description_event(fde);
      reader.allocator()->deallocate(data);
      if (!valid) {
        *err = "invalid format description event in " + path;
        return true;
      }
      continue;
    }
    if (type == mysql::binlog::event::PREVIOUS_GTIDS_LOG_EVENT) {
      Previous_gtids_log_event ev(reinterpret_cast<const char *>(data),
                                  &reader.format_description_event());
      char *str = ev.is_valid() ? ev.get_str(nullptr, nullptr) : nullptr;
      reader.allocator()->deallocate(data);
      if (str == nullptr) {
        *err = "cannot decode the Previous_gtids event of " + path;
        return true;
      }
      *set = str;
      my_free(str);
      return false;
    }
    reader.allocator()->deallocate(data);
  }
  *err = "no Previous_gtids event at the start of " + path;
  return true;
}

bool binlog_starts_at(const std::string &path, const std::string &gtid_set,
                      bool *match, std::string *err) {
  *match = false;
  std::string previous;
  if (binlog_previous_gtids(path, &previous, err)) return true;
  // Purged GTIDs were all executed before the oldest file still in the index,
  // so before this one too. A server started with no binary log at all (a
  // restore without them) writes an empty Previous_gtids event and counts
  // what it holds as purged.
  char *buf = nullptr;
  gtid_state->get_lost_gtids()->to_string(&buf, true);
  const std::string purged = buf != nullptr ? buf : "";
  my_free(buf);
  Tsid_map map(nullptr);
  Gtid_set before(&map);
  Gtid_set want(&map);
  if (before.add_gtid_text(previous.c_str()) != RETURN_STATUS_OK ||
      before.add_gtid_text(purged.c_str()) != RETURN_STATUS_OK ||
      want.add_gtid_text(gtid_set.c_str()) != RETURN_STATUS_OK) {
    *err = "cannot compare the GTID sets of " + path + " ('" + previous +
           "', purged '" + purged + "') with '" + gtid_set + "'";
    return true;
  }
  *match = before.equals(&want);
  return false;
}

bool register_backup_functions(SERVICE_TYPE(registry) * reg) {
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  if (udf->udf_register(kName, STRING_RESULT,
                        reinterpret_cast<Udf_func_any>(backup_main),
                        backup_init, backup_deinit))
    return true;
  registered = true;
  return false;
}

void unregister_backup_functions(SERVICE_TYPE(registry) * reg) {
  if (!registered) return;
  my_service<SERVICE_TYPE(udf_registration)> udf("udf_registration", reg);
  int was_present = 0;
  if (udf.is_valid()) udf->udf_unregister(kName, &was_present);
  registered = false;
}

}  // namespace duckdb_se
