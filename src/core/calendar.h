// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Calendar days and THE capture-day accessor (docs/design/17 "Timeline", #814). The Local
// search timeline, the phone's catalogue and the desktop gallery's date groups all take an
// item's day from capture_day, so a change to how capture time is derived flows through one
// place. Header only and pure: no clock, no time zone, no I/O.
#pragma once

#include <cstdint>
#include <optional>

namespace mv::calendar {

// yyyymmdd (20240614). 0 is no day.
using day_key = std::int32_t;

struct civil {
  std::int32_t year = 1970;
  std::uint32_t month = 1;  // 1..12
  std::uint32_t day = 1;    // 1..31
};

namespace detail {
[[nodiscard]] constexpr std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}
}  // namespace detail

// Howard Hinnant's civil_from_days / days_from_civil (public domain), proleptic Gregorian.
[[nodiscard]] constexpr civil civil_from_days(std::int64_t z) noexcept {
  z += 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<std::uint32_t>(z - era * 146097);
  const std::uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
  const std::uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const std::uint32_t mp = (5 * doy + 2) / 153;
  const std::uint32_t d = doy - (153 * mp + 2) / 5 + 1;
  const std::uint32_t m = mp < 10 ? mp + 3 : mp - 9;
  return civil{static_cast<std::int32_t>(y + (m <= 2 ? 1 : 0)), m, d};
}

[[nodiscard]] constexpr std::int64_t days_from_civil(std::int32_t y0, std::uint32_t m, std::uint32_t d) noexcept {
  const std::int64_t y = static_cast<std::int64_t>(y0) - (m <= 2 ? 1 : 0);
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<std::uint32_t>(y - era * 400);
  const std::uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const std::uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

[[nodiscard]] constexpr day_key key_of(const civil& c) noexcept {
  return c.year * 10000 + static_cast<std::int32_t>(c.month * 100 + c.day);
}
[[nodiscard]] constexpr civil civil_of(day_key k) noexcept {
  return civil{k / 10000, static_cast<std::uint32_t>(k / 100 % 100), static_cast<std::uint32_t>(k % 100)};
}

[[nodiscard]] constexpr bool is_leap(std::int32_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

[[nodiscard]] constexpr std::uint32_t days_in_month(std::int32_t y, std::uint32_t m) noexcept {
  constexpr std::uint8_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) return 0;
  return m == 2 && is_leap(y) ? 29u : kDays[m - 1];
}

// True for a real calendar day (not 20230229, not 20240431).
[[nodiscard]] constexpr bool valid(day_key k) noexcept {
  if (k <= 0) return false;
  const civil c = civil_of(k);
  return c.month >= 1 && c.month <= 12 && c.day >= 1 && c.day <= days_in_month(c.year, c.month);
}

// The day of a wall clock read as UTC (floor division: 1969-12-31 23:00 is 19691231).
[[nodiscard]] constexpr day_key day_of_wall(std::int64_t wall) noexcept {
  return key_of(civil_from_days(detail::floor_div(wall, 86400)));
}

// Wall seconds at 00:00 of the day.
[[nodiscard]] constexpr std::int64_t start_of(day_key k) noexcept {
  const civil c = civil_of(k);
  return days_from_civil(c.year, c.month, c.day) * 86400;
}

// Days between two keys (b - a).
[[nodiscard]] constexpr std::int64_t days_between(day_key a, day_key b) noexcept {
  const civil x = civil_of(a), y = civil_of(b);
  return days_from_civil(y.year, y.month, y.day) - days_from_civil(x.year, x.month, x.day);
}

// The earliest and latest capture time believed (wall seconds). Before the first photograph
// (1826) is a camera whose clock was never set (0, or an EXIF date of year 0); later than
// `now_wall` plus a day is one set wrong.
inline constexpr std::int64_t kEarliestWall = -4575744000;  // 1825-01-01

// THE accessor: the day an item was taken, from the one capture-time field the index, the
// phone's catalogue and the host's tag pass expose (a wall clock read as UTC seconds: `taken_at`,
// meta::parse_date_key), or nullopt when there is no trustworthy one: such an item belongs in
// "No date", never on the day it was indexed or its file was modified. `now_wall` (the caller's
// clock as a wall clock, 0: no upper check) bounds the future.
[[nodiscard]] constexpr std::optional<day_key> capture_day(std::optional<std::int64_t> taken_at,
                                                           std::int64_t now_wall = 0) noexcept {
  if (!taken_at) return std::nullopt;
  const std::int64_t t = *taken_at;
  // 0 exactly is a clock that was never set (or a writer's "no date"), not a photo taken at the
  // epoch's first second.
  if (t == 0 || t < kEarliestWall) return std::nullopt;
  if (now_wall != 0 && t > now_wall + 86400) return std::nullopt;
  const day_key k = day_of_wall(t);
  if (k > 99991231) return std::nullopt;
  return k;
}

}  // namespace mv::calendar
