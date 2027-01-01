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

#include "storage/duckdb/duckdb_ddl.h"

#include <cctype>
#include <cstddef>

namespace duckdb_se {

namespace {

struct Token {
  enum class Kind { WORD, QUOTED, STRING, PUNCT };
  Kind kind;
  std::string text;  // QUOTED: unescaped name; PUNCT: one character
};

bool is_word_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' ||
         static_cast<unsigned char>(c) >= 0x80;
}

std::string upper(std::string s) {
  for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

std::string lower(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Splits a statement into tokens. Comments are skipped, except versioned
// comments (/*!NNNNN ... */), whose content is code. Optimizer hints (/*+ */)
// are comments.
std::vector<Token> tokenize(std::string_view q) {
  std::vector<Token> out;
  size_t i = 0;
  const size_t n = q.size();
  while (i < n) {
    const char c = q[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      i++;
    } else if (c == '/' && i + 1 < n && q[i + 1] == '*') {
      if (i + 2 < n && q[i + 2] == '!') {
        // Versioned comment: skip the marker and its version, keep the code.
        i += 3;
        while (i < n && std::isdigit(static_cast<unsigned char>(q[i]))) i++;
      } else {
        const size_t end = q.find("*/", i + 2);
        i = end == std::string_view::npos ? n : end + 2;
      }
    } else if (c == '*' && i + 1 < n && q[i + 1] == '/') {
      i += 2;  // end of a versioned comment
    } else if (c == '#' ||
               (c == '-' && i + 2 < n && q[i + 1] == '-' &&
                std::isspace(static_cast<unsigned char>(q[i + 2])))) {
      const size_t end = q.find('\n', i);
      i = end == std::string_view::npos ? n : end + 1;
    } else if (c == '`') {
      std::string name;
      i++;
      while (i < n) {
        if (q[i] == '`') {
          if (i + 1 < n && q[i + 1] == '`') {
            name += '`';
            i += 2;
            continue;
          }
          i++;
          break;
        }
        name += q[i++];
      }
      out.push_back({Token::Kind::QUOTED, name});
    } else if (c == '\'' || c == '"') {
      i++;
      while (i < n && q[i] != c) {
        if (q[i] == '\\' && i + 1 < n) i++;
        i++;
      }
      i++;
      out.push_back({Token::Kind::STRING, ""});
    } else if (is_word_char(c)) {
      const size_t start = i;
      while (i < n && is_word_char(q[i])) i++;
      out.push_back({Token::Kind::WORD, std::string(q.substr(start, i - start))});
    } else {
      out.push_back({Token::Kind::PUNCT, std::string(1, c)});
      i++;
    }
  }
  return out;
}

class Parser {
 public:
  Parser(std::vector<Token> tokens, const std::string &default_db,
         bool lower_case)
      : m_t(std::move(tokens)), m_db(default_db), m_lower(lower_case) {}

  DdlStatement parse() {
    DdlStatement ddl;
    if (kw("ALTER")) {
      m_i++;
      if (kw("TABLE")) {
        m_i++;
        alter_table(&ddl);
      }
    } else if (kw("TRUNCATE")) {
      m_i++;
      if (kw("TABLE")) m_i++;
      TableName t;
      if (name(&t)) {
        ddl.refresh.push_back(t);
        ddl.removes_rows.push_back(t);
      }
    } else if (kw("RENAME")) {
      m_i++;
      if (kw("TABLE") || kw("TABLES")) {
        m_i++;
        rename_tables(&ddl);
      }
    } else if (kw("DROP")) {
      // DROP INDEX `PRIMARY` ON t changes the primary key; other indexes do
      // not change the copy. DROP TABLE is handled by the server.
      m_i++;
      if (kw("INDEX")) {
        m_i++;
        const bool primary = is_primary(m_i);
        m_i++;
        if (kw("ON")) {
          m_i++;
          TableName t;
          if (name(&t) && primary) ddl.refresh.push_back(t);
        }
      }
    }
    // CREATE INDEX and everything else: nothing to do.
    return ddl;
  }

 private:
  bool at_end() const { return m_i >= m_t.size(); }
  bool kw(const char *word, size_t at) const {
    return at < m_t.size() && m_t[at].kind == Token::Kind::WORD &&
           upper(m_t[at].text) == word;
  }
  bool kw(const char *word) const { return kw(word, m_i); }
  bool punct(char c, size_t at) const {
    return at < m_t.size() && m_t[at].kind == Token::Kind::PUNCT &&
           m_t[at].text[0] == c;
  }
  bool ident(size_t at, std::string *out) const {
    if (at >= m_t.size()) return false;
    const Token &t = m_t[at];
    if (t.kind != Token::Kind::WORD && t.kind != Token::Kind::QUOTED)
      return false;
    *out = t.text;
    return true;
  }

  // The index name PRIMARY, quoted or not.
  bool is_primary(size_t at) const {
    std::string id;
    return ident(at, &id) && upper(id) == "PRIMARY";
  }

  // [db.]table at m_i.
  bool name(TableName *t) {
    std::string first;
    if (!ident(m_i, &first)) return false;
    m_i++;
    if (punct('.', m_i)) {
      std::string second;
      if (!ident(m_i + 1, &second)) return false;
      m_i += 2;
      t->db = first;
      t->table = second;
    } else {
      t->db = m_db;
      t->table = first;
    }
    if (t->db.empty()) return false;
    if (m_lower) {
      t->db = lower(t->db);
      t->table = lower(t->table);
    }
    return true;
  }

 public:
  // The tables a DML statement logged as text writes (binlog_format =
  // STATEMENT or MIXED in the writing session): INSERT / REPLACE [INTO] t,
  // UPDATE t [, t2 | JOIN t2 ...] SET, DELETE [t1, t2] FROM t [JOIN ...],
  // LOAD DATA ... INTO TABLE t. A table only read in a multi-table UPDATE or
  // DELETE may be listed too: the caller marks the copies stale, and an
  // extra one is safe, a missed one is not.
  std::vector<TableName> dml_targets() {
    std::vector<TableName> out;
    auto skip = [&](std::initializer_list<const char *> words) {
      for (bool again = true; again && !at_end();) {
        again = false;
        for (const char *w : words)
          if (kw(w)) {
            m_i++;
            again = true;
          }
      }
    };
    // Every table name of a list or join until one of the stop words: a
    // name is expected at the start, after a comma, FROM or a join keyword;
    // aliases are skipped, ON conditions too.
    auto names_until = [&](std::initializer_list<const char *> stops) {
      auto stop = [&] {
        for (const char *w : stops)
          if (kw(w)) return true;
        return false;
      };
      auto join_kw = [&] {
        return kw("JOIN") || kw("INNER") || kw("LEFT") || kw("RIGHT") ||
               kw("OUTER") || kw("CROSS") || kw("STRAIGHT_JOIN") ||
               kw("NATURAL");
      };
      bool expect = true;
      while (!at_end() && !stop()) {
        if (kw("FROM") || join_kw() || punct(',', m_i)) {
          m_i++;
          expect = true;
        } else if (kw("ON")) {
          m_i++;
          while (!at_end() && !stop() && !join_kw()) m_i++;
        } else if (expect) {
          TableName t;
          const size_t before = m_i;
          if (name(&t)) {
            out.push_back(t);
          } else {
            m_i = before + 1;
          }
          expect = false;
        } else {
          m_i++;  // an alias
        }
      }
    };
    if (kw("INSERT") || kw("REPLACE")) {
      m_i++;
      skip({"LOW_PRIORITY", "DELAYED", "HIGH_PRIORITY", "IGNORE", "INTO"});
      TableName t;
      if (name(&t)) out.push_back(t);
    } else if (kw("UPDATE")) {
      m_i++;
      skip({"LOW_PRIORITY", "IGNORE"});
      names_until({"SET"});
    } else if (kw("DELETE")) {
      m_i++;
      skip({"LOW_PRIORITY", "QUICK", "IGNORE"});
      names_until({"WHERE", "USING", "ORDER", "LIMIT"});
    } else if (kw("LOAD")) {
      while (!at_end() && !(kw("INTO") && kw("TABLE", m_i + 1))) m_i++;
      if (!at_end()) {
        m_i += 2;
        TableName t;
        if (name(&t)) out.push_back(t);
      }
    }
    return out;
  }

 private:
  void rename_tables(DdlStatement *ddl) {
    while (!at_end()) {
      TableName from, to;
      if (!name(&from) || !kw("TO")) return;
      m_i++;
      if (!name(&to)) return;
      ddl->renames.emplace_back(from, to);
      if (!punct(',', m_i)) return;
      m_i++;
    }
  }

  // Clauses of ALTER TABLE t, separated by commas outside parentheses.
  void alter_table(DdlStatement *ddl) {
    TableName table;
    if (!name(&table)) return;
    bool change = false;
    bool secondary = false;
    bool attribute = false;
    TableName renamed_to;
    bool renamed = false;
    std::vector<std::pair<std::string, std::string>> column_renames;
    ColumnOps ops;
    bool other_change = false;  // a change that is not a column clause
    bool removes = false;       // DROP / TRUNCATE PARTITION (DWL#17 17a)

    while (!at_end() && !punct(';', m_i)) {
      // One clause: [m_i, end).
      size_t end = m_i;
      int depth = 0;
      while (end < m_t.size()) {
        if (punct('(', end)) depth++;
        if (punct(')', end)) depth--;
        if (depth == 0 && (punct(',', end) || punct(';', end))) break;
        end++;
      }
      // DWL#11 11d: every clause that changes the copy must be a column
      // clause, else the statement rebuilds the copy.
      if (clause_changes(end) && !classify_column(end, &ops))
        other_change = true;
      if ((kw("DROP") || kw("TRUNCATE")) && kw("PARTITION", m_i + 1))
        removes = true;
      classify(end, &change, &secondary, &renamed, &renamed_to,
               &column_renames, &attribute);
      m_i = end;
      if (punct(',', m_i)) m_i++;
    }
    // SECONDARY_LOAD / SECONDARY_UNLOAD stand alone and change nothing in
    // InnoDB; the server sends them to the plugin.
    if (secondary) return;
    const TableName target = renamed ? renamed_to : table;
    if (renamed) ddl->renames.emplace_back(table, renamed_to);
    if (change) {
      ddl->refresh.push_back(target);
      if (removes) ddl->removes_rows.push_back(target);
      ddl->column_renames = std::move(column_renames);
      ddl->in_place_candidate = !other_change && !ops.empty() && !attribute;
      if (ddl->in_place_candidate) ddl->column_ops = std::move(ops);
    } else if (attribute) {
      ddl->attribute_only.push_back(target);
    }
  }

  // Whether the clause [m_i, end) changes the copy (as classify() decides),
  // without touching the statement's flags.
  bool clause_changes(size_t end) {
    bool change = false, secondary = false, renamed = false, attribute = false;
    TableName to;
    std::vector<std::pair<std::string, std::string>> renames;
    classify(end, &change, &secondary, &renamed, &to, &renames, &attribute);
    return change;
  }

  // DWL#11 11d: a column clause at [m_i, end) appended to *ops: ADD
  // [COLUMN] c <definition> (not the parenthesized list), DROP [COLUMN] c,
  // RENAME COLUMN a TO b, MODIFY [COLUMN] c, CHANGE [COLUMN] a b. false
  // for any other clause.
  bool classify_column(size_t end, ColumnOps *ops) {
    const size_t i = m_i;
    auto word = [&](size_t k) {
      return k < end && m_t[k].kind == Token::Kind::WORD ? upper(m_t[k].text)
                                                          : std::string();
    };
    // A column name: an identifier that is not a keyword of another clause.
    auto column_at = [&](size_t k, std::string *out) {
      if (k >= end || punct('(', k)) return false;
      const std::string w = word(k);
      if (w == "PRIMARY" || w == "CONSTRAINT" || w == "PARTITION" ||
          w == "INDEX" || w == "KEY" || w == "FOREIGN" || w == "CHECK" ||
          w == "UNIQUE" || w == "FULLTEXT" || w == "SPATIAL" ||
          w == "DEFAULT" || w == "IF")
        return false;
      return ident(k, out);
    };
    const std::string w0 = word(i);
    const std::string w1 = word(i + 1);
    std::string a, b;
    if (w0 == "ADD" || w0 == "DROP") {
      const size_t k = w1 == "COLUMN" ? i + 2 : i + 1;
      if (!column_at(k, &a)) return false;
      // ADD needs a definition after the name; DROP nothing more.
      if (w0 == "ADD" && k + 1 >= end) return false;
      if (w0 == "DROP" && k + 1 < end) return false;
      ops->push_back({w0 == "ADD" ? ColumnOp::Kind::ADD : ColumnOp::Kind::DROP,
                      a, ""});
      return true;
    }
    if (w0 == "RENAME" && w1 == "COLUMN") {
      if (!ident(i + 2, &a) || !kw("TO", i + 3) || !ident(i + 4, &b) ||
          i + 5 < end)
        return false;
      ops->push_back({ColumnOp::Kind::RENAME, a, b});
      return true;
    }
    if (w0 == "MODIFY") {
      const size_t k = w1 == "COLUMN" ? i + 2 : i + 1;
      if (!column_at(k, &a) || k + 1 >= end) return false;
      ops->push_back({ColumnOp::Kind::MODIFY, a, ""});
      return true;
    }
    if (w0 == "CHANGE") {
      const size_t k = w1 == "COLUMN" ? i + 2 : i + 1;
      if (!column_at(k, &a) || !ident(k + 1, &b) || k + 2 >= end) return false;
      if (a != b) ops->push_back({ColumnOp::Kind::RENAME, a, b});
      ops->push_back({ColumnOp::Kind::MODIFY, b, ""});
      return true;
    }
    return false;
  }

  void classify(size_t end, bool *change, bool *secondary, bool *renamed,
                TableName *renamed_to,
                std::vector<std::pair<std::string, std::string>> *renames,
                bool *attribute) {
    const size_t i = m_i;
    if (i >= end) return;
    auto word = [&](size_t k) {
      return k < end && m_t[k].kind == Token::Kind::WORD ? upper(m_t[k].text)
                                                          : std::string();
    };
    const std::string w0 = word(i);
    const std::string w1 = word(i + 1);
    auto index_word = [](const std::string &w) {
      return w == "INDEX" || w == "KEY" || w == "FULLTEXT" || w == "SPATIAL" ||
             w == "UNIQUE";
    };

    if (w0 == "SECONDARY_LOAD" || w0 == "SECONDARY_UNLOAD") {
      *secondary = true;
    } else if (w0 == "SECONDARY_ENGINE_ATTRIBUTE") {
      // The rows do not change; the load decides between a rebuild
      // (retain_history) and metadata only (history_undo_days, DWL#8).
      *attribute = true;
    } else if (w0 == "ALGORITHM" || w0 == "LOCK" || w0 == "FORCE" ||
               w0 == "WITH" || w0 == "WITHOUT" || w0 == "SECONDARY_ENGINE" ||
               w0 == "COMMENT" || w0 == "AUTO_INCREMENT" || w0 == "ORDER" ||
               w0 == "CHARACTER" || w0 == "CHARSET" || w0 == "COLLATE" ||
               w0 == "STATS_PERSISTENT" || w0 == "STATS_AUTO_RECALC" ||
               w0 == "STATS_SAMPLE_PAGES" || w0 == "KEY_BLOCK_SIZE" ||
               w0 == "ROW_FORMAT" || w0 == "PACK_KEYS" ||
               w0 == "CHECKSUM" || w0 == "DELAY_KEY_WRITE" ||
               w0 == "ENABLE" || w0 == "DISABLE" || w0 == "ANALYZE" ||
               w0 == "CHECK" || w0 == "OPTIMIZE" || w0 == "REPAIR" ||
               w0 == "REBUILD" || w0 == "COALESCE" ||
               w0 == "REORGANIZE" || w0 == "REMOVE" || w0 == "PARTITION") {
      // No change to the rows or the columns of the copy. DEFAULT CHARSET
      // changes only the default for new columns (CONVERT TO is a change).
    } else if (w0 == "DEFAULT" &&
               (w1 == "CHARACTER" || w1 == "CHARSET" || w1 == "COLLATE")) {
    } else if (w0 == "ADD") {
      if (index_word(w1) || w1 == "PARTITION") return;
      if (w1 == "CONSTRAINT") {
        // ADD CONSTRAINT [name] UNIQUE / CHECK: no change to the copy.
        size_t k = i + 2;
        if (k < end && !index_word(word(k)) && word(k) != "PRIMARY" &&
            word(k) != "CHECK" && word(k) != "FOREIGN")
          k++;
        if (index_word(word(k)) || word(k) == "CHECK") return;
      }
      if (w1 == "CHECK") return;
      *change = true;
    } else if (w0 == "DROP") {
      if (w1 == "INDEX" || w1 == "KEY") {
        // DROP INDEX `PRIMARY` drops the primary key.
        if (is_primary(i + 2)) *change = true;
        return;
      }
      if (w1 == "FOREIGN" || w1 == "CHECK") return;
      *change = true;  // COLUMN, PRIMARY KEY, CONSTRAINT, PARTITION
    } else if (w0 == "ALTER") {
      // ALTER INDEX ... VISIBLE, ALTER [COLUMN] c SET/DROP DEFAULT,
      // SET VISIBLE / INVISIBLE, ALTER CHECK / CONSTRAINT: rows unchanged.
    } else if (w0 == "RENAME") {
      if (index_word(w1)) return;
      if (w1 == "COLUMN") {
        std::string from, to;
        if (ident(i + 2, &from) && kw("TO", i + 3) && ident(i + 4, &to))
          renames->emplace_back(from, to);
        *change = true;
        return;
      }
      // RENAME [TO | AS] new_name
      size_t k = i + 1;
      if (w1 == "TO" || w1 == "AS") k++;
      const size_t saved = m_i;
      m_i = k;
      TableName to;
      if (name(&to)) {
        *renamed = true;
        *renamed_to = to;
      }
      m_i = saved;
    } else if (w0 == "CHANGE") {
      size_t k = i + 1;
      if (w1 == "COLUMN") k++;
      std::string from, to;
      if (ident(k, &from) && ident(k + 1, &to) && lower(from) != lower(to))
        renames->emplace_back(from, to);
      *change = true;
    } else {
      // MODIFY, CONVERT TO, ENGINE, TRUNCATE /
      // EXCHANGE PARTITION, DISCARD / IMPORT TABLESPACE, unknown clauses.
      *change = true;
    }
  }

  std::vector<Token> m_t;
  size_t m_i{0};
  std::string m_db;
  bool m_lower;
};

}  // namespace

ColumnRenames compose_renames(const ColumnRenames &first,
                              const ColumnRenames &then) {
  ColumnRenames out = first;
  for (const auto &[from, to] : then) {
    bool chained = false;
    for (auto &pair : out)
      if (pair.second == from) {
        pair.second = to;
        chained = true;
      }
    if (!chained) out.emplace_back(from, to);
  }
  ColumnRenames result;
  for (auto &pair : out)
    if (pair.first != pair.second) result.push_back(std::move(pair));
  return result;
}

// Column names cannot contain these control characters.
constexpr char kPairSep = '\x1e';
constexpr char kNameSep = '\x1f';

std::string encode_renames(const ColumnRenames &renames) {
  std::string out;
  for (const auto &[from, to] : renames) {
    if (!out.empty()) out += kPairSep;
    out += from + kNameSep + to;
  }
  return out;
}

ColumnRenames decode_renames(std::string_view text) {
  ColumnRenames out;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find(kPairSep, start);
    if (end == std::string_view::npos) end = text.size();
    const std::string_view pair = text.substr(start, end - start);
    const size_t sep = pair.find(kNameSep);
    if (sep != std::string_view::npos)
      out.emplace_back(std::string(pair.substr(0, sep)),
                       std::string(pair.substr(sep + 1)));
    start = end + 1;
  }
  return out;
}

// "file\x1fpos", then "\x1edb\x1ftable" for each name. Database and table
// names cannot contain these characters either. DWL#17 17a: a first
// statement that removes rows adds the pair "" / "R<tagged 0|1>:<time>"
// (no table has an empty database name: a version without 17a takes it
// for a name that matches no table, and keeps the others).
constexpr const char *kRemovalPrefix = "R";

std::string encode_refresh_from(const RefreshFrom &from) {
  if (from.empty()) return "";
  std::string out = from.file + kNameSep + std::to_string(from.pos);
  for (const TableName &t : from.names)
    out += kPairSep + t.db + kNameSep + t.table;
  if (from.first_removes)
    out += std::string(1, kPairSep) + kNameSep + kRemovalPrefix +
           (from.first_tagged ? "1" : "0") + ":" +
           std::to_string(from.first_time);
  return out;
}

RefreshFrom decode_refresh_from(std::string_view text) {
  RefreshFrom out;
  size_t start = 0;
  bool first = true;
  while (start < text.size()) {
    size_t end = text.find(kPairSep, start);
    if (end == std::string_view::npos) end = text.size();
    const std::string_view part = text.substr(start, end - start);
    const size_t sep = part.find(kNameSep);
    if (sep == std::string_view::npos) return RefreshFrom();
    const std::string a(part.substr(0, sep)), b(part.substr(sep + 1));
    if (first) {
      if (a.empty() || b.empty() ||
          b.find_first_not_of("0123456789") != std::string::npos)
        return RefreshFrom();
      out.file = a;
      out.pos = std::stoull(b);
      first = false;
    } else if (a.empty()) {
      // The removal record: "R<0|1>:<time>".
      const size_t colon = b.find(':');
      if (b.size() < 4 || b.compare(0, 1, kRemovalPrefix) != 0 ||
          (b[1] != '0' && b[1] != '1') || colon != 2 ||
          b.find_first_not_of("0123456789", 3) != std::string::npos)
        return RefreshFrom();
      out.first_removes = true;
      out.first_tagged = b[1] == '1';
      out.first_time = std::stoull(b.substr(3));
    } else {
      out.names.push_back(TableName{a, b});
    }
    start = end + 1;
  }
  return out;
}

DdlStatement parse_ddl(std::string_view query, const std::string &default_db,
                       bool lower_case_names) {
  return Parser(tokenize(query), default_db, lower_case_names).parse();
}

std::vector<TableName> parse_dml_targets(std::string_view query,
                                         const std::string &default_db,
                                         bool lower_case_names) {
  return Parser(tokenize(query), default_db, lower_case_names).dml_targets();
}

}  // namespace duckdb_se
