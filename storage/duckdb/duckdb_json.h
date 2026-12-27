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

#ifndef STORAGE_DUCKDB_DUCKDB_JSON_H_
#define STORAGE_DUCKDB_DUCKDB_JSON_H_

#include <string>

class THD;

namespace duckdb_se {

/**
  The applier thread's internal THD (create_internal_thd() in the reader
  thread): Json_wrapper::to_string reads current_thd (max_allowed_packet),
  and the reader thread has no session of its own. nullptr when it stops.
*/
void set_json_thd(THD *thd);

/** Gives the row decoder the server's binary JSON -> text conversion
    (plugin init). */
void install_json_decoder();

/**
  JSON text as MySQL stores and prints it (parsed, stored in the binary
  format, printed as Field_json::val_str does): the text the copy holds
  for a JSON value (DWL#14 14g-2, imported values). Needs a server session
  on the thread (current_thd, or the applier's). true with *err when the
  text is not valid JSON.
*/
bool json_text_to_mysql_text(const std::string &in, std::string *out,
                             std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_JSON_H_
