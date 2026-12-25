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

// JSON columns in the binary log (2026-11-23): MySQL writes the binary JSON
// format; the copy stores the text MySQL prints for the value. We use the
// server's own code, as Field_json::val_str does (parse_binary, then
// Json_wrapper::to_string with quoting), so the applier writes exactly the
// text the load wrote. Kept apart from the row decoder, which the unit tests
// link without the server.

#include "storage/duckdb/duckdb_json.h"

#include <string>

#include "sql-common/json_binary.h"
#include "sql/current_thd.h"
#include "sql/sql_class.h"
#include "sql-common/json_dom.h"
#include "sql_string.h"
#include "storage/duckdb/duckdb_row_decoder.h"

namespace duckdb_se {

namespace {

// Used only by the reader thread (set by it at start and stop).
THD *g_json_thd = nullptr;

bool json_binary_to_text(const char *data, size_t len, std::string *text,
                         std::string *err) {
  // Json_wrapper::to_string needs current_thd. After an internal session
  // (refresh after DDL) detaches, the thread may have none: ours again.
  if (current_thd == nullptr && g_json_thd != nullptr)
    g_json_thd->store_globals();
  if (current_thd == nullptr) {
    *err = "no server session to print the JSON value";
    return true;
  }
  const json_binary::Value v = json_binary::parse_binary(data, len);
  if (v.type() == json_binary::Value::ERROR) {
    *err = "invalid binary JSON value";
    return true;
  }
  Json_wrapper wr(v);
  String buf;
  // The applier has no session: the depth error is recorded here instead
  // of raised (JsonDepthErrorHandler needs a THD).
  bool too_deep = false;
  if (wr.to_string(&buf, true, "duckdb", [&too_deep] { too_deep = true; }) ||
      too_deep) {
    *err = "JSON value cannot be printed (nested too deep)";
    return true;
  }
  text->assign(buf.ptr(), buf.length());
  return false;
}

// Errors of json_binary::serialize recorded, not raised (no my_error from
// the plugin's own conversions).
class RecordErrors : public JsonSerializationErrorHandler {
 public:
  explicit RecordErrors(std::string *what) : m_what(what) {}
  void KeyTooBig() const override { *m_what = "a key is too long"; }
  void ValueTooBig() const override { *m_what = "the value is too large"; }
  void TooDeep() const override { *m_what = "nested too deep"; }
  void InvalidJson() const override { *m_what = "invalid JSON"; }
  void InternalError(const char *message) const override {
    *m_what = message != nullptr ? message : "internal error";
  }
  bool CheckStack() const override { return false; }

 private:
  std::string *m_what;
};

}  // namespace

bool json_text_to_mysql_text(const std::string &in, std::string *out,
                             std::string *err) {
  if (current_thd == nullptr && g_json_thd != nullptr)
    g_json_thd->store_globals();
  if (current_thd == nullptr) {
    *err = "no server session to print the JSON value";
    return true;
  }
  std::string parse_err;
  bool too_deep = false;
  Json_dom_ptr dom = Json_dom::parse(
      in.data(), in.size(),
      [&parse_err](const char *msg, size_t offset) {
        parse_err = std::string(msg != nullptr ? msg : "invalid JSON") +
                    " at offset " + std::to_string(offset);
      },
      [&too_deep] { too_deep = true; });
  if (dom == nullptr || too_deep) {
    *err = too_deep ? "nested too deep"
                    : (parse_err.empty() ? "invalid JSON" : parse_err);
    return true;
  }
  // Through the binary format, as a value stored by InnoDB: the text is the
  // one the copy holds for loaded and applied rows.
  String bin;
  std::string what;
  if (json_binary::serialize(dom.get(), RecordErrors(&what), &bin)) {
    *err = what.empty() ? "cannot store the JSON value" : what;
    return true;
  }
  return json_binary_to_text(bin.ptr(), bin.length(), out, err);
}

void install_json_decoder() { set_json_to_text(json_binary_to_text); }

void set_json_thd(THD *thd) { g_json_thd = thd; }

}  // namespace duckdb_se
