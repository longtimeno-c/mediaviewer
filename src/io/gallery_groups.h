// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The gallery's date groups (#814, docs/design/16 "Gallery"): with Group set to Days, Months
// or Years, the photos of a date-ordered listing fall under a header wherever that key changes,
// and each group starts a row of its own. The hosts (main_mac.mm, main.cpp) and both chromes
// use this for where the headers go and for the arrow keys' rows, so the grid and the keys
// agree. Pure: no I/O, no platform header.
#pragma once

#include "core/calendar.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mv::io {

enum class date_group : std::uint8_t { none = 0, days = 1, months = 2, years = 3 };

[[nodiscard]] constexpr date_group date_group_of(std::int32_t v) noexcept {
  return v >= 1 && v <= 3 ? static_cast<date_group>(v) : date_group::none;
}

// The group an item's day (yyyymmdd; 0 no date) falls in: the day, its month (yyyymm) or its
// year. 0 for no date, which makes a group of its own.
[[nodiscard]] constexpr std::int32_t group_key(calendar::day_key day, date_group g) noexcept {
  if (day <= 0) return 0;
  switch (g) {
    case date_group::days: return day;
    case date_group::months: return day / 100;
    case date_group::years: return day / 10000;
    default: return 0;
  }
}

// Where each group starts, among `keys` (one per shown photo, in grid order): position 0, then
// every position whose key differs from the one before. Empty for no photos.
[[nodiscard]] inline std::vector<std::size_t> section_starts(std::span<const std::int32_t> keys) {
  std::vector<std::size_t> out;
  for (std::size_t i = 0; i < keys.size(); ++i) {
    if (i == 0 || keys[i] != keys[i - 1]) out.push_back(i);
  }
  return out;
}

// One row up (dir < 0) or down (dir > 0) from `pos` in a grid of `count` photos laid out
// `cols` to a row, where each group in `starts` (section_starts; empty: one group) begins a row
// of its own. Down from a short last row lands on its last photo; across a group boundary the
// column is kept as far as the next row has one. `pos` itself at either end.
[[nodiscard]] inline std::size_t step_row(std::size_t pos, int dir, std::size_t cols,
                                          std::span<const std::size_t> starts, std::size_t count) {
  if (count == 0 || pos >= count || dir == 0) return pos;
  if (cols == 0) cols = 1;
  // The group holding pos: [start, end).
  std::size_t g = 0;
  for (std::size_t i = 0; i < starts.size(); ++i) {
    if (starts[i] <= pos) g = i;
  }
  const std::size_t start = starts.empty() ? 0 : starts[g];
  const std::size_t end = starts.empty() || g + 1 >= starts.size() ? count : starts[g + 1];
  const std::size_t local = pos - start, col = local % cols, rows = (end - start - 1) / cols;
  if (dir > 0) {
    if (local / cols < rows) return std::min(start + local + cols, end - 1);
    if (end >= count) return pos;
    const std::size_t next_end = g + 2 < starts.size() ? starts[g + 2] : count;
    return end + std::min(col, next_end - end - 1);
  }
  if (local >= cols) return start + local - cols;
  if (start == 0) return pos;
  const std::size_t prev_start = g >= 1 ? starts[g - 1] : 0;
  const std::size_t last_row = (start - prev_start - 1) / cols * cols;
  return prev_start + std::min(last_row + col, start - prev_start - 1);
}

// `rows` rows at once (a page), one step_row at a time.
[[nodiscard]] inline std::size_t move_rows(std::size_t pos, std::ptrdiff_t rows, std::size_t cols,
                                           std::span<const std::size_t> starts, std::size_t count) {
  const int dir = rows < 0 ? -1 : 1;
  for (std::ptrdiff_t i = 0; i < (rows < 0 ? -rows : rows); ++i) {
    const std::size_t next = step_row(pos, dir, cols, starts, count);
    if (next == pos) break;
    pos = next;
  }
  return pos;
}

}  // namespace mv::io
