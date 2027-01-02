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

#ifndef STORAGE_DUCKDB_DUCKDB_HISTORY_VIEW_H_
#define STORAGE_DUCKDB_DUCKDB_HISTORY_VIEW_H_

/*
  History views (DWL#17 17d): a separate name for the full history of a
  table, as a view whose WHERE calls the marker function:

    CREATE VIEW shop.orders_history AS SELECT * FROM shop.orders
      WHERE duckdb_history() = 1 WITH CHECK OPTION;

  The offload translator gives the view's one table instance its archived
  rows (the other instances keep the session's scope) and drops the
  condition. In a query the marker names its table: duckdb_history(t.col). MySQL never runs it successfully: run by MySQL (the query
  was not offloaded, a write through the view) the function fails, and
  without the plugin the view fails to resolve. So a history view never
  answers with live rows only.

  duckdb_history_view('db.table', 'view'): creates (or replaces) such a
  view with the caller's account, so the caller is its definer; the
  history is readable through it only while the definer has
  DUCKDB_HISTORY_READER.
*/

#include <cstddef>

#include "mysql/components/services/registry.h"

class Item;

namespace duckdb_se {

/** The marker function's name. */
extern const char kHistoryMarker[];

/** Whether item is a call of the marker function. */
bool is_history_marker(const Item *item);

/** Whether item is a call of duckdb_archived_at(), a history view's
    archived_at column (DWL#17 17d-3). */
bool is_archived_at_call(const Item *item);

/** How many times a text (a view's definition, a statement) calls the
    marker: "duckdb_history(" in any letter case. */
size_t count_history_markers(const char *text, size_t length);

bool register_history_view_functions(SERVICE_TYPE(registry) * reg);
void unregister_history_view_functions(SERVICE_TYPE(registry) * reg);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_HISTORY_VIEW_H_
