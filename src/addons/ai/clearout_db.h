// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 Clear-out, S1: the person's decisions, in clearout.db beside index.db
// (not in it: an index shared with someone else, or exported, never carries
// one person's keeps and bins).
//
// - keep: never asked again (by key: a Photos id, or a file's path);
// - bin: staged for the final summary, with the content stamp it was decided
//   on, so a file changed since is refused when the bin happens (S3);
// - skip: asked again in the next review (`session` tells reviews apart).
// Every change is journalled with what it replaced, so Undo walks back any
// number of steps of a review. "Keep all like this" is a pile kept in one
// place (a root's path, "photos:" for the library), or an example kept whose
// look keeps everything close to it. [any thread]: calls are serialised.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/result.h"

struct sqlite3;

namespace mv::ai {

enum class clearout_decision : int { keep = 1, bin = 2, skip = 3 };

struct clearout_row {
  std::string key;  // the index's asset path: "photos:<id>" or a file path
  std::int64_t mtime = 0;
  std::int64_t size = 0;
  clearout_decision decision = clearout_decision::skip;
  std::string pile;     // the pile it was reviewed in ("old_screenshots")
  std::string session;  // the review it was decided in
  std::int64_t at = 0;  // unix seconds
  // S8: the pile this decision counts toward in pile_rates ("": none): the
  // item's own pile, also when it was reviewed in Likely junk.
  std::string tally;
};

class clearout_db {
 public:
  [[nodiscard]] static result<std::unique_ptr<clearout_db>> open(const std::string& path);
  ~clearout_db();
  clearout_db(const clearout_db&) = delete;
  clearout_db& operator=(const clearout_db&) = delete;

  // Records a decision (replacing any for the key) and journals what it replaced.
  [[nodiscard]] expected decide(const clearout_row& row);
  // Takes back the last decision of `session`: the key's earlier decision is
  // restored (or none). The key undone, or nullopt when the session has none left.
  [[nodiscard]] result<std::optional<std::string>> undo(const std::string& session);
  // Every decision, by key.
  [[nodiscard]] std::unordered_map<std::string, clearout_row> decisions();
  [[nodiscard]] std::vector<clearout_row> staged();  // the bins, oldest first
  // Forgets keys (moved to the bin and gone, or "Clear decisions").
  [[nodiscard]] expected forget(const std::vector<std::string>& keys);

  // "Keep all like this" (this pile, in this place), and its undo in Settings.
  [[nodiscard]] expected keep_pile(const std::string& place, const std::string& pile, bool keep);
  [[nodiscard]] std::vector<std::pair<std::string, std::string>> pile_keeps();  // (place, pile)
  // "Keep all like this" (ones like this): the example's key.
  [[nodiscard]] expected keep_like(const std::string& key, bool keep);
  [[nodiscard]] std::vector<std::string> like_keeps();

  // ---- S3: what was binned, for Put back (and the backups' journal, S4) ----
  // One "Move to the Trash" is a run; each item binned in it is recorded with
  // where it went (`at`: a path in the Trash, the server trash's name, or ""
  // for Photos, whose Recently Deleted PhotoKit cannot undo), and its
  // decision is forgotten in the same transaction.
  struct binned_row {
    std::int64_t run = 0;
    std::string key;
    std::string place;  // "disk", "server" or "photos"
    std::string at;
    std::int64_t size = 0;
    std::string pile;
    std::int64_t when = 0;  // unix seconds
    bool put_back = false;
  };
  [[nodiscard]] result<std::int64_t> begin_run();
  [[nodiscard]] expected binned(const binned_row& row);
  // Every item of the last run (never an earlier one: Put back is for the
  // last move only); empty: none yet.
  [[nodiscard]] std::vector<binned_row> last_run();
  [[nodiscard]] expected put_back(std::int64_t run, const std::string& key);

  // ---- S8: how often each pile was binned or kept, on this device only ----
  struct rate {
    std::int64_t bins = 0;
    std::int64_t keeps = 0;
  };
  [[nodiscard]] std::unordered_map<std::string, rate> rates();  // by pile id
  [[nodiscard]] expected rates_reset();

 private:
  clearout_db() = default;
  bool exec(const char* sql);
  std::mutex m_;
  sqlite3* db_ = nullptr;
};

}  // namespace mv::ai
