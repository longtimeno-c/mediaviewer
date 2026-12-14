// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Date browsing over the index (docs/design/17 "Timeline", "On this day and trips"; issues #814,
// #815): items grouped by the calendar day they were taken, rolled up to months and years, the
// same day in earlier years, and trips (runs of days away from home). Pure C++ over facts the
// caller reads: the desktop engine from index.db, the phone from its catalogue. Nothing here
// reads a file, the clock or the network.
//
// Days are the capture time's own calendar: `taken_at` is the camera's wall clock read as UTC, so
// its day is plain arithmetic, the same on every machine whatever its time zone. Only "today"
// (On this day) is the caller's local calendar.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mv::ai::timeline {

// yyyymmdd (20240614). 0 is no day.
using day_key = std::int32_t;

struct civil {
  std::int32_t year = 1970;
  std::uint32_t month = 1;  // 1..12
  std::uint32_t day = 1;    // 1..31
};

[[nodiscard]] civil civil_from_days(std::int64_t days_since_epoch) noexcept;
[[nodiscard]] std::int64_t days_from_civil(std::int32_t y, std::uint32_t m, std::uint32_t d) noexcept;
[[nodiscard]] constexpr day_key key_of(const civil& c) noexcept {
  return c.year * 10000 + static_cast<std::int32_t>(c.month * 100 + c.day);
}
[[nodiscard]] constexpr civil civil_of(day_key k) noexcept {
  return civil{k / 10000, static_cast<std::uint32_t>(k / 100 % 100), static_cast<std::uint32_t>(k % 100)};
}
[[nodiscard]] bool is_leap(std::int32_t year) noexcept;
[[nodiscard]] std::uint32_t days_in_month(std::int32_t year, std::uint32_t month) noexcept;
// True for a real calendar day (not 20230229, not 20240431).
[[nodiscard]] bool valid(day_key k) noexcept;
// The day of a wall clock read as UTC (floor division: 1969-12-31 23:00 is 19691231).
[[nodiscard]] day_key day_of_wall(std::int64_t wall_seconds) noexcept;
// Wall seconds at 00:00 of the day.
[[nodiscard]] std::int64_t start_of(day_key k) noexcept;
// Days between two keys (b - a).
[[nodiscard]] std::int64_t days_between(day_key a, day_key b) noexcept;

// The earliest and latest capture time believed (wall seconds). Before the first photograph
// (1826) is a camera whose clock was never set (0, or an EXIF date of year 0); later than
// `now_wall` plus a day is one set wrong.
inline constexpr std::int64_t kEarliestWall = -4575744000;  // 1825-01-01

// THE accessor (docs/design/17 "Timeline"): the day an item was taken, from the one capture-time
// field the index and the phone's catalogue expose (`taken_at`), or nullopt when there is no
// trustworthy one: such an item belongs in "No date", never on the day it was indexed or its
// file was modified. `now_wall` (the caller's clock as a wall clock, 0: no upper check) bounds
// the future. Everything in this file and its callers groups by what this returns, so a change
// to how capture time is derived flows through here.
[[nodiscard]] std::optional<day_key> capture_day(std::optional<std::int64_t> taken_at, std::int64_t now_wall = 0) noexcept;

// ---- buckets ---------------------------------------------------------------------------

struct item {
  std::int64_t id = 0;
  std::optional<day_key> day;  // capture_day's answer
  std::int64_t wall = 0;       // its capture time (orders a day's items; 0 without a day)
  // Which item stands for its bucket: higher first (a rating, a photo over a clip), then the
  // one nearest the bucket's middle in time.
  std::int32_t preference = 0;
};

struct bucket {
  std::int32_t key = 0;     // yyyymmdd, yyyymm or yyyy; 0: No date
  std::uint32_t count = 0;
  std::int64_t cover = 0;   // the representative item's id
  std::int64_t newest = 0;  // the newest item's wall time (0: No date)
};

struct buckets {
  std::vector<bucket> days;  // newest first
  bucket undated;            // key 0; count 0 when every item has a day
  std::uint32_t total = 0;
};

// One pass over the items in any order. O(n log n).
[[nodiscard]] buckets bucket_days(std::span<const item> items);
// The days rolled up into months (yyyymm) and years (yyyy), newest first. A roll-up's cover is
// the cover of its busiest day (ties: the newer day).
[[nodiscard]] std::vector<bucket> months_of(std::span<const bucket> days);
[[nodiscard]] std::vector<bucket> years_of(std::span<const bucket> days);

// ---- on this day -----------------------------------------------------------------------

// The days in `days` that fall on today's month and day in an earlier year, newest year first.
// On 28 February of a year without a 29th, the 29ths of earlier leap years count too; on a 29th
// only the 29ths do.
[[nodiscard]] std::vector<bucket> on_this_day(std::span<const bucket> days, day_key today);

// ---- trips -----------------------------------------------------------------------------

struct located {
  day_key day = 0;
  double lat = 0, lon = 0;
};

struct trip_options {
  double home_cell_deg = 0.5;    // the grid home is counted on (~55 km north to south)
  double home_share = 0.2;       // another cell with this share of located days is home too
  double away_km = 80;           // a day this far from every home is away
  double join_km = 500;          // away days with a quiet day between join only this close
  std::int32_t max_gap_days = 2; // days with no located item a trip may span (a home day ends it)
  std::int32_t min_days = 2;     // a trip spans at least this many days
  std::uint32_t min_located = 3; // and has at least this many located items
};

struct home {
  double lat = 0, lon = 0;
  std::uint32_t days = 0;
};

struct trip {
  day_key first = 0, last = 0;  // inclusive
  std::uint32_t away_days = 0;  // days with a located item away
  std::uint32_t located = 0;
  double lat = 0, lon = 0;      // the median of its away days
};

struct trips_result {
  std::vector<home> homes;  // busiest first; empty: too little located to tell
  std::vector<trip> trips;  // newest first
};

// Home is where the most days were spent (counted on a grid by days, so one holiday's thousand
// photos do not make it home); a day is away when its median position is `away_km` from every
// home; trips are runs of away days, broken by a home day or a gap longer than `max_gap_days`.
[[nodiscard]] trips_result find_trips(std::span<const located> items, const trip_options& o = {});

// Great-circle distance in km.
[[nodiscard]] double distance_km(double lat1, double lon1, double lat2, double lon2) noexcept;

// A trip's name from its items' place labels ("Town, Region, Country", as Places writes them; ""
// for one with none): within one country, the town most (three in five) share, else such a
// region, else the country; across two, "A and B" (busier first); more, "A and N more". "" when no label says
// anything (the chrome then names the trip by its dates alone).
[[nodiscard]] std::string trip_name(std::span<const std::string> labels);

// ---- suggested collections ---------------------------------------------------------------

// Owner, 2026-12-14: trips and On this day are suggested collections of the one collection type
// that albums owns (docs/plans/albums.md §8). Until that type lands, they reach it through this
// one narrow accessor, so the swap is mechanical. Items are the day range (timeline_items_json /
// MV_MOBILE_SCOPE_DAYS); kept and dismissed state is the albums store's, not ours.
enum class collection_kind : std::uint8_t { on_this_day = 1, trip = 2 };
[[nodiscard]] std::string_view kind_name(collection_kind k) noexcept;  // "on-this-day", "trip"

struct place_point {
  double lat = 0, lon = 0;
};

// A trip's place as the collection keys it: its median floored to whole degrees, "38,-10".
[[nodiscard]] std::string place_cell(place_point p);

// The suggestion's stable id, the same however often it is worked out again (never a row
// number), so "Keep as album" and "don't suggest again" hold. It is albums' own id,
// mv::album::suggestion_id (src/album/album.h, #819), computed here by the formula that header
// documents until that code is on main: two FNV-1a 64-bit hashes (offset bases
// 0xcbf29ce484222325 and 0x84222325cbf29ce4, prime 0x100000001b3) of
//   "mv.collection.v1|<kind>|<first>|<last>|<place>|"   (no people)
// as 32 lowercase hex. On this day: first = last = the earlier day, place "". A trip: its days
// and place_cell ("" with no place). The trip's name is not part of it, so a renamed place never
// brings a dismissed trip back.
[[nodiscard]] std::string suggestion_id(collection_kind k, day_key first, day_key last,
                                        std::optional<place_point> place = std::nullopt);

struct suggested {
  std::string id;            // suggestion_id
  collection_kind kind = collection_kind::on_this_day;
  day_key first = 0, last = 0;  // inclusive
  std::string name;          // a trip's place name; "" names it by its dates
  std::optional<place_point> place;
  std::int64_t cover = 0;
  std::uint32_t count = 0;
};

// On this day (newest year first), then trips (newest first), as suggestions. `days` are the
// library's day buckets, `trips` find_trips' result and `names` one title per trip ("" none).
[[nodiscard]] std::vector<suggested> suggest(std::span<const bucket> days, day_key today,
                                             std::span<const trip> trips, std::span<const std::string> names);

// ---- requests --------------------------------------------------------------------------

// Day ranges as the chromes and the phone write them: "20240601-20240630,20230614" (a single day
// stands for itself), or "none" for the No date bucket. Ranges are inclusive. Empty or malformed
// text gives nullopt.
struct day_ranges {
  std::vector<std::pair<day_key, day_key>> ranges;
  bool undated = false;
  [[nodiscard]] bool contains(std::optional<day_key> d) const noexcept;
};
[[nodiscard]] std::optional<day_ranges> parse_ranges(std::string_view text);

}  // namespace mv::ai::timeline
