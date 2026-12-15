// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #814: the gallery's date groups (io/gallery_groups.h) and the one capture-day accessor
// (core/calendar.h) the hosts group by.
#include "core/calendar.h"
#include "io/gallery_groups.h"

#include <catch2/catch_test_macros.hpp>

#include <vector>

using mv::io::date_group;

TEST_CASE("gallery groups: keys and where each group starts", "[gallery][timeline]") {
  CHECK(mv::io::group_key(20241214, date_group::days) == 20241214);
  CHECK(mv::io::group_key(20241214, date_group::months) == 202412);
  CHECK(mv::io::group_key(20241214, date_group::years) == 2024);
  CHECK(mv::io::group_key(0, date_group::months) == 0);  // No date: a group of its own
  CHECK(mv::io::date_group_of(2) == date_group::months);
  CHECK(mv::io::date_group_of(9) == date_group::none);

  const std::vector<std::int32_t> keys = {202412, 202412, 202412, 202411, 0, 0};
  CHECK(mv::io::section_starts(keys) == std::vector<std::size_t>{0, 3, 4});
  CHECK(mv::io::section_starts({}).empty());
}

TEST_CASE("gallery groups: rows restart at each group", "[gallery][timeline]") {
  // 4 to a row. Group A: 0..5 (rows 0-3, 4-5), B: 6 (one photo), C: 7..15.
  const std::vector<std::size_t> starts = {0, 6, 7};
  const std::size_t n = 16, cols = 4;
  using mv::io::step_row;
  CHECK(step_row(1, 1, cols, starts, n) == 5);   // down within A, onto its short last row
  CHECK(step_row(3, 1, cols, starts, n) == 5);   // no photo under column 3: A's last
  CHECK(step_row(5, 1, cols, starts, n) == 6);   // down from A's last row: B, column clamped
  CHECK(step_row(6, 1, cols, starts, n) == 7);   // B to C's first row
  CHECK(step_row(4, 1, cols, starts, n) == 6);   // column 0 into B
  CHECK(step_row(9, -1, cols, starts, n) == 6);  // up from C's first row: B's only photo
  CHECK(step_row(6, -1, cols, starts, n) == 4);  // up from B: A's last row, column 0
  CHECK(step_row(12, -1, cols, starts, n) == 8);
  CHECK(step_row(2, -1, cols, starts, n) == 2);  // top row stays
  CHECK(step_row(15, 1, cols, starts, n) == 15);  // bottom stays
  // No groups: the plain grid.
  CHECK(step_row(1, 1, cols, {}, n) == 5);
  CHECK(step_row(10, 1, cols, {}, n) == 14);
  CHECK(step_row(14, 1, cols, {}, n) == 14);  // the last row stays
  CHECK(mv::io::move_rows(0, 3, cols, starts, n) == 7);
  CHECK(mv::io::move_rows(15, -100, cols, starts, n) == 0);
}

TEST_CASE("calendar: the capture-day accessor", "[gallery][timeline]") {
  using mv::calendar::capture_day;
  CHECK(capture_day(std::nullopt) == std::nullopt);
  CHECK(capture_day(0) == std::nullopt);
  CHECK(capture_day(1734134400) == 20241214);           // 2024-12-14 00:00, read as UTC
  CHECK(capture_day(-3600) == 19691231);                // floor, not truncation
  CHECK(capture_day(mv::calendar::kEarliestWall - 1) == std::nullopt);
  CHECK(capture_day(2000000000, 1000000000) == std::nullopt);  // the future
  static_assert(mv::calendar::valid(20240229) && !mv::calendar::valid(20230229));
}
