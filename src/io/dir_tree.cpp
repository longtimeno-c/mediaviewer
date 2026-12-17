// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Portable half of multi-folder browsing (docs/design/10 PR 26): natural ordering,
// housekeeping filter, folder summaries. The directory scan itself is the
// platform primitive scan_subdirs() (dir_win.cpp / dir_mac.cpp).
#include <algorithm>
#include <cstddef>
#include <utility>

#include "io/dir.h"

namespace mv::io {
namespace {

char fold(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

bool iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (fold(a[i]) != fold(b[i])) return false;
  }
  return true;
}

struct cover_walk {
  bool found = false;
  bool stopped_early = false;
};

// Walks `dir` for a first media file, then each child in natural order.
// `visits` is shared across the whole walk. `stopped_early` means a child
// existed that this budget did not open, so "no photo" is not a finished answer.
cover_walk find_cover(std::string_view dir, int depth_left, int& visits, dir_entry& out) {
  if (visits <= 0) return {false, true};
  --visits;
  if (auto files = list_still_files(dir); !files) return {false, true};
  else if (!files.value().empty()) {
    out = std::move(files.value().front());
    return {true, false};
  }
  auto subs = list_subfolders(dir);
  if (!subs) return {false, true};
  if (subs.value().empty()) return {false, false};
  if (depth_left <= 0) return {false, true};
  for (const subdir_entry& sub : subs.value()) {
    const cover_walk step = find_cover(sub.path_utf8, depth_left - 1, visits, out);
    if (step.found || step.stopped_early) return step;
  }
  return {false, false};
}

}  // namespace

bool less_natural(std::string_view a, std::string_view b) noexcept {
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (is_digit(a[i]) && is_digit(b[j])) {
      std::size_t ie = i, je = j;
      while (ie < a.size() && is_digit(a[ie])) ++ie;
      while (je < b.size() && is_digit(b[je])) ++je;
      // Compare by value: strip leading zeros, then length, then digits.
      std::size_t is = i, js = j;
      while (is + 1 < ie && a[is] == '0') ++is;
      while (js + 1 < je && b[js] == '0') ++js;
      const std::size_t la = ie - is, lb = je - js;
      if (la != lb) return la < lb;
      for (std::size_t k = 0; k < la; ++k) {
        if (a[is + k] != b[js + k]) return a[is + k] < b[js + k];
      }
      // Equal value: fewer leading zeros first, so the order stays total.
      if ((is - i) != (js - j)) return (is - i) < (js - j);
      i = ie;
      j = je;
      continue;
    }
    const char ca = fold(a[i]), cb = fold(b[j]);
    if (ca != cb) return ca < cb;
    ++i;
    ++j;
  }
  if ((a.size() - i) != (b.size() - j)) return (a.size() - i) < (b.size() - j);
  // Case-only differences: keep the order total and stable.
  return a < b;
}

bool is_housekeeping_dir(std::string_view name) noexcept {
  if (name.empty()) return true;
  if (name.front() == '.' || name.front() == '@' || name.front() == '#') return true;
  return iequals(name, "$RECYCLE.BIN") || iequals(name, "System Volume Information") ||
         iequals(name, "lost+found") || iequals(name, "Thumbs") || iequals(name, "__MACOSX");
}

result<std::vector<subdir_entry>> list_subfolders(std::string_view utf8_dir) {
  auto scanned = scan_subdirs(utf8_dir);
  if (!scanned) return scanned;
  std::vector<subdir_entry> out = std::move(scanned).value();
  std::erase_if(out, [](const subdir_entry& e) { return is_housekeeping_dir(e.name_utf8); });
  std::sort(out.begin(), out.end(), [](const subdir_entry& a, const subdir_entry& b) {
    return less_natural(a.name_utf8, b.name_utf8);
  });
  return out;
}

result<folder_summary> summarize_dir(std::string_view utf8_dir, int max_depth, int max_visits) {
  if (utf8_dir.empty()) return err(status::invalid_arg);
  std::vector<dir_entry> others;
  auto files = list_still_files(utf8_dir, &others);
  if (!files) return err(files.error());
  auto subs = list_subfolders(utf8_dir);
  if (!subs) return err(subs.error());

  folder_summary out;
  out.has_other_files = !others.empty();
  std::vector<dir_entry>& own = files.value();
  out.media_count = static_cast<std::uint32_t>(own.size());
  out.subdir_count = static_cast<std::uint32_t>(subs.value().size());
  if (!own.empty()) {
    // Spread across the listing: 0, n/3, 2n/3 (distinct for any n >= 3).
    const std::size_t n = own.size();
    const std::size_t k = std::min(n, kFolderCovers);
    out.covers.reserve(k);
    for (std::size_t i = 0; i < k; ++i) out.covers.push_back(std::move(own[i * n / k]));
    out.has_cover = true;
    out.cover = out.covers.front();
    return out;
  }
  int visits = max_visits;
  for (const subdir_entry& sub : subs.value()) {
    dir_entry found;
    const cover_walk step = find_cover(sub.path_utf8, max_depth - 1, visits, found);
    if (step.found) {
      out.covers.push_back(std::move(found));
      if (out.covers.size() == kFolderCovers) break;
      continue;
    }
    if (step.stopped_early) {
      // With a cover in hand the answer is already "photos inside"; only a
      // walk that found nothing is unfinished.
      if (out.covers.empty()) out.search_incomplete = true;
      break;
    }
  }
  if (!out.covers.empty()) {
    out.has_cover = true;
    out.photos_inside = true;
    out.cover = out.covers.front();
  }
  return out;
}

}  // namespace mv::io
