// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Date browsing (src/addons/ai/timeline.h; docs/design/17 "Timeline", "On this day and trips";
// #814, #815): day buckets across time zones, month ends, leap days and missing dates, the
// roll-ups, On this day, trip clustering and naming. Pure C++: every case runs everywhere.
#include "catch_compat.h"

#include <cmath>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "addons/ai/index_db.h"
#include "addons/ai/query.h"
#include "addons/ai/timeline.h"
#include "import_fixture.h"

namespace tl = mv::ai::timeline;

namespace {

// A wall clock read as UTC, as the index stores `taken_at`.
std::int64_t wall(std::int32_t y, unsigned m, unsigned d, unsigned hh = 12, unsigned mm = 0, unsigned ss = 0) {
  return tl::days_from_civil(y, m, d) * 86400 + hh * 3600 + mm * 60 + ss;
}

tl::item at(std::int64_t id, std::int64_t w, std::int32_t pref = 0) {
  return tl::item{id, tl::capture_day(w), w, pref};
}
tl::item undated(std::int64_t id) { return tl::item{id, std::nullopt, 0, 0}; }

}  // namespace

TEST_CASE("timeline: calendar arithmetic agrees with the query parser", "[timeline]") {
  for (std::int32_t y : {1600, 1899, 1900, 1969, 1970, 2000, 2023, 2024, 2100, 2400}) {
    for (unsigned m = 1; m <= 12; ++m) {
      for (unsigned d = 1; d <= tl::days_in_month(y, m); ++d) {
        const std::int64_t days = tl::days_from_civil(y, m, d);
        REQUIRE(days == mv::ai::query::days_from_civil(y, m, d));
        const tl::civil c = tl::civil_from_days(days);
        REQUIRE(c.year == y);
        REQUIRE(c.month == m);
        REQUIRE(c.day == d);
      }
    }
  }
}

TEST_CASE("timeline: month ends and leap days", "[timeline]") {
  CHECK(tl::days_in_month(2024, 2) == 29);
  CHECK(tl::days_in_month(2023, 2) == 28);
  CHECK(tl::days_in_month(1900, 2) == 28);  // a century is not leap
  CHECK(tl::days_in_month(2000, 2) == 29);  // unless it is a fourth one
  CHECK(tl::days_in_month(2024, 4) == 30);
  CHECK(tl::days_in_month(2024, 12) == 31);
  CHECK(tl::valid(20240229));
  CHECK_FALSE(tl::valid(20230229));
  CHECK_FALSE(tl::valid(20240431));
  CHECK_FALSE(tl::valid(20241301));
  CHECK_FALSE(tl::valid(20240100));
  CHECK_FALSE(tl::valid(0));

  // The last second of a month is that month; the next is the next.
  CHECK(tl::day_of_wall(wall(2024, 1, 31, 23, 59, 59)) == 20240131);
  CHECK(tl::day_of_wall(wall(2024, 1, 31, 23, 59, 59) + 1) == 20240201);
  CHECK(tl::day_of_wall(wall(2024, 2, 29, 0, 0, 0)) == 20240229);
  CHECK(tl::day_of_wall(wall(2024, 2, 29, 23, 59, 59) + 1) == 20240301);
  CHECK(tl::day_of_wall(wall(2023, 12, 31, 23, 59, 59) + 1) == 20240101);
  // Before 1970 the division floors: an hour before the epoch is the 31st.
  CHECK(tl::day_of_wall(-3600) == 19691231);
  CHECK(tl::day_of_wall(-86400) == 19691231);
  CHECK(tl::day_of_wall(-86401) == 19691230);
  CHECK(tl::start_of(20240229) == wall(2024, 2, 29, 0));
  CHECK(tl::days_between(20240228, 20240301) == 2);
  CHECK(tl::days_between(20230228, 20230301) == 1);
}

TEST_CASE("timeline: a capture day does not move with the machine's time zone", "[timeline]") {
  // taken_at is the camera's wall clock read as UTC: 23:30 on the 14th is the 14th wherever this
  // runs. A conversion through local time would move it to the 15th east of Greenwich and keep
  // it west of it; this checks the arithmetic under both.
  const std::int64_t late = wall(2024, 6, 14, 23, 30);
  const std::int64_t early = wall(2024, 6, 15, 0, 30);
  const char* old = std::getenv("TZ");
  const std::string saved = old ? old : "";
  for (const char* zone : {"UTC", "Pacific/Kiritimati", "Pacific/Pago_Pago", "Australia/Lord_Howe", "America/St_Johns"}) {
#ifdef _WIN32
    _putenv_s("TZ", zone);
    _tzset();
#else
    setenv("TZ", zone, 1);
    tzset();
#endif
    CAPTURE(zone);
    CHECK(tl::capture_day(late) == 20240614);
    CHECK(tl::capture_day(early) == 20240615);
  }
#ifdef _WIN32
  _putenv_s("TZ", saved.c_str());
  _tzset();
#else
  if (old) setenv("TZ", saved.c_str(), 1); else unsetenv("TZ");
  tzset();
#endif
}

TEST_CASE("timeline: missing and untrustworthy dates are No date", "[timeline]") {
  CHECK_FALSE(tl::capture_day(std::nullopt));
  CHECK_FALSE(tl::capture_day(0));                     // a clock never set
  CHECK_FALSE(tl::capture_day(wall(1800, 1, 1)));      // before photography
  CHECK(tl::capture_day(wall(1860, 5, 1)) == 18600501);  // an old scan's date is kept
  const std::int64_t now = wall(2026, 12, 14, 9);
  CHECK(tl::capture_day(wall(2026, 12, 15, 9), now) == 20261215);  // ahead of UTC: still fine
  CHECK_FALSE(tl::capture_day(wall(2027, 3, 1), now));             // a clock set years ahead
  CHECK(tl::capture_day(wall(2027, 3, 1)) == 20270301);            // no `now`: no upper check

  std::vector<tl::item> items = {at(1, wall(2024, 6, 14, 9)), undated(2), at(3, wall(2024, 6, 14, 18)),
                                 undated(5), at(4, wall(2024, 6, 13))};
  const tl::buckets b = tl::bucket_days(items);
  CHECK(b.total == 5);
  REQUIRE(b.days.size() == 2);
  CHECK(b.days[0].key == 20240614);
  CHECK(b.days[0].count == 2);
  CHECK(b.days[1].key == 20240613);
  CHECK(b.undated.key == 0);
  CHECK(b.undated.count == 2);
  CHECK(b.undated.cover == 5);  // the newest indexed of them
}

TEST_CASE("timeline: buckets, covers and roll-ups", "[timeline]") {
  std::vector<tl::item> items;
  // 31 January: three items, the middle one (id 11) at 12:00 stands for the day.
  items.push_back(at(10, wall(2024, 1, 31, 8)));
  items.push_back(at(11, wall(2024, 1, 31, 12)));
  items.push_back(at(12, wall(2024, 1, 31, 16)));
  // 1 February: two items, one rated: it stands for the day although it is not in the middle.
  items.push_back(at(20, wall(2024, 2, 1, 7)));
  items.push_back(at(21, wall(2024, 2, 1, 22), 5));
  // 29 February.
  items.push_back(at(30, wall(2024, 2, 29, 10)));
  // A year earlier.
  items.push_back(at(40, wall(2023, 12, 31, 23, 59, 59)));
  const tl::buckets b = tl::bucket_days(items);
  REQUIRE(b.days.size() == 4);
  CHECK(b.days[0].key == 20240229);
  CHECK(b.days[1].key == 20240201);
  CHECK(b.days[1].cover == 21);
  CHECK(b.days[2].key == 20240131);
  CHECK(b.days[2].cover == 11);
  CHECK(b.days[2].count == 3);
  CHECK(b.days[2].newest == wall(2024, 1, 31, 16));
  CHECK(b.days[3].key == 20231231);
  CHECK(b.undated.count == 0);
  CHECK(b.undated.cover == 0);

  const auto months = tl::months_of(b.days);
  REQUIRE(months.size() == 3);
  CHECK(months[0].key == 202402);
  CHECK(months[0].count == 3);
  CHECK(months[0].cover == 21);  // the busiest day's cover (1 February, two items)
  CHECK(months[1].key == 202401);
  CHECK(months[1].count == 3);
  CHECK(months[1].cover == 11);
  CHECK(months[2].key == 202312);
  const auto years = tl::years_of(b.days);
  REQUIRE(years.size() == 2);
  CHECK(years[0].key == 2024);
  CHECK(years[0].count == 6);
  CHECK(years[0].cover == 11);  // 31 January has the most
  CHECK(years[1].key == 2023);
  CHECK(years[1].count == 1);
}

// #833: a picture blurred for sensitive content stands for its day (and so its month, year and
// memory) only when nothing else is there, whatever else it has going for it.
TEST_CASE("timeline: a sensitive picture is a cover only when its day has nothing else", "[timeline][sensitive]") {
  std::vector<tl::item> items;
  // 31 January: the middle one, rated, is blurred: the next best stands for the day.
  items.push_back(at(10, wall(2024, 1, 31, 8)));
  items.push_back(at(11, wall(2024, 1, 31, 12), 10 + tl::kSensitivePreference));
  items.push_back(at(12, wall(2024, 1, 31, 16)));
  // 1 February: only a blurred one: it is the cover (the tile blurs it).
  items.push_back(at(20, wall(2024, 2, 1, 7), tl::kSensitivePreference));
  // No date: a blurred one and a plain one.
  items.push_back(tl::item{30, std::nullopt, 0, 1 + tl::kSensitivePreference});
  items.push_back(undated(31));
  const tl::buckets b = tl::bucket_days(items);
  REQUIRE(b.days.size() == 2);
  CHECK(b.days[0].key == 20240201);
  CHECK(b.days[0].cover == 20);
  CHECK(b.days[1].key == 20240131);
  CHECK(b.days[1].cover != 11);
  CHECK((b.days[1].cover == 10 || b.days[1].cover == 12));
  CHECK(b.undated.cover == 31);
  // A month's cover is its busiest day's: the plain one.
  const auto months = tl::months_of(b.days);
  REQUIRE(months.size() == 2);
  CHECK(months[1].cover == b.days[1].cover);
  // On this day takes the day's cover too.
  const auto otd = tl::on_this_day(b.days, 20250131);
  REQUIRE(otd.size() == 1);
  CHECK(otd[0].cover != 11);
}

TEST_CASE("timeline: buckets stay fast and exact over a large library", "[timeline]") {
  std::vector<tl::item> items;
  const std::int64_t start = wall(2014, 1, 1, 0);
  for (std::int64_t i = 0; i < 25000; ++i) items.push_back(at(i + 1, start + i * 13001));
  for (std::int64_t i = 0; i < 500; ++i) items.push_back(undated(100000 + i));
  const tl::buckets b = tl::bucket_days(items);
  std::uint32_t sum = b.undated.count;
  for (const auto& d : b.days) sum += d.count;
  CHECK(sum == items.size());
  CHECK(b.undated.count == 500);
  std::uint32_t month_sum = 0;
  for (const auto& m : tl::months_of(b.days)) month_sum += m.count;
  CHECK(month_sum == 25000);
}

TEST_CASE("timeline: on this day", "[timeline]") {
  const std::vector<tl::bucket> days = {
      {20261214, 4, 1, 0}, {20251214, 2, 2, 0}, {20251213, 9, 3, 0}, {20231214, 5, 4, 0},
      {20240229, 3, 5, 0}, {20240228, 1, 6, 0}, {20200229, 2, 7, 0}, {20190228, 1, 8, 0},
  };
  const auto dec = tl::on_this_day(days, 20261214);
  REQUIRE(dec.size() == 2);  // not today itself, not the 13th
  CHECK(dec[0].key == 20251214);
  CHECK(dec[1].key == 20231214);

  // 28 February 2025 (no 29th): the 28ths and the 29ths of leap years.
  const auto feb = tl::on_this_day(days, 20250228);
  REQUIRE(feb.size() == 4);
  CHECK(feb[0].key == 20240229);
  CHECK(feb[1].key == 20240228);
  CHECK(feb[2].key == 20200229);
  CHECK(feb[3].key == 20190228);

  // 29 February 2028: only the 29ths.
  const auto leap = tl::on_this_day(days, 20280229);
  REQUIRE(leap.size() == 2);
  CHECK(leap[0].key == 20240229);
  CHECK(leap[1].key == 20200229);

  // 28 February of a leap year: the 28ths only (the 29th is tomorrow).
  const auto feb28 = tl::on_this_day(days, 20280228);
  REQUIRE(feb28.size() == 2);
  CHECK(feb28[0].key == 20240228);

  CHECK(tl::on_this_day(days, 20230229).empty());  // not a day
}

namespace {

// Bristol, and a week in Lisbon, a day trip to Bath (20 km), a weekend in Edinburgh.
constexpr double kHomeLat = 51.4545, kHomeLon = -2.5879;

void add(std::vector<tl::located>& v, tl::day_key d, double lat, double lon, int n = 3) {
  for (int i = 0; i < n; ++i) v.push_back(tl::located{d, lat + i * 0.001, lon + i * 0.001});
}

std::vector<tl::located> a_year() {
  std::vector<tl::located> v;
  // At home most days of 2024 (every other day from January to November).
  for (std::int64_t day = tl::days_from_civil(2024, 1, 1); day < tl::days_from_civil(2024, 11, 30); day += 2) {
    const tl::day_key k = tl::key_of(tl::civil_from_days(day));
    if (k >= 20240601 && k <= 20240610) continue;  // away
    if (k >= 20240913 && k <= 20240916) continue;
    add(v, k, kHomeLat, kHomeLon);
  }
  // Lisbon 1–7 June with a quiet day (the 4th) and Sintra (25 km) on the 6th.
  for (tl::day_key k : {20240601, 20240602, 20240603, 20240605, 20240607}) add(v, k, 38.7223, -9.1393);
  add(v, 20240606, 38.8029, -9.3817);
  // A day trip to Bath: too near to be away.
  add(v, 20240620, 51.3811, -2.3590);
  // Edinburgh, 13–15 September.
  for (tl::day_key k : {20240913, 20240914, 20240915}) add(v, k, 55.9533, -3.1883);
  // One day in Paris, alone: shorter than a trip.
  add(v, 20241020, 48.8566, 2.3522);
  // No fix: (0, 0) is ignored.
  add(v, 20241021, 0, 0);
  return v;
}

}  // namespace

TEST_CASE("trips: home is where most days are, trips are runs of days away", "[timeline][trips]") {
  const auto r = tl::find_trips(a_year());
  REQUIRE_FALSE(r.homes.empty());
  CHECK(tl::distance_km(r.homes[0].lat, r.homes[0].lon, kHomeLat, kHomeLon) < 5);
  REQUIRE(r.trips.size() == 2);
  // Newest first.
  CHECK(r.trips[0].first == 20240913);
  CHECK(r.trips[0].last == 20240915);
  CHECK(r.trips[0].away_days == 3);
  CHECK(r.trips[1].first == 20240601);
  CHECK(r.trips[1].last == 20240607);  // the quiet 4th does not break it
  CHECK(r.trips[1].away_days == 6);
  CHECK(r.trips[1].located == 18);
  CHECK(tl::distance_km(r.trips[1].lat, r.trips[1].lon, 38.7223, -9.1393) < 30);
}

TEST_CASE("trips: gaps, distances and a home day end a trip", "[timeline][trips]") {
  std::vector<tl::located> v;
  for (int i = 0; i < 40; ++i) add(v, tl::key_of(tl::civil_from_days(tl::days_from_civil(2023, 1, 1) + i * 3)), kHomeLat, kHomeLon);
  // Rome on the 1st and 2nd of May, then four quiet days, then Rome again: two trips.
  add(v, 20230501, 41.9028, 12.4964);
  add(v, 20230502, 41.9028, 12.4964);
  add(v, 20230507, 41.9028, 12.4964);
  add(v, 20230508, 41.9028, 12.4964);
  // Oslo the 1st and 2nd of July, then two quiet days, then Athens (2,600 km): two trips.
  add(v, 20230701, 59.9139, 10.7522);
  add(v, 20230702, 59.9139, 10.7522);
  add(v, 20230705, 37.9838, 23.7275);
  add(v, 20230706, 37.9838, 23.7275);
  // A road trip: consecutive days far apart stay one trip.
  add(v, 20230810, 48.8566, 2.3522);
  add(v, 20230811, 45.7640, 4.8357);
  add(v, 20230812, 43.2965, 5.3698);
  // Madrid, home for a day in the middle, Madrid: two trips.
  add(v, 20230901, 40.4168, -3.7038);
  add(v, 20230902, 40.4168, -3.7038);
  add(v, 20230903, kHomeLat, kHomeLon);
  add(v, 20230904, 40.4168, -3.7038);
  add(v, 20230905, 40.4168, -3.7038);
  const auto r = tl::find_trips(v);
  std::vector<std::pair<tl::day_key, tl::day_key>> got;
  for (const auto& t : r.trips) got.emplace_back(t.first, t.last);
  const std::vector<std::pair<tl::day_key, tl::day_key>> want = {
      {20230904, 20230905}, {20230901, 20230902}, {20230810, 20230812}, {20230705, 20230706},
      {20230701, 20230702}, {20230507, 20230508}, {20230501, 20230502},
  };
  CHECK(got == want);
}

TEST_CASE("trips: a second home, too little to tell, and bad fixes", "[timeline][trips]") {
  // Weekdays in London, weekends in Bristol: both are home, nothing is a trip.
  std::vector<tl::located> v;
  for (int w = 0; w < 30; ++w) {
    const std::int64_t monday = tl::days_from_civil(2022, 1, 3) + w * 7;
    for (int d = 0; d < 5; ++d) add(v, tl::key_of(tl::civil_from_days(monday + d)), 51.5072, -0.1276, 1);
    for (int d = 5; d < 7; ++d) add(v, tl::key_of(tl::civil_from_days(monday + d)), kHomeLat, kHomeLon, 1);
  }
  const auto r = tl::find_trips(v);
  CHECK(r.homes.size() == 2);
  CHECK(r.trips.empty());

  // One day of located items: no home, no trips.
  std::vector<tl::located> one;
  add(one, 20240101, 10, 10);
  CHECK(tl::find_trips(one).homes.empty());
  CHECK(tl::find_trips(one).trips.empty());
  CHECK(tl::find_trips({}).trips.empty());

  // Fixes that are not positions are skipped, not crashed on.
  std::vector<tl::located> bad = {{20240101, 91, 0}, {20240101, 0, 181}, {20240101, 0, 0}, {20230229, 10, 10}};
  CHECK(tl::find_trips(bad).homes.empty());
}

TEST_CASE("trips: names from place labels", "[timeline][trips]") {
  using L = std::vector<std::string>;
  CHECK(tl::trip_name(L{}).empty());
  CHECK(tl::trip_name(L{"", ""}).empty());
  CHECK(tl::trip_name(L{"Lisbon, Lisbon, Portugal", "Lisbon, Lisbon, Portugal", "Sintra, Lisbon, Portugal"}) ==
        "Lisbon");
  // No town most share: the region.
  CHECK(tl::trip_name(L{"Lisbon, Lisbon, Portugal", "Sintra, Lisbon, Portugal", "Cascais, Lisbon, Portugal"}) ==
        "Lisbon");
  CHECK(tl::trip_name(L{"Porto, Porto, Portugal", "Lisbon, Lisbon, Portugal", "Faro, Faro, Portugal"}) ==
        "Portugal");
  CHECK(tl::trip_name(L{"Porto, Porto, Portugal", "Porto, Porto, Portugal", "Vigo, Galicia, Spain",
                        "Ourense, Galicia, Spain", "Lugo, Galicia, Spain"}) == "Spain and Portugal");
  CHECK(tl::trip_name(L{"Paris, Île-de-France, France", "Paris, Île-de-France, France", "Geneva, Geneva, Switzerland",
                        "Milan, Lombardy, Italy"}) == "France and 2 more");
  // Away from towns Places writes "Region, Country".
  CHECK(tl::trip_name(L{"Highland, United Kingdom", "Highland, United Kingdom", ""}) == "Highland");
  CHECK(tl::trip_name(L{"Iceland"}) == "Iceland");
}

TEST_CASE("suggested collections: stable ids, On this day then trips", "[timeline][trips]") {
  using tl::collection_kind;
  // Albums' id (src/album/album.h's formula; values worked out from it independently).
  CHECK(tl::suggestion_id(collection_kind::on_this_day, 20241214, 20241214) == "bb07479a467b4e2cef67c305dfae7069");
  CHECK(tl::place_cell(tl::place_point{38.72, -9.14}) == "38,-10");
  CHECK(tl::suggestion_id(collection_kind::trip, 20250501, 20250507, tl::place_point{38.72, -9.14}) ==
        "310faff3b8e126955344275390713216");
  CHECK(tl::suggestion_id(collection_kind::trip, 20250501, 20250507) !=
        tl::suggestion_id(collection_kind::trip, 20250501, 20250507, tl::place_point{38.72, -9.14}));
  // Small moves of the median inside its degree cell keep the id.
  CHECK(tl::suggestion_id(collection_kind::trip, 20250501, 20250507, tl::place_point{38.1, -9.9}) ==
        tl::suggestion_id(collection_kind::trip, 20250501, 20250507, tl::place_point{38.9, -9.01}));

  const auto r = tl::find_trips(a_year());
  REQUIRE(r.trips.size() == 2);
  std::vector<tl::bucket> days = {{20231214, 4, 7, 0}, {20240603, 10, 11, 0}, {20240604, 30, 12, 0},
                                  {20240914, 5, 13, 0}, {20241214, 1, 9, 0}};
  const std::vector<std::string> names = {"Vienna", ""};
  const auto got = tl::suggest(days, 20251214, r.trips, names);
  REQUIRE(got.size() == 4);
  CHECK(got[0].id == tl::suggestion_id(collection_kind::on_this_day, 20241214, 20241214));  // newest first
  CHECK(got[1].id == tl::suggestion_id(collection_kind::on_this_day, 20231214, 20231214));
  CHECK(got[1].cover == 7);
  CHECK(got[2].kind == collection_kind::trip);
  CHECK(got[2].name == "Vienna");
  CHECK(got[2].count == 5);
  CHECK(got[3].name.empty());
  CHECK(got[3].count == 40);
  CHECK(got[3].cover == 12);  // the busiest day's
  REQUIRE(got[3].place);
  CHECK(got[3].id == tl::suggestion_id(collection_kind::trip, 20240601, 20240607, got[3].place));
  // Worked out again: the same ids.
  const auto again = tl::suggest(days, 20251214, tl::find_trips(a_year()).trips, names);
  for (std::size_t i = 0; i < got.size(); ++i) CHECK(again[i].id == got[i].id);
}

TEST_CASE("timeline: day range requests", "[timeline]") {
  const auto r = tl::parse_ranges("20240601-20240630,20230614,none");
  REQUIRE(r);
  REQUIRE(r->ranges.size() == 2);
  CHECK(r->undated);
  CHECK(r->contains(20240615));
  CHECK(r->contains(20230614));
  CHECK_FALSE(r->contains(20230615));
  CHECK(r->contains(std::nullopt));
  CHECK_FALSE(tl::parse_ranges("20240601")->contains(std::nullopt));
  CHECK_FALSE(tl::parse_ranges(""));
  CHECK_FALSE(tl::parse_ranges("20240631"));
  CHECK_FALSE(tl::parse_ranges("20240602-20240601"));
  CHECK_FALSE(tl::parse_ranges("20240601,"));
  CHECK_FALSE(tl::parse_ranges("2024-06-01"));
  CHECK_FALSE(tl::parse_ranges("x"));
}

// The index side (#814): dated_assets walks the capture-time index newest first, photos and
// clips only, undated last, with ratings and positions; SQLite plans it on assets_taken.
TEST_CASE("index_db: dated assets come from the capture-time index", "[timeline][ai]") {
  mv::test::scratch_dir dir{"ai-timeline"};
  const std::string path = mv::test::utf8(dir / "index.db");
  auto d = mv::ai::index_db::open(path);
  REQUIRE(d);
  auto root = (*d)->add_root("/library", true);
  REQUIRE(root);
  const std::vector<mv::ai::index_db::seen_file> files = {{"/library/a.jpg", 1, 100, mv::ai::asset_kind::photo},
                                                          {"/library/b.mp4", 1, 100, mv::ai::asset_kind::video},
                                                          {"/library/c.jpg", 1, 100, mv::ai::asset_kind::photo},
                                                          {"/library/d.mp3", 1, 100, mv::ai::asset_kind::audio}};
  auto ups = (*d)->see_assets(*root, files, (*d)->next_generation());
  REQUIRE(ups);
  std::vector<mv::ai::asset_tags> tags(4);
  for (int i = 0; i < 4; ++i) {
    tags[i].id = (*ups)[i].id;
    tags[i].mtime = 1;
    tags[i].size = 100;
  }
  tags[0].taken_at = wall(2024, 6, 14, 9);
  tags[0].rating = 4;
  tags[0].has_where = true;
  tags[0].lat = 38.72;
  tags[0].lon = -9.14;
  tags[1].taken_at = wall(2025, 1, 2, 9);
  tags[3].taken_at = wall(2025, 1, 3, 9);  // audio: never on the timeline
  REQUIRE((*d)->commit_tags(tags));
  auto rows = (*d)->dated_assets();
  REQUIRE(rows);
  REQUIRE(rows->size() == 3);
  CHECK((*rows)[0].id == (*ups)[1].id);
  CHECK((*rows)[0].kind == 2);
  CHECK((*rows)[1].id == (*ups)[0].id);
  CHECK((*rows)[1].rating == 4);
  REQUIRE((*rows)[1].lat);
  CHECK(std::abs(*(*rows)[1].lat - 38.72) < 1e-9);
  CHECK((*rows)[2].id == (*ups)[2].id);  // no date: last
  CHECK_FALSE((*rows)[2].taken_at);
  CHECK_FALSE(tl::capture_day((*rows)[2].taken_at));

  sqlite3* db = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* q = nullptr;
  REQUIRE(sqlite3_prepare_v2(db,
                             "EXPLAIN QUERY PLAN SELECT id, taken_at, kind, rating, lat, lon FROM assets"
                             " WHERE kind IN (1, 2) ORDER BY taken_at DESC, id DESC",
                             -1, &q, nullptr) == SQLITE_OK);
  std::string plan;
  while (sqlite3_step(q) == SQLITE_ROW) plan += reinterpret_cast<const char*>(sqlite3_column_text(q, 3)) + std::string("\n");
  sqlite3_finalize(q);
  sqlite3_close(db);
  CAPTURE(plan);
  CHECK(plan.find("assets_taken") != std::string::npos);
}
