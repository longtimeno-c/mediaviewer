// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve_trash.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <vector>

#include "core/json.h"
#include "io/file_port.h"
#include "wire/wire.h"

namespace mv::driftwire::serve::trash {

namespace {

answer refused(const char* why) {
  json::writer w;
  w.begin_object().key("why").string(why).end_object();
  return {end_code::refused, w.take()};
}

std::string day_rel(std::string_view day) {
  std::string out(kTrashFolder);
  out += '/';
  out += day;
  return out;
}

std::string path_of(const root_config& root, std::string_view rel) {
  return io::join_path(root.path, io::native_relative(rel));
}

std::filesystem::path fs_path(const std::string& s) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// The trash's day folders, newest first. Empty when there is no trash (or it cannot be read).
std::vector<std::string> days_of(const root_config& root) {
  std::vector<std::string> out;
  const auto top = io::stat_beneath(root.path, kTrashFolder);
  if (!top || !top->is_directory) return out;
  auto children = io::list_beneath(root.path, kTrashFolder, true);
  if (!children) return out;
  for (const auto& c : *children) {
    if (c.is_directory && valid_day(c.name)) out.push_back(c.name);
  }
  std::sort(out.begin(), out.end(), std::greater<>());
  return out;
}

struct walked {
  std::string rel;  // below the day folder
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
};

// Every file below `<trash>/<day>/<sub>`, never through a link, at most `budget` entries looked at.
void walk(const root_config& root, const std::string& day, const std::string& sub, std::vector<walked>& out,
          std::size_t& budget, int depth) {
  if (depth > 64 || budget == 0) return;
  const std::string here = sub.empty() ? day_rel(day) : day_rel(day) + "/" + sub;
  auto children = io::list_beneath(root.path, here, true);
  if (!children) return;
  for (const auto& c : *children) {
    if (budget == 0) return;
    --budget;
    const std::string rel = sub.empty() ? c.name : sub + "/" + c.name;
    if (c.is_directory) {
      walk(root, day, rel, out, budget, depth + 1);
    } else {
      out.push_back({rel, c.size, c.mtime_unix});
    }
  }
}

// Removes the empty folders from `<trash>/<day>/<sub>` up to and including the day's own.
void prune(const root_config& root, const std::string& day, std::string sub) {
  for (;;) {
    const std::string rel = sub.empty() ? day_rel(day) : day_rel(day) + "/" + sub;
    const auto st = io::stat_beneath(root.path, rel);
    if (!st || !st->is_directory) return;
    std::error_code ec;
    const auto p = fs_path(path_of(root, rel));
    if (!std::filesystem::is_empty(p, ec) || ec) return;
    if (!std::filesystem::remove(p, ec) || ec) return;
    if (sub.empty()) return;
    const auto slash = sub.rfind('/');
    sub = slash == std::string::npos ? std::string() : sub.substr(0, slash);
  }
}

}  // namespace

bool valid_day(std::string_view d) noexcept {
  if (d.size() != 10 || d[4] != '-' || d[7] != '-') return false;
  for (std::size_t i : {0, 1, 2, 3, 5, 6, 8, 9}) {
    if (d[i] < '0' || d[i] > '9') return false;
  }
  const int y = (d[0] - '0') * 1000 + (d[1] - '0') * 100 + (d[2] - '0') * 10 + (d[3] - '0');
  const unsigned m = static_cast<unsigned>((d[5] - '0') * 10 + (d[6] - '0'));
  const unsigned day = static_cast<unsigned>((d[8] - '0') * 10 + (d[9] - '0'));
  return std::chrono::year_month_day{std::chrono::year{y}, std::chrono::month{m}, std::chrono::day{day}}.ok();
}

std::optional<std::int64_t> days_ago(std::string_view d, std::int64_t today_unix) noexcept {
  using namespace std::chrono;
  if (!valid_day(d)) return std::nullopt;
  const int y = (d[0] - '0') * 1000 + (d[1] - '0') * 100 + (d[2] - '0') * 10 + (d[3] - '0');
  const unsigned m = static_cast<unsigned>((d[5] - '0') * 10 + (d[6] - '0'));
  const unsigned dd = static_cast<unsigned>((d[8] - '0') * 10 + (d[9] - '0'));
  const sys_days then{year_month_day{year{y}, month{m}, day{dd}}};
  const auto today = floor<days>(sys_seconds{seconds{today_unix}});
  return (today - then).count();
}

answer list(const root_config& root, std::size_t offset, std::size_t limit) {
  limit = limit == 0 ? kDefaultPage : std::min(limit, kMaxPage);
  struct day_total {
    std::string day;
    std::uint64_t count = 0, bytes = 0;
  };
  std::vector<day_total> totals;
  std::vector<std::pair<std::string, walked>> listed;  // (day, entry): days newest first, then by sub-path
  std::uint64_t count = 0, bytes = 0;
  std::size_t budget = kMaxWalk;
  for (const auto& day : days_of(root)) {
    if (budget == 0) break;
    std::vector<walked> files;
    walk(root, day, {}, files, budget, 0);
    std::sort(files.begin(), files.end(), [](const walked& a, const walked& b) { return a.rel < b.rel; });
    day_total t{day};
    for (auto& f : files) {
      ++t.count;
      t.bytes += f.size;
      // A name no request could name again is counted, and goes with the day, but is not offered back.
      if (safe_relative(f.rel)) listed.emplace_back(day, std::move(f));
    }
    count += t.count;
    bytes += t.bytes;
    if (t.count != 0) totals.push_back(std::move(t));
  }
  json::writer w;
  w.begin_object();
  w.key("count").integer(static_cast<std::int64_t>(count)).key("bytes").integer(static_cast<std::int64_t>(bytes));
  w.key("listed").integer(static_cast<std::int64_t>(listed.size()));
  w.key("capped").boolean(budget == 0);
  w.key("days").begin_array();
  for (const auto& t : totals) {
    w.begin_object().key("day").string(t.day).key("count").integer(static_cast<std::int64_t>(t.count));
    w.key("bytes").integer(static_cast<std::int64_t>(t.bytes)).end_object();
  }
  w.end_array();
  w.key("entries").begin_array();
  std::size_t i = std::min(offset, listed.size());
  const std::size_t end = std::min(listed.size(), i + limit);
  for (; i < end && w.str().size() < kMaxPageBytes; ++i) {
    const auto& [day, f] = listed[i];
    w.begin_object().key("day").string(day).key("rel").string(f.rel);
    w.key("size").integer(static_cast<std::int64_t>(f.size)).key("mtime").integer(f.mtime).end_object();
  }
  w.end_array();
  if (i < listed.size()) w.key("next").integer(static_cast<std::int64_t>(i));
  w.end_object();
  return {end_code::ok, w.take()};
}

answer restore(const root_config& root, std::string_view day, std::string_view rel_in, backup::book* book) {
  if (!valid_day(day) || !safe_relative(rel_in)) return refused(kWhyPath);
  const std::string rel(rel_in);
  const std::string from_rel = day_rel(day) + "/" + rel;
  auto src = io::stat_beneath(root.path, from_rel);
  if (!src) return src.error() == status::permission_denied ? refused(kWhyPath) : answer{end_code::not_found, {}};
  if (src->is_directory) return refused(kWhyPath);  // files only: what trash_list offers
  const std::string src_path = path_of(root, from_rel);

  const auto slash = rel.rfind('/');
  const std::string rel_dir = slash == std::string::npos ? std::string() : rel.substr(0, slash);
  const std::string name = slash == std::string::npos ? rel : rel.substr(slash + 1);
  std::string dir = root.path;
  if (!rel_dir.empty()) {
    // Its folders again where they went with it; never through a link already in the folder.
    auto made = io::make_directories_beneath(root.path, rel_dir);
    if (!made) return made.error() == status::permission_denied ? refused(kWhyPath) : answer{end_code::error, {}};
    dir = std::move(*made);
  }

  struct held_claims {
    backup::book* book;
    std::vector<std::string> held;
    bool take(const std::string& p) {
      if (!book) return true;
      if (!book->claim(kChangeClaim + p)) return false;
      held.push_back(kChangeClaim + p);
      return true;
    }
    ~held_claims() {
      for (const auto& h : held) book->drop(h);
    }
  } claims{book, {}};
  if (!claims.take(src_path)) return refused(kWhyBusy);

  for (int n = 1; n <= backup::kMaxNumbered; ++n) {
    const std::string candidate = backup::numbered(name, n);
    const std::string to = io::join_path(dir, candidate);
    if (!claims.take(to)) continue;  // another change holds that name now: the next one
    auto renamed = io::rename_no_replace(src_path, to);
    if (!renamed) return {end_code::error, {}};
    if (*renamed == io::rename_outcome::renamed) {
      (void)io::sync_directory(dir);
      prune(root, std::string(day), rel_dir);
      json::writer w;
      w.begin_object().key("rel").string(rel_dir.empty() ? candidate : rel_dir + "/" + candidate).end_object();
      return {end_code::ok, w.take()};
    }
  }
  return refused(kWhyExists);
}

answer empty(const root_config& root, std::optional<std::int64_t> older_than_days, std::int64_t now_unix,
             backup::book* book) {
  std::uint64_t files = 0, bytes = 0;
  std::int64_t days = 0, left = 0;
  for (const auto& day : days_of(root)) {
    if (older_than_days) {
      const auto age = days_ago(day, now_unix);
      if (!age || *age < *older_than_days) continue;
    }
    const auto st = io::stat_beneath(root.path, day_rel(day));
    if (!st || !st->is_directory) continue;  // a link in the trash's place: never followed
    const std::string path = path_of(root, day_rel(day));
    // A delete putting something into this day right now: left for the next time.
    if (book && book->claimed_beneath(path)) {
      ++left;
      continue;
    }
    const auto before = io::tree_size(path);
    const bool gone = io::remove_tree(path).has_value();
    const auto after = gone ? io::tree_usage{} : io::tree_size(path);
    const std::uint64_t freed = before.bytes > after.bytes ? before.bytes - after.bytes : 0;
    files += before.files > after.files ? before.files - after.files : 0;
    bytes += freed;
    if (gone) {
      ++days;
    } else {
      ++left;
    }
    if (book && freed != 0) book->removed(root.id, freed);
  }
  json::writer w;
  w.begin_object().key("count").integer(static_cast<std::int64_t>(files)).key("bytes").integer(static_cast<std::int64_t>(bytes));
  w.key("days").integer(days).key("left").integer(left).end_object();
  return {end_code::ok, w.take()};
}

usage size_of(const root_config& root) {
  const auto st = io::stat_beneath(root.path, kTrashFolder);
  if (!st || !st->is_directory) return {};
  const auto u = io::tree_size(path_of(root, kTrashFolder));
  return {u.bytes, u.files};
}

}  // namespace mv::driftwire::serve::trash
