// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/clearout_db.h"

#include <sqlite3.h>

namespace mv::ai {
namespace {

class stmt {
 public:
  stmt(sqlite3* db, const char* sql) { sqlite3_prepare_v2(db, sql, -1, &s_, nullptr); }
  ~stmt() { sqlite3_finalize(s_); }
  stmt(const stmt&) = delete;
  stmt& operator=(const stmt&) = delete;
  stmt& bind(int i, const std::string& v) {
    sqlite3_bind_text(s_, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
    return *this;
  }
  stmt& bind(int i, std::int64_t v) {
    sqlite3_bind_int64(s_, i, v);
    return *this;
  }
  stmt& bind_null(int i) {
    sqlite3_bind_null(s_, i);
    return *this;
  }
  bool step_row() { return s_ && sqlite3_step(s_) == SQLITE_ROW; }
  bool run() {
    if (!s_) return false;
    const int rc = sqlite3_step(s_);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
  }
  [[nodiscard]] std::string text(int col) const {
    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s_, col));
    return p ? std::string(p, static_cast<std::size_t>(sqlite3_column_bytes(s_, col))) : std::string();
  }
  [[nodiscard]] std::int64_t i64(int col) const { return sqlite3_column_int64(s_, col); }
  [[nodiscard]] bool null(int col) const { return sqlite3_column_type(s_, col) == SQLITE_NULL; }

 private:
  sqlite3_stmt* s_ = nullptr;
};

constexpr const char* kSchema =
    "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
    "CREATE TABLE IF NOT EXISTS decisions(key TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
    " decision INTEGER NOT NULL, pile TEXT NOT NULL, session TEXT NOT NULL, at INTEGER NOT NULL);"
    // What each decision replaced (decision NULL: none), for Undo.
    "CREATE TABLE IF NOT EXISTS journal(seq INTEGER PRIMARY KEY, session TEXT NOT NULL, key TEXT NOT NULL,"
    " mtime INTEGER, size INTEGER, decision INTEGER, pile TEXT, was_session TEXT, at INTEGER);"
    "CREATE INDEX IF NOT EXISTS journal_session ON journal(session, seq);"
    "CREATE TABLE IF NOT EXISTS pile_keeps(place TEXT NOT NULL, pile TEXT NOT NULL, at INTEGER NOT NULL,"
    " PRIMARY KEY(place, pile));"
    "CREATE TABLE IF NOT EXISTS like_keeps(key TEXT PRIMARY KEY, at INTEGER NOT NULL);"
    // S3: what each Move to the Trash binned, and where it went.
    "CREATE TABLE IF NOT EXISTS binned(run INTEGER NOT NULL, key TEXT NOT NULL, place TEXT NOT NULL,"
    " at TEXT NOT NULL, size INTEGER NOT NULL, pile TEXT NOT NULL, \"when\" INTEGER NOT NULL,"
    " put_back INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(run, key));"
    // S8: how often each pile's items were binned or kept, on this device only.
    // Moved by decide and undo; never by forget (a move or "Clear decisions"
    // keeps the history), only by rates_reset.
    "CREATE TABLE IF NOT EXISTS pile_rates(pile TEXT PRIMARY KEY, bins INTEGER NOT NULL DEFAULT 0,"
    " keeps INTEGER NOT NULL DEFAULT 0);"
    "INSERT OR IGNORE INTO meta(key, value) VALUES('schema', '1');";

clearout_row row_of(const stmt& s) {
  clearout_row r;
  r.key = s.text(0);
  r.mtime = s.i64(1);
  r.size = s.i64(2);
  r.decision = static_cast<clearout_decision>(s.i64(3));
  r.pile = s.text(4);
  r.session = s.text(5);
  r.at = s.i64(6);
  return r;
}

// S8: one decision more (delta 1) or less (-1) in its pile's tally. Skips count for nothing.
bool tally(sqlite3* db, const std::string& pile, std::int64_t decision, int delta) {
  const char* col = decision == static_cast<std::int64_t>(clearout_decision::bin)    ? "bins"
                    : decision == static_cast<std::int64_t>(clearout_decision::keep) ? "keeps"
                                                                                      : nullptr;
  if (!col || pile.empty()) return true;
  const std::string sql = std::string("INSERT INTO pile_rates(pile, ") + col + ") VALUES(?1, MAX(?2, 0))" +
                          " ON CONFLICT(pile) DO UPDATE SET " + col + " = MAX(" + col + " + ?2, 0)";
  stmt s(db, sql.c_str());
  return s.bind(1, pile).bind(2, static_cast<std::int64_t>(delta)).run();
}

}  // namespace

result<std::unique_ptr<clearout_db>> clearout_db::open(const std::string& path) {
  std::unique_ptr<clearout_db> d(new clearout_db());
  if (sqlite3_open_v2(path.c_str(), &d->db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    return err(status::io);
  }
  sqlite3_busy_timeout(d->db_, 5000);
  if (!d->exec("PRAGMA journal_mode=WAL;") || !d->exec("PRAGMA synchronous=NORMAL;")) return err(status::io);
  if (!d->exec(kSchema)) return err(status::corrupt);
  // S8: the pile each decision was counted under in pile_rates ("": none, as
  // for a decision made before S8 or before "Start again"), so a change of
  // mind or an undo takes back only what was counted. Checked and added in one
  // write transaction, so two processes opening an older file together never
  // both add it. Tallies kept before the column (which no decision names) start
  // again with it.
  if (!d->exec("BEGIN IMMEDIATE")) return err(status::io);
  bool ok = true, added = false;
  for (const char* table : {"decisions", "journal"}) {
    bool has = false;
    {
      stmt c(d->db_, (std::string("PRAGMA table_info(") + table + ")").c_str());
      while (c.step_row()) has = has || c.text(1) == "tally";
    }
    if (!has) {
      ok = ok && d->exec((std::string("ALTER TABLE ") + table + " ADD COLUMN tally TEXT NOT NULL DEFAULT '';").c_str());
      added = true;
    }
  }
  if (ok && added) ok = d->exec("DELETE FROM pile_rates");
  if (!ok || !d->exec("COMMIT")) {
    d->exec("ROLLBACK");
    return err(status::corrupt);
  }
  return d;
}

clearout_db::~clearout_db() {
  if (db_) sqlite3_close_v2(db_);
}

bool clearout_db::exec(const char* sql) { return sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

expected clearout_db::decide(const clearout_row& row) {
  std::lock_guard lock(m_);
  if (!exec("BEGIN IMMEDIATE")) return err(status::io);
  bool ok = true;
  {
    stmt j(db_,
           "INSERT INTO journal(session, key, mtime, size, decision, pile, was_session, at, tally)"
           " SELECT ?1, ?2, d.mtime, d.size, d.decision, d.pile, d.session, d.at, COALESCE(d.tally, '')"
           " FROM (SELECT 1) LEFT JOIN decisions d ON d.key = ?2");
    ok = j.bind(1, row.session).bind(2, row.key).run();
  }
  if (ok) {
    // The tally: the decision replaced out (where it was counted), this one in.
    stmt o(db_, "SELECT decision, tally FROM decisions WHERE key = ?1");
    o.bind(1, row.key);
    if (o.step_row()) ok = tally(db_, o.text(1), o.i64(0), -1);
    ok = ok && tally(db_, row.tally, static_cast<std::int64_t>(row.decision), 1);
  }
  if (ok) {
    stmt s(db_,
           "INSERT OR REPLACE INTO decisions(key, mtime, size, decision, pile, session, at, tally)"
           " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
    ok = s.bind(1, row.key)
             .bind(2, row.mtime)
             .bind(3, row.size)
             .bind(4, static_cast<std::int64_t>(row.decision))
             .bind(5, row.pile)
             .bind(6, row.session)
             .bind(7, row.at)
             .bind(8, row.tally)
             .run();
  }
  if (!ok || !exec("COMMIT")) {
    exec("ROLLBACK");
    return err(status::io);
  }
  return {};
}

result<std::optional<std::string>> clearout_db::undo(const std::string& session) {
  std::lock_guard lock(m_);
  if (!exec("BEGIN IMMEDIATE")) return err(status::io);
  std::optional<std::string> key;
  bool ok = true;
  // The session's latest step whose key is still as it left it: a step another
  // review has since decided over is dropped, not undone (that would put back
  // this session's older answer over the other review's newer one).
  while (ok && !key) {
    stmt q(db_,
           "SELECT j.seq, j.key, j.mtime, j.size, j.decision, j.pile, j.was_session, j.at,"
           " COALESCE(d.session = ?1, 0), j.tally FROM journal j LEFT JOIN decisions d ON d.key = j.key"
           " WHERE j.session = ?1 ORDER BY j.seq DESC LIMIT 1");
    q.bind(1, session);
    if (!q.step_row()) break;
    const std::int64_t seq = q.i64(0);
    const std::string k = q.text(1);
    if (q.i64(8) != 0) {
      {
        stmt o(db_, "SELECT decision, tally FROM decisions WHERE key = ?1");
        o.bind(1, k);
        if (o.step_row()) ok = tally(db_, o.text(1), o.i64(0), -1);
        if (ok && !q.null(4)) ok = tally(db_, q.text(9), q.i64(4), 1);
      }
      if (!ok) {
        // rolled back below
      } else if (q.null(4)) {
        stmt d(db_, "DELETE FROM decisions WHERE key = ?1");
        ok = d.bind(1, k).run();
      } else {
        stmt r(db_,
               "INSERT OR REPLACE INTO decisions(key, mtime, size, decision, pile, session, at, tally)"
               " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
        ok = r.bind(1, k)
                 .bind(2, q.i64(2))
                 .bind(3, q.i64(3))
                 .bind(4, q.i64(4))
                 .bind(5, q.text(5))
                 .bind(6, q.text(6))
                 .bind(7, q.i64(7))
                 .bind(8, q.text(9))
                 .run();
      }
      key = k;
    }
    stmt g(db_, "DELETE FROM journal WHERE seq = ?1");
    ok = ok && g.bind(1, seq).run();
  }
  if (!ok || !exec("COMMIT")) {
    exec("ROLLBACK");
    return err(status::io);
  }
  return key;
}

std::unordered_map<std::string, clearout_row> clearout_db::decisions() {
  std::lock_guard lock(m_);
  std::unordered_map<std::string, clearout_row> out;
  stmt s(db_, "SELECT key, mtime, size, decision, pile, session, at FROM decisions");
  while (s.step_row()) {
    clearout_row r = row_of(s);
    std::string k = r.key;
    out.emplace(std::move(k), std::move(r));
  }
  return out;
}

std::vector<clearout_row> clearout_db::staged() {
  std::lock_guard lock(m_);
  std::vector<clearout_row> out;
  stmt s(db_, "SELECT key, mtime, size, decision, pile, session, at FROM decisions WHERE decision = 2 ORDER BY at, key");
  while (s.step_row()) out.push_back(row_of(s));
  return out;
}

expected clearout_db::forget(const std::vector<std::string>& keys) {
  std::lock_guard lock(m_);
  if (!exec("BEGIN IMMEDIATE")) return err(status::io);
  bool ok = true;
  for (const std::string& k : keys) {
    stmt d(db_, "DELETE FROM decisions WHERE key = ?1");
    stmt j(db_, "DELETE FROM journal WHERE key = ?1");
    ok = ok && d.bind(1, k).run() && j.bind(1, k).run();
  }
  if (!ok || !exec("COMMIT")) {
    exec("ROLLBACK");
    return err(status::io);
  }
  return {};
}

expected clearout_db::keep_pile(const std::string& place, const std::string& pile, bool keep) {
  std::lock_guard lock(m_);
  stmt s(db_, keep ? "INSERT OR REPLACE INTO pile_keeps(place, pile, at) VALUES(?1, ?2, strftime('%s','now'))"
                   : "DELETE FROM pile_keeps WHERE place = ?1 AND pile = ?2");
  if (!s.bind(1, place).bind(2, pile).run()) return err(status::io);
  return {};
}

std::vector<std::pair<std::string, std::string>> clearout_db::pile_keeps() {
  std::lock_guard lock(m_);
  std::vector<std::pair<std::string, std::string>> out;
  stmt s(db_, "SELECT place, pile FROM pile_keeps ORDER BY place, pile");
  while (s.step_row()) out.emplace_back(s.text(0), s.text(1));
  return out;
}

expected clearout_db::keep_like(const std::string& key, bool keep) {
  std::lock_guard lock(m_);
  stmt s(db_, keep ? "INSERT OR REPLACE INTO like_keeps(key, at) VALUES(?1, strftime('%s','now'))"
                   : "DELETE FROM like_keeps WHERE key = ?1");
  if (!s.bind(1, key).run()) return err(status::io);
  return {};
}

std::vector<std::string> clearout_db::like_keeps() {
  std::lock_guard lock(m_);
  std::vector<std::string> out;
  stmt s(db_, "SELECT key FROM like_keeps ORDER BY key");
  while (s.step_row()) out.push_back(s.text(0));
  return out;
}

result<std::int64_t> clearout_db::begin_run() {
  std::lock_guard lock(m_);
  stmt s(db_, "SELECT COALESCE(MAX(run), 0) + 1 FROM binned");
  if (!s.step_row()) return err(status::io);
  return s.i64(0);
}

expected clearout_db::binned(const binned_row& row) {
  std::lock_guard lock(m_);
  if (!exec("BEGIN IMMEDIATE")) return err(status::io);
  stmt b(db_,
         "INSERT OR REPLACE INTO binned(run, key, place, at, size, pile, \"when\", put_back)"
         " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, 0)");
  stmt d(db_, "DELETE FROM decisions WHERE key = ?1");
  stmt j(db_, "DELETE FROM journal WHERE key = ?1");
  const bool ok = b.bind(1, row.run).bind(2, row.key).bind(3, row.place).bind(4, row.at).bind(5, row.size)
                      .bind(6, row.pile).bind(7, row.when).run() &&
                  d.bind(1, row.key).run() && j.bind(1, row.key).run();
  if (!ok || !exec("COMMIT")) {
    exec("ROLLBACK");
    return err(status::io);
  }
  return {};
}

std::vector<clearout_db::binned_row> clearout_db::last_run() {
  std::lock_guard lock(m_);
  std::vector<binned_row> out;
  stmt s(db_,
         "SELECT run, key, place, at, size, pile, \"when\", put_back FROM binned WHERE run ="
         " (SELECT MAX(run) FROM binned) ORDER BY key");
  while (s.step_row()) {
    binned_row r;
    r.run = s.i64(0);
    r.key = s.text(1);
    r.place = s.text(2);
    r.at = s.text(3);
    r.size = s.i64(4);
    r.pile = s.text(5);
    r.when = s.i64(6);
    r.put_back = s.i64(7) != 0;
    out.push_back(std::move(r));
  }
  return out;
}

expected clearout_db::put_back(std::int64_t run, const std::string& key) {
  std::lock_guard lock(m_);
  stmt s(db_, "UPDATE binned SET put_back = 1 WHERE run = ?1 AND key = ?2");
  if (!s.bind(1, run).bind(2, key).run()) return err(status::io);
  return {};
}

}  // namespace mv::ai

namespace mv::ai {

std::unordered_map<std::string, clearout_db::rate> clearout_db::rates() {
  std::lock_guard lock(m_);
  std::unordered_map<std::string, rate> out;
  stmt s(db_, "SELECT pile, bins, keeps FROM pile_rates");
  while (s.step_row()) out[s.text(0)] = rate{s.i64(1), s.i64(2)};
  return out;
}

expected clearout_db::rates_reset() {
  std::lock_guard lock(m_);
  // Nothing decided before now is counted any more: a later change of mind
  // or undo of it takes back nothing.
  if (!exec("BEGIN IMMEDIATE")) return err(status::io);
  if (!exec("DELETE FROM pile_rates") || !exec("UPDATE decisions SET tally = ''") ||
      !exec("UPDATE journal SET tally = ''") || !exec("COMMIT")) {
    exec("ROLLBACK");
    return err(status::io);
  }
  return {};
}

}  // namespace mv::ai
