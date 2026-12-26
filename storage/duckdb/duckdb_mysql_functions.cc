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

#include "storage/duckdb/duckdb_mysql_functions.h"

#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "my_sys.h"  // get_charset, get_charset_by_csname
#include "my_time.h"  // calc_daynr, check_date, MYSQL_TIME flags
#include "mysql/strings/m_ctype.h"
#include "mysql/strings/my_strtoll10.h"
#include "sql/sql_locale.h"  // my_locale_en_US
#include "sql/strfunc.h"     // check_word
#include "sql/tztime.h"      // Time_zone
#include "storage/duckdb/duckdb_collation.h"  // collation_weight_utf8

namespace duckdb_se {

namespace {

// ---- Warning registry (DWL#9 item 3) ------------------------------------
// The warnings MySQL would raise while computing a value (a date out of
// range, a string that does not parse), recorded by the functions below
// under the DuckDB connection that runs the statement, and handed to the
// statement's session when it ends (duckdb_offload.cc). One map under a
// mutex: the functions run in DuckDB's worker threads.
struct ConnectionWarnings {
  std::vector<OffloadWarning> kept;  // at most kMaxKeptWarnings
  uint64_t total = 0;
};
std::mutex g_warnings_mutex;
std::map<idx_t, ConnectionWarnings> g_warnings;

void record_warning(idx_t connection, unsigned code, std::string text) {
  std::lock_guard<std::mutex> lock(g_warnings_mutex);
  ConnectionWarnings &w = g_warnings[connection];
  w.total++;
  if (w.kept.size() < kMaxKeptWarnings)
    w.kept.push_back(OffloadWarning{code, std::move(text)});
}

// Bind: the connection that runs the statement, kept for the rows.
void bind_connection(duckdb_bind_info info) {
  duckdb_client_context context = nullptr;
  duckdb_scalar_function_get_client_context(info, &context);
  auto *id = new (std::nothrow) idx_t(
      context != nullptr ? duckdb_client_context_get_connection_id(context)
                         : 0);
  if (context != nullptr) duckdb_destroy_client_context(&context);
  if (id == nullptr) {
    duckdb_scalar_function_bind_set_error(info, "out of memory");
    return;
  }
  duckdb_scalar_function_set_bind_data(
      info, id, [](void *p) { delete static_cast<idx_t *>(p); });
  // DuckDB copies expressions (filters pushed down, plans reused): without
  // a copy callback the copy has no bind data.
  duckdb_scalar_function_set_bind_data_copy(info, [](void *p) -> void * {
    return new (std::nothrow) idx_t(*static_cast<idx_t *>(p));
  });
}

// mysql_warning(code INTEGER, message VARCHAR) -> BOOLEAN: NULL for each
// row, and the warning recorded once for each row it is called for (the
// generator calls it only for the rows where MySQL raises the warning:
// the THEN branch of a CASE). Volatile: never folded to a constant.
void mysql_warning(duckdb_function_info info, duckdb_data_chunk input,
                   duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  const auto *bound =
      static_cast<idx_t *>(duckdb_scalar_function_get_bind_data(info));
  if (bound == nullptr) {
    duckdb_scalar_function_set_error(info, "mysql_warning: no connection");
    return;
  }
  const idx_t connection = *bound;
  duckdb_vector codes = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector texts = duckdb_data_chunk_get_vector(input, 1);
  auto *code = static_cast<int32_t *>(duckdb_vector_get_data(codes));
  auto *text = static_cast<duckdb_string_t *>(duckdb_vector_get_data(texts));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_valid = duckdb_vector_get_validity(output);
  try {
    for (idx_t r = 0; r < rows; r++) {
      duckdb_validity_set_row_invalid(out_valid, r);
      const char *t = duckdb_string_t_data(&text[r]);
      record_warning(connection, static_cast<unsigned>(code[r]),
                     std::string(t, duckdb_string_t_length(text[r])));
    }
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_warning: out of memory");
  }
}

// The copy's text is UTF-8: these character sets have the same bytes
// (utf8mb3 values are a subset of UTF-8, ascii of both).
bool utf8_bytes(const CHARSET_INFO *cs) {
  return strcmp(cs->csname, "utf8mb4") == 0 ||
         strcmp(cs->csname, "utf8mb3") == 0 ||
         strcmp(cs->csname, "ascii") == 0;
}

bool valid(uint64_t *validity, idx_t row) {
  return validity == nullptr || duckdb_validity_row_is_valid(validity, row);
}

// mysql_like(s, pattern, escape, collation): MySQL's LIKE
// (Item_func_like::val_int()).
void like_rows(duckdb_function_info info, duckdb_data_chunk input,
               duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vp = duckdb_data_chunk_get_vector(input, 1);
  duckdb_vector ve = duckdb_data_chunk_get_vector(input, 2);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 3);
  auto *s = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vs));
  auto *p = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vp));
  auto *e = static_cast<int32_t *>(duckdb_vector_get_data(ve));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *p_ok = duckdb_vector_get_validity(vp);
  uint64_t *e_ok = duckdb_vector_get_validity(ve);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  auto *out = static_cast<bool *>(duckdb_vector_get_data(output));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);

  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  const CHARSET_INFO *utf8 = nullptr;
  std::string native;  // the value in the collation's character set
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(s_ok, i) || !valid(p_ok, i) || !valid(e_ok, i) ||
        !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      out[i] = false;
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_like: unknown collation");
        return;
      }
    }
    const char *str = duckdb_string_t_data(&s[i]);
    size_t len = duckdb_string_t_length(s[i]);
    if (!utf8_bytes(cs)) {
      if (utf8 == nullptr)
        utf8 = get_charset_by_csname("utf8mb4", MY_CS_PRIMARY, MYF(0));
      if (utf8 == nullptr) {
        duckdb_scalar_function_set_error(info, "mysql_like: no utf8mb4");
        return;
      }
      native.resize(len * cs->mbmaxlen + 1);
      uint errors = 0;
      len = my_convert(native.data(), native.size(), cs, str, len, utf8,
                       &errors);
      if (errors != 0) {
        duckdb_scalar_function_set_error(
            info, "mysql_like: a value has no conversion to the collation's "
                  "character set");
        return;
      }
      str = native.data();
    }
    const char *pat = duckdb_string_t_data(&p[i]);
    const size_t plen = duckdb_string_t_length(p[i]);
    const int escape = e[i];
    // As Item_func_like::val_int(): a wildcard that is the escape character
    // is not a wildcard.
    const int w_one = escape == '_' ? -1 : '_';
    const int w_many = escape == '%' ? -1 : '%';
    out[i] = cs->coll->wildcmp(cs, str, str + len, pat, pat + plen, escape,
                               w_one, w_many) == 0;
  }
}

// mysql_weight(s, collation): MySQL's weight of s under the collation, the
// bytes the copy stores in its weight columns (collation_weight_utf8(), as
// the loads compute them), so a weighted expression compares, groups and
// orders exactly like a weighted column.
void weight_rows(duckdb_function_info info, duckdb_data_chunk input,
                 duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 1);
  auto *s = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vs));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);

  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  std::string value, weight;
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(s_ok, i) || !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_weight: unknown collation");
        return;
      }
    }
    value.assign(duckdb_string_t_data(&s[i]), duckdb_string_t_length(s[i]));
    if (collation_weight_utf8(cs, value, &weight)) {
      duckdb_scalar_function_set_error(
          info, "mysql_weight: a value has no conversion to the collation's "
                "character set");
      return;
    }
    duckdb_vector_assign_string_element_len(output, i, weight.data(),
                                            weight.size());
  }
}

// The zones handed to mysql_local_time(), by id (time_zone_id()).
std::mutex g_zones_mutex;
std::vector<const Time_zone *> g_zones;

const Time_zone *zone_by_id(uint64_t id) {
  std::lock_guard<std::mutex> lock(g_zones_mutex);
  return id < g_zones.size() ? g_zones[id] : nullptr;
}

// mysql_local_time(ts, zone): MySQL's conversion of a UTC TIMESTAMP to the
// zone's local time (Time_zone::gmt_sec_to_TIME(), as Field_timestamp does
// for the session), microseconds kept (DWL#9 item 4).
void local_time_rows(duckdb_function_info info, duckdb_data_chunk input,
                     duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vt = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vz = duckdb_data_chunk_get_vector(input, 1);
  auto *t = static_cast<int64_t *>(duckdb_vector_get_data(vt));
  auto *z = static_cast<uint64_t *>(duckdb_vector_get_data(vz));
  uint64_t *t_ok = duckdb_vector_get_validity(vt);
  uint64_t *z_ok = duckdb_vector_get_validity(vz);
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);
  auto *out = static_cast<int64_t *>(duckdb_vector_get_data(output));
  static const long epoch_day = calc_daynr(1970, 1, 1);
  uint64_t zone_id = ~0ULL;
  const Time_zone *tz = nullptr;
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(t_ok, i) || !valid(z_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      continue;
    }
    if (z[i] != zone_id) {
      zone_id = z[i];
      tz = zone_by_id(zone_id);
      if (tz == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_local_time: unknown zone");
        return;
      }
    }
    // Seconds rounded down, so a value before 1970 keeps a positive
    // fraction.
    int64_t secs = t[i] / 1000000;
    int64_t frac = t[i] % 1000000;
    if (frac < 0) {
      secs -= 1;
      frac += 1000000;
    }
    MYSQL_TIME lt;
    tz->gmt_sec_to_TIME(&lt, static_cast<my_time_t>(secs));
    const int64_t day = calc_daynr(lt.year, lt.month, lt.day) - epoch_day;
    out[i] = ((day * 24 + lt.hour) * 60 + lt.minute) * 60 * 1000000LL +
             static_cast<int64_t>(lt.second) * 1000000LL + frac;
  }
}

// No exception may leave a DuckDB C function.
void mysql_local_time(duckdb_function_info info, duckdb_data_chunk input,
                      duckdb_vector output) {
  try {
    local_time_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_local_time: out of memory");
  }
}

void mysql_like(duckdb_function_info info, duckdb_data_chunk input,
                duckdb_vector output) {
  try {
    like_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_like: out of memory");
  }
}

void mysql_weight(duckdb_function_info info, duckdb_data_chunk input,
                  duckdb_vector output) {
  try {
    weight_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_weight: out of memory");
  }
}

// A value of the copy (UTF-8) in the collation's character set: the bytes
// as they are for utf8mb4 / utf8mb3 / ascii, converted otherwise (into
// *buf). true when a character has no conversion.
bool native_text(const CHARSET_INFO *cs, const char *s, size_t len,
                 std::string *buf, const char **out, size_t *out_len) {
  if (utf8_bytes(cs)) {
    *out = s;
    *out_len = len;
    return false;
  }
  static const CHARSET_INFO *utf8 =
      get_charset_by_csname("utf8mb4", MY_CS_PRIMARY, MYF(0));
  if (utf8 == nullptr) return true;
  buf->resize(len * cs->mbmaxlen + 1);
  uint errors = 0;
  *out_len = my_convert(buf->data(), buf->size(), cs, s, len, utf8, &errors);
  *out = buf->data();
  return errors != 0;
}

// mysql_charset_length(s, collation): the length in bytes of s (UTF-8)
// in the collation's character set, NULL when a character has no
// conversion there (DWL#14 14g-2: a history import refuses such values,
// as a strict INSERT would). utf8mb3 has no 4-byte characters.
void charset_length_rows(duckdb_function_info info, duckdb_data_chunk input,
                         duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 1);
  auto *s = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vs));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  auto *out = static_cast<int64_t *>(duckdb_vector_get_data(output));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);
  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  std::string buf;
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(s_ok, i) || !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(
            info, "mysql_charset_length: unknown collation");
        return;
      }
    }
    const char *p = duckdb_string_t_data(&s[i]);
    const size_t len = duckdb_string_t_length(s[i]);
    if (strcmp(cs->csname, "utf8mb4") == 0) {
      out[i] = static_cast<int64_t>(len);
      continue;
    }
    if (strcmp(cs->csname, "utf8mb3") == 0) {
      bool four = false;
      for (size_t k = 0; k < len && !four; k++)
        four = static_cast<unsigned char>(p[k]) >= 0xF0;
      if (four)
        duckdb_validity_set_row_invalid(out_ok, i);
      else
        out[i] = static_cast<int64_t>(len);
      continue;
    }
    static const CHARSET_INFO *utf8 =
        get_charset_by_csname("utf8mb4", MY_CS_PRIMARY, MYF(0));
    if (utf8 == nullptr) {
      duckdb_scalar_function_set_error(info, "mysql_charset_length: no utf8mb4");
      return;
    }
    buf.resize(len * cs->mbmaxlen + 1);
    uint errors = 0;
    const size_t n =
        my_convert(buf.data(), buf.size(), cs, p, len, utf8, &errors);
    if (errors != 0)
      duckdb_validity_set_row_invalid(out_ok, i);
    else
      out[i] = static_cast<int64_t>(n);
  }
}

void mysql_charset_length(duckdb_function_info info, duckdb_data_chunk input,
                          duckdb_vector output) {
  try {
    charset_length_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info,
                                     "mysql_charset_length: out of memory");
  }
}

// mysql_locate(haystack, needle, start, collation): MySQL's LOCATE /
// INSTR / POSITION (Item_func_locate::val_int()): the character position
// of the needle in the haystack under the collation (its strstr), from the
// start position (1 when the function has no third argument), 0 when not
// found or when start is out of range.
void locate_rows(duckdb_function_info info, duckdb_data_chunk input,
                 duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vh = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vn = duckdb_data_chunk_get_vector(input, 1);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 2);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 3);
  auto *h = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vh));
  auto *n = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vn));
  auto *st = static_cast<int64_t *>(duckdb_vector_get_data(vs));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *h_ok = duckdb_vector_get_validity(vh);
  uint64_t *n_ok = duckdb_vector_get_validity(vn);
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  auto *out = static_cast<int64_t *>(duckdb_vector_get_data(output));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);

  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  std::string hbuf, nbuf;
  for (idx_t i = 0; i < rows; i++) {
    out[i] = 0;
    if (!valid(h_ok, i) || !valid(n_ok, i) || !valid(s_ok, i) ||
        !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_locate: unknown collation");
        return;
      }
    }
    const char *hay, *needle;
    size_t hay_len, needle_len;
    if (native_text(cs, duckdb_string_t_data(&h[i]),
                    duckdb_string_t_length(h[i]), &hbuf, &hay, &hay_len) ||
        native_text(cs, duckdb_string_t_data(&n[i]),
                    duckdb_string_t_length(n[i]), &nbuf, &needle,
                    &needle_len)) {
      duckdb_scalar_function_set_error(
          info, "mysql_locate: a value has no conversion to the collation's "
                "character set");
      return;
    }
    if (st[i] <= 0) continue;  // 0
    const int64_t start_pos = st[i] - 1;
    if (static_cast<uint64_t>(start_pos) >
        cs->cset->numchars(cs, hay, hay + hay_len))
      continue;  // 0
    const size_t start_byte = cs->cset->charpos(
        cs, hay, hay + hay_len, static_cast<size_t>(start_pos));
    if (needle_len == 0) {  // found the empty string at the start
      out[i] = start_pos + 1;
      continue;
    }
    my_match_t match;
    if (start_byte <= hay_len &&
        cs->coll->strstr(cs, hay + start_byte, hay_len - start_byte, needle,
                         needle_len, &match))
      out[i] = static_cast<int64_t>(match.mb_len) + start_pos + 1;
  }
}

void mysql_locate(duckdb_function_info info, duckdb_data_chunk input,
                  duckdb_vector output) {
  try {
    locate_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_locate: out of memory");
  }
}

// ---- STR_TO_DATE (DWL#9 step 3c) ----------------------------------------
// A port of MySQL's extract_date_time() (sql/item_timefunc.cc, Oracle,
// GPL v2 like this plugin): the same parser, the same helpers (called, not
// copied: check_word, my_strtoll10, calc_daynr, check_date ...), the
// warnings recorded in the registry instead of pushed (no THD here). The
// message templates come from the generator (MySQL's own texts, in the
// session's language), formatted here as MySQL formats them.

struct StrToDateCall {
  idx_t connection;
  const std::string *msg_wrong;  // ER_WRONG_VALUE_FOR_TYPE
  const std::string *msg_trunc;  // ER_TRUNCATED_WRONG_VALUE
  const char *type_name;         // "date", "time", "datetime"
};

constexpr unsigned kErWrongValueForType = 1411;
constexpr unsigned kErTruncatedWrongValue = 1292;

void str_to_date_warning(const StrToDateCall &call, unsigned code,
                         const std::string &format, const char *a1,
                         const char *a2, const char *a3) {
  char msg[512];
  snprintf(msg, sizeof(msg), format.c_str(), a1, a2, a3);
  record_warning(call.connection, code, msg);
}

// MySQL's %r and %T sub-formats.
const char kTimeAmpm[] = "%I:%i:%S %p";
const char kTime24[] = "%H:%i:%S";

// extract_date_time(), ported. Returns true on error (NULL), with the
// warning recorded. data_type: the result's type (DATE, DATETIME, TIME).
bool extract_date_time(const StrToDateCall &call, const char *fmt,
                       size_t fmt_len, const char *val, size_t length,
                       MYSQL_TIME *l_time, enum_field_types data_type,
                       const char **sub_pattern_end,
                       const char *date_time_type, my_time_flags_t flags) {
  int weekday = 0, yearday = 0, daypart = 0;
  int week_number = -1;
  int error = 0;
  int strict_week_number_year = -1;
  int frac_part;
  bool usa_time = false;
  bool sunday_first_n_first_week_non_iso = false;
  bool strict_week_number = false;
  bool strict_week_number_year_type = false;
  const char *val_begin = val;
  const char *val_end = val + length;
  const char *ptr = fmt;
  const char *end = ptr + fmt_len;
  const CHARSET_INFO *cs = &my_charset_bin;

  if (!sub_pattern_end) memset(l_time, 0, sizeof(*l_time));

  for (; ptr != end && val != val_end; ptr++) {
    /* Skip pre-space between each argument */
    if ((val += cs->cset->scan(cs, val, val_end, MY_SEQ_SPACES)) >= val_end)
      break;

    if (*ptr == '%' && ptr + 1 != end) {
      int val_len;
      const char *tmp;

      error = 0;

      val_len = (uint)(val_end - val);
      switch (*++ptr) {
          /* Year */
        case 'Y':
          tmp = val + std::min(4, val_len);
          l_time->year = (int)my_strtoll10(val, &tmp, &error);
          if ((int)(tmp - val) <= 2)
            l_time->year = year_2000_handling(l_time->year);
          val = tmp;
          break;
        case 'y':
          tmp = val + std::min(2, val_len);
          l_time->year = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          l_time->year = year_2000_handling(l_time->year);
          break;

          /* Month */
        case 'm':
        case 'c':
          tmp = val + std::min(2, val_len);
          l_time->month = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;
        case 'M':
          if ((l_time->month = check_word(my_locale_en_US.month_names, val,
                                          val_end, &val)) <= 0)
            goto err;
          break;
        case 'b':
          if ((l_time->month = check_word(my_locale_en_US.ab_month_names, val,
                                          val_end, &val)) <= 0)
            goto err;
          break;
          /* Day */
        case 'd':
        case 'e':
          tmp = val + std::min(2, val_len);
          l_time->day = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;
        case 'D':
          tmp = val + std::min(2, val_len);
          l_time->day = (int)my_strtoll10(val, &tmp, &error);
          /* Skip 'st, 'nd, 'th .. */
          val = tmp + std::min<long>((val_end - tmp), 2);
          break;

          /* Hour */
        case 'h':
        case 'I':
        case 'l':
          usa_time = true;
          [[fallthrough]];
        case 'k':
        case 'H':
          tmp = val + std::min(2, val_len);
          l_time->hour = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;

          /* Minute */
        case 'i':
          tmp = val + std::min(2, val_len);
          l_time->minute = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;

          /* Second */
        case 's':
        case 'S':
          tmp = val + std::min(2, val_len);
          l_time->second = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;

          /* Second part */
        case 'f':
          tmp = val_end;
          if (tmp - val > 6) tmp = val + 6;
          l_time->second_part = (int)my_strtoll10(val, &tmp, &error);
          frac_part = 6 - (int)(tmp - val);
          if (frac_part > 0)
            l_time->second_part *= (ulong)log_10_int[frac_part];
          val = tmp;
          break;

          /* AM / PM */
        case 'p':
          if (val_len < 2 || !usa_time) goto err;
          if (!my_strnncoll(&my_charset_latin1, (const uchar *)val, 2,
                            (const uchar *)"PM", 2))
            daypart = 12;
          else if (my_strnncoll(&my_charset_latin1, (const uchar *)val, 2,
                                (const uchar *)"AM", 2))
            goto err;
          val += 2;
          break;

          /* Exotic things */
        case 'W':
          weekday = check_word(my_locale_en_US.day_names, val, val_end, &val);
          if (weekday <= 0) goto err;
          break;
        case 'a':
          weekday =
              check_word(my_locale_en_US.ab_day_names, val, val_end, &val);
          if (weekday <= 0) goto err;
          break;
        case 'w':
          tmp = val + 1;
          weekday = (int)my_strtoll10(val, &tmp, &error);
          if (weekday < 0 || weekday >= 7) goto err;
          /* We should use the same 1 - 7 scale for %w as for %W */
          if (weekday == 0) weekday = 7;
          val = tmp;
          break;
        case 'j':
          tmp = val + std::min(val_len, 3);
          yearday = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;

          /* Week numbers */
        case 'V':
        case 'U':
        case 'v':
        case 'u':
          sunday_first_n_first_week_non_iso = (*ptr == 'U' || *ptr == 'V');
          strict_week_number = (*ptr == 'V' || *ptr == 'v');
          tmp = val + std::min(val_len, 2);
          week_number = (int)my_strtoll10(val, &tmp, &error);
          if (week_number < 0 || (strict_week_number && !week_number) ||
              week_number > 53)
            goto err;
          val = tmp;
          break;

          /* Year used with 'strict' %V and %v week numbers */
        case 'X':
        case 'x':
          strict_week_number_year_type = (*ptr == 'X');
          tmp = val + std::min(4, val_len);
          strict_week_number_year = (int)my_strtoll10(val, &tmp, &error);
          val = tmp;
          break;

          /* Time in AM/PM notation */
        case 'r':
          if (extract_date_time(call, kTimeAmpm, sizeof(kTimeAmpm) - 1, val,
                                (uint)(val_end - val), l_time, data_type, &val,
                                "time", flags))
            return true;
          break;

          /* Time in 24-hour notation */
        case 'T':
          if (extract_date_time(call, kTime24, sizeof(kTime24) - 1, val,
                                (uint)(val_end - val), l_time, data_type, &val,
                                "time", flags))
            return true;
          break;

          /* Conversion specifiers that match classes of characters */
        case '.':
          while (val < val_end && my_ispunct(cs, *val)) val++;
          break;
        case '@':
          while (val < val_end && my_isalpha(cs, *val)) val++;
          break;
        case '#':
          while (val < val_end && my_isdigit(cs, *val)) val++;
          break;
        default:
          goto err;
      }
      if (error)  // Error from my_strtoll10
        goto err;
    } else if (!my_isspace(cs, *ptr)) {
      if (*val != *ptr) goto err;
      val++;
    }
  }
  if (usa_time) {
    if (l_time->hour > 12 || l_time->hour < 1) goto err;
    l_time->hour = l_time->hour % 12 + daypart;
  }

  if (sub_pattern_end) {
    *sub_pattern_end = val;
    return false;
  }

  if (yearday > 0) {
    uint days;
    days = calc_daynr(l_time->year, 1, 1) + yearday - 1;
    if (days <= 0 || days > MAX_DAY_NUMBER) goto err;
    get_date_from_daynr(days, &l_time->year, &l_time->month, &l_time->day);
  }

  if (week_number >= 0 && weekday) {
    int days;
    uint weekday_b;

    if ((strict_week_number &&
         (strict_week_number_year < 0 ||
          strict_week_number_year_type != sunday_first_n_first_week_non_iso)) ||
        (!strict_week_number && strict_week_number_year >= 0))
      goto err;

    days = calc_daynr(
        (strict_week_number ? strict_week_number_year : l_time->year), 1, 1);
    weekday_b = calc_weekday(days, sunday_first_n_first_week_non_iso);

    if (sunday_first_n_first_week_non_iso) {
      days += ((weekday_b == 0) ? 0 : 7) - weekday_b + (week_number - 1) * 7 +
              weekday % 7;
    } else {
      days += ((weekday_b <= 3) ? 0 : 7) - weekday_b + (week_number - 1) * 7 +
              (weekday - 1);
    }

    if (days <= 0 || days > MAX_DAY_NUMBER) goto err;
    get_date_from_daynr(days, &l_time->year, &l_time->month, &l_time->day);
  }

  if (data_type == MYSQL_TYPE_TIME) flags &= ~TIME_NO_ZERO_DATE;
  {
    int warnings;
    if (check_datetime_range(*l_time) ||
        check_date(*l_time, non_zero_date(*l_time), flags, &warnings))
      goto err;
  }

  if (val != val_end) {
    do {
      if (!my_isspace(&my_charset_latin1, *val)) {
        // MySQL: make_truncated_value_warning() (a warning, the value kept)
        const std::string v(val_begin, std::min<size_t>(length, 127));
        str_to_date_warning(call, kErTruncatedWrongValue, *call.msg_trunc,
                            call.type_name, v.c_str(), "");
        break;
      }
    } while (++val != val_end);
  }
  return false;

err: {
  const std::string v(val_begin, std::min<size_t>(length, 127));
  str_to_date_warning(call, kErWrongValueForType, *call.msg_wrong,
                      date_time_type, v.c_str(), "str_to_date");
}
  return true;
}

// mysql_str_to_date(str VARCHAR, format VARCHAR, type INTEGER, flags
// INTEGER, msg_wrong VARCHAR, msg_trunc VARCHAR) -> TIMESTAMP (a DATE at
// midnight) and mysql_str_to_time(...) -> BIGINT (TIME microseconds):
// MySQL's STR_TO_DATE (Item_func_str_to_temporal::eval_datetime), type
// being the result's MySQL type, flags MySQL's eval_flags() of the session.
template <bool kTime>
void str_to_date_rows(duckdb_function_info info, duckdb_data_chunk input,
                      duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  const auto *bound =
      static_cast<idx_t *>(duckdb_scalar_function_get_bind_data(info));
  if (bound == nullptr) {
    duckdb_scalar_function_set_error(info, "mysql_str_to_date: no connection");
    return;
  }
  duckdb_vector v[6];
  uint64_t *validity[6];
  for (idx_t c = 0; c < 6; c++) {
    v[c] = duckdb_data_chunk_get_vector(input, c);
    validity[c] = duckdb_vector_get_validity(v[c]);
  }
  auto *str = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[0]));
  auto *fmt = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[1]));
  auto *type = static_cast<int32_t *>(duckdb_vector_get_data(v[2]));
  auto *flag = static_cast<int32_t *>(duckdb_vector_get_data(v[3]));
  auto *mw = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[4]));
  auto *mt = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[5]));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_valid = duckdb_vector_get_validity(output);
  auto *out_ts = static_cast<duckdb_timestamp *>(duckdb_vector_get_data(output));
  auto *out_us = static_cast<int64_t *>(duckdb_vector_get_data(output));
  try {
    for (idx_t r = 0; r < rows; r++) {
      bool null_arg = false;
      for (idx_t c = 0; c < 6; c++) null_arg = null_arg || !valid(validity[c], r);
      if (null_arg) {
        duckdb_validity_set_row_invalid(out_valid, r);
        continue;
      }
      const auto data_type = static_cast<enum_field_types>(type[r]);
      const std::string msg_wrong(duckdb_string_t_data(&mw[r]),
                                  duckdb_string_t_length(mw[r]));
      const std::string msg_trunc(duckdb_string_t_data(&mt[r]),
                                  duckdb_string_t_length(mt[r]));
      const StrToDateCall call{
          *bound, &msg_wrong, &msg_trunc,
          data_type == MYSQL_TYPE_DATE   ? "date"
          : data_type == MYSQL_TYPE_TIME ? "time"
                                         : "datetime"};
      const my_time_flags_t flags = static_cast<my_time_flags_t>(flag[r]);
      const char *s = duckdb_string_t_data(&str[r]);
      const size_t len = duckdb_string_t_length(str[r]);
      MYSQL_TIME t;
      if (extract_date_time(call, duckdb_string_t_data(&fmt[r]),
                            duckdb_string_t_length(fmt[r]), s, len, &t,
                            data_type, nullptr, "datetime", flags)) {
        duckdb_validity_set_row_invalid(out_valid, r);
        continue;
      }
      // date_should_be_null(): a zero part under NO_ZERO_DATE (not TIME).
      if ((flags & TIME_NO_ZERO_DATE) != 0 && data_type != MYSQL_TYPE_TIME &&
          (t.year == 0 || t.month == 0 || t.day == 0)) {
        const std::string val(s, std::min<size_t>(len, 127));
        str_to_date_warning(call, kErWrongValueForType, msg_wrong, "datetime",
                            val.c_str(), "str_to_date");
        duckdb_validity_set_row_invalid(out_valid, r);
        continue;
      }
      if (kTime) {
        // A TIME: the day part becomes hours, as MySQL.
        const int64_t hours = static_cast<int64_t>(t.hour) + t.day * 24LL;
        out_us[r] = ((hours * 60 + t.minute) * 60 + t.second) * 1000000LL +
                    static_cast<int64_t>(t.second_part);
      } else {
        // The generator offloads only with NO_ZERO_DATE and NO_ZERO_IN_DATE:
        // no zero part reaches here.
        duckdb_timestamp_struct ts;
        ts.date.year = static_cast<int32_t>(t.year);
        ts.date.month = static_cast<int8_t>(t.month);
        ts.date.day = static_cast<int8_t>(t.day);
        const bool date_only = data_type == MYSQL_TYPE_DATE;
        ts.time.hour = date_only ? 0 : static_cast<int8_t>(t.hour);
        ts.time.min = date_only ? 0 : static_cast<int8_t>(t.minute);
        ts.time.sec = date_only ? 0 : static_cast<int8_t>(t.second);
        ts.time.micros = date_only ? 0 : static_cast<int32_t>(t.second_part);
        out_ts[r] = duckdb_to_timestamp(ts);
      }
    }
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_str_to_date: out of memory");
  }
}

// mysql_group_concat_cut(text VARCHAR, values BIGINT, max_len BIGINT,
// message VARCHAR) -> VARCHAR (DWL#9 6b): GROUP_CONCAT's result cut as
// MySQL cuts it (Item_func_group_concat, dump_leaf_key()): at max_len bytes
// on a character boundary (the text is UTF-8: utf8mb4 / utf8mb3 / ascii
// results only), with warning 1260 for each cut group, its row number the
// count of values in the group (message: MySQL's template).
void group_concat_cut(duckdb_function_info info, duckdb_data_chunk input,
                      duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  const auto *bound =
      static_cast<idx_t *>(duckdb_scalar_function_get_bind_data(info));
  if (bound == nullptr) {
    duckdb_scalar_function_set_error(info, "mysql_group_concat_cut: no connection");
    return;
  }
  duckdb_vector v[4];
  uint64_t *validity[4];
  for (idx_t c = 0; c < 4; c++) {
    v[c] = duckdb_data_chunk_get_vector(input, c);
    validity[c] = duckdb_vector_get_validity(v[c]);
  }
  auto *text = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[0]));
  auto *count = static_cast<int64_t *>(duckdb_vector_get_data(v[1]));
  auto *max_len = static_cast<int64_t *>(duckdb_vector_get_data(v[2]));
  auto *msg = static_cast<duckdb_string_t *>(duckdb_vector_get_data(v[3]));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_valid = duckdb_vector_get_validity(output);
  try {
    for (idx_t r = 0; r < rows; r++) {
      if (!valid(validity[0], r)) {
        duckdb_validity_set_row_invalid(out_valid, r);
        continue;
      }
      const char *t = duckdb_string_t_data(&text[r]);
      size_t len = duckdb_string_t_length(text[r]);
      const size_t limit =
          valid(validity[2], r) && max_len[r] >= 0
              ? static_cast<size_t>(max_len[r])
              : len;
      if (len > limit) {
        len = limit;
        // Back to the start of a UTF-8 character (continuation bytes are
        // 10xxxxxx), as MySQL's well_formed_len().
        while (len > 0 && (static_cast<unsigned char>(t[len]) & 0xC0) == 0x80)
          len--;
        const std::string tmpl(duckdb_string_t_data(&msg[r]),
                               duckdb_string_t_length(msg[r]));
        char m[256];
        snprintf(m, sizeof(m), tmpl.c_str(),
                 static_cast<unsigned>(valid(validity[1], r) ? count[r] : 0));
        record_warning(*bound, 1260, m);
      }
      duckdb_vector_assign_string_element_len(output, r, t, len);
    }
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_group_concat_cut: out of memory");
  }
}

}  // namespace

void warnings_clear(idx_t connection) {
  std::lock_guard<std::mutex> lock(g_warnings_mutex);
  g_warnings.erase(connection);
}

uint64_t warnings_take(idx_t connection, std::vector<OffloadWarning> *out) {
  std::lock_guard<std::mutex> lock(g_warnings_mutex);
  auto it = g_warnings.find(connection);
  if (it == g_warnings.end()) return 0;
  const uint64_t total = it->second.total;
  *out = std::move(it->second.kept);
  g_warnings.erase(it);
  return total;
}

idx_t connection_id(duckdb_connection con) {
  duckdb_client_context context = nullptr;
  duckdb_connection_get_client_context(con, &context);
  if (context == nullptr) return 0;
  const idx_t id = duckdb_client_context_get_connection_id(context);
  duckdb_destroy_client_context(&context);
  return id;
}

uint64_t time_zone_id(const Time_zone *tz) {
  std::lock_guard<std::mutex> lock(g_zones_mutex);
  for (size_t i = 0; i < g_zones.size(); i++)
    if (g_zones[i] == tz) return i;
  g_zones.push_back(tz);
  return g_zones.size() - 1;
}

bool register_mysql_functions(duckdb_connection con, std::string *err) {
  duckdb_logical_type varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
  duckdb_logical_type blob = duckdb_create_logical_type(DUCKDB_TYPE_BLOB);
  duckdb_logical_type integer = duckdb_create_logical_type(DUCKDB_TYPE_INTEGER);
  duckdb_logical_type boolean = duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);
  duckdb_logical_type bigint = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);

  duckdb_scalar_function like = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(like, "mysql_like");
  duckdb_scalar_function_add_parameter(like, varchar);
  duckdb_scalar_function_add_parameter(like, blob);
  duckdb_scalar_function_add_parameter(like, integer);
  duckdb_scalar_function_add_parameter(like, integer);
  duckdb_scalar_function_set_return_type(like, boolean);
  duckdb_scalar_function_set_function(like, mysql_like);
  bool failed = duckdb_register_scalar_function(con, like) == DuckDBError;
  duckdb_destroy_scalar_function(&like);

  duckdb_scalar_function weight = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(weight, "mysql_weight");
  duckdb_scalar_function_add_parameter(weight, varchar);
  duckdb_scalar_function_add_parameter(weight, integer);
  duckdb_scalar_function_set_return_type(weight, blob);
  duckdb_scalar_function_set_function(weight, mysql_weight);
  failed = failed ||
           duckdb_register_scalar_function(con, weight) == DuckDBError;
  duckdb_destroy_scalar_function(&weight);

  duckdb_scalar_function charlen = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(charlen, "mysql_charset_length");
  duckdb_scalar_function_add_parameter(charlen, varchar);
  duckdb_scalar_function_add_parameter(charlen, integer);
  duckdb_scalar_function_set_return_type(charlen, bigint);
  duckdb_scalar_function_set_special_handling(charlen);  // NULL for no conversion
  duckdb_scalar_function_set_function(charlen, mysql_charset_length);
  failed = failed ||
           duckdb_register_scalar_function(con, charlen) == DuckDBError;
  duckdb_destroy_scalar_function(&charlen);

  duckdb_scalar_function locate = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(locate, "mysql_locate");
  duckdb_scalar_function_add_parameter(locate, varchar);
  duckdb_scalar_function_add_parameter(locate, varchar);
  duckdb_scalar_function_add_parameter(locate, bigint);
  duckdb_scalar_function_add_parameter(locate, integer);
  duckdb_scalar_function_set_return_type(locate, bigint);
  duckdb_scalar_function_set_function(locate, mysql_locate);
  failed = failed ||
           duckdb_register_scalar_function(con, locate) == DuckDBError;
  duckdb_destroy_scalar_function(&locate);

  duckdb_logical_type timestamp =
      duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP);
  for (int t = 0; t < 2; t++) {
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(
        f, t == 0 ? "mysql_str_to_date" : "mysql_str_to_time");
    duckdb_scalar_function_add_parameter(f, varchar);
    duckdb_scalar_function_add_parameter(f, varchar);
    duckdb_scalar_function_add_parameter(f, integer);
    duckdb_scalar_function_add_parameter(f, integer);
    duckdb_scalar_function_add_parameter(f, varchar);
    duckdb_scalar_function_add_parameter(f, varchar);
    duckdb_scalar_function_set_return_type(f, t == 0 ? timestamp : bigint);
    duckdb_scalar_function_set_bind(f, bind_connection);
    duckdb_scalar_function_set_volatile(f);  // records warnings per row
    duckdb_scalar_function_set_special_handling(f);  // NULLs handled here
    duckdb_scalar_function_set_function(
        f, t == 0 ? str_to_date_rows<false> : str_to_date_rows<true>);
    failed = failed || duckdb_register_scalar_function(con, f) == DuckDBError;
    duckdb_destroy_scalar_function(&f);
  }
  {
    // mysql_local_time(ts TIMESTAMP, zone UBIGINT) -> TIMESTAMP (item 4).
    duckdb_logical_type ubigint =
        duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT);
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(f, "mysql_local_time");
    duckdb_scalar_function_add_parameter(f, timestamp);
    duckdb_scalar_function_add_parameter(f, ubigint);
    duckdb_scalar_function_set_return_type(f, timestamp);
    duckdb_scalar_function_set_function(f, mysql_local_time);
    failed = failed || duckdb_register_scalar_function(con, f) == DuckDBError;
    duckdb_destroy_scalar_function(&f);
    duckdb_destroy_logical_type(&ubigint);
  }
  duckdb_destroy_logical_type(&timestamp);

  duckdb_scalar_function cut = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(cut, "mysql_group_concat_cut");
  duckdb_scalar_function_add_parameter(cut, varchar);
  duckdb_scalar_function_add_parameter(cut, bigint);
  duckdb_scalar_function_add_parameter(cut, bigint);
  duckdb_scalar_function_add_parameter(cut, varchar);
  duckdb_scalar_function_set_return_type(cut, varchar);
  duckdb_scalar_function_set_bind(cut, bind_connection);
  duckdb_scalar_function_set_volatile(cut);
  duckdb_scalar_function_set_special_handling(cut);
  duckdb_scalar_function_set_function(cut, group_concat_cut);
  failed = failed || duckdb_register_scalar_function(con, cut) == DuckDBError;
  duckdb_destroy_scalar_function(&cut);

  duckdb_scalar_function warning = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(warning, "mysql_warning");
  duckdb_scalar_function_add_parameter(warning, integer);
  duckdb_scalar_function_add_parameter(warning, varchar);
  duckdb_scalar_function_set_return_type(warning, boolean);
  duckdb_scalar_function_set_bind(warning, bind_connection);
  duckdb_scalar_function_set_volatile(warning);
  duckdb_scalar_function_set_function(warning, mysql_warning);
  failed = failed ||
           duckdb_register_scalar_function(con, warning) == DuckDBError;
  duckdb_destroy_scalar_function(&warning);

  duckdb_destroy_logical_type(&varchar);
  duckdb_destroy_logical_type(&blob);
  duckdb_destroy_logical_type(&integer);
  duckdb_destroy_logical_type(&boolean);
  duckdb_destroy_logical_type(&bigint);
  if (failed) *err = "cannot register the DuckDB functions mysql_like, mysql_weight, "
                     "mysql_locate, mysql_warning, mysql_str_to_date, "
                     "mysql_group_concat_cut";
  return failed;
}

}  // namespace duckdb_se
