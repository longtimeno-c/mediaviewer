// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/timeline.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <unordered_map>

namespace mv::ai::timeline {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

// The item nearest the middle of a bucket's time span, among those it prefers most.
struct cover_pick {
  std::int64_t id = 0;
  std::int32_t preference = 0;
  std::int64_t wall = 0;
  bool set = false;
};

}  // namespace

// Howard Hinnant's civil_from_days / days_from_civil (public domain), proleptic Gregorian.
civil civil_from_days(std::int64_t z) noexcept {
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

std::int64_t days_from_civil(std::int32_t y0, std::uint32_t m, std::uint32_t d) noexcept {
  const std::int64_t y = static_cast<std::int64_t>(y0) - (m <= 2 ? 1 : 0);
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<std::uint32_t>(y - era * 400);
  const std::uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const std::uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool is_leap(std::int32_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

std::uint32_t days_in_month(std::int32_t y, std::uint32_t m) noexcept {
  static constexpr std::uint8_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m < 1 || m > 12) return 0;
  return m == 2 && is_leap(y) ? 29u : kDays[m - 1];
}

bool valid(day_key k) noexcept {
  if (k <= 0) return false;
  const civil c = civil_of(k);
  return c.month >= 1 && c.month <= 12 && c.day >= 1 && c.day <= days_in_month(c.year, c.month);
}

day_key day_of_wall(std::int64_t wall) noexcept { return key_of(civil_from_days(floor_div(wall, 86400))); }

std::int64_t start_of(day_key k) noexcept {
  const civil c = civil_of(k);
  return days_from_civil(c.year, c.month, c.day) * 86400;
}

std::int64_t days_between(day_key a, day_key b) noexcept {
  const civil x = civil_of(a), y = civil_of(b);
  return days_from_civil(y.year, y.month, y.day) - days_from_civil(x.year, x.month, x.day);
}

std::optional<day_key> capture_day(std::optional<std::int64_t> taken_at, std::int64_t now_wall) noexcept {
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

// ---- buckets ---------------------------------------------------------------------------

buckets bucket_days(std::span<const item> items) {
  buckets out;
  out.total = static_cast<std::uint32_t>(items.size());
  // Per day: count, newest, oldest, then a second pass for the cover nearest the middle.
  struct acc {
    std::uint32_t count = 0;
    std::int64_t newest = std::numeric_limits<std::int64_t>::min();
    std::int64_t oldest = std::numeric_limits<std::int64_t>::max();
    cover_pick pick;
  };
  std::unordered_map<day_key, acc> by_day;
  by_day.reserve(items.size() / 4 + 8);
  cover_pick undated;
  std::uint32_t undated_count = 0;
  for (const item& i : items) {
    if (!i.day) {
      ++undated_count;
      // No time to centre on: the most preferred, then the highest id (the newest indexed).
      if (!undated.set || i.preference > undated.preference ||
          (i.preference == undated.preference && i.id > undated.id)) {
        undated = cover_pick{i.id, i.preference, 0, true};
      }
      continue;
    }
    acc& a = by_day[*i.day];
    ++a.count;
    a.newest = std::max(a.newest, i.wall);
    a.oldest = std::min(a.oldest, i.wall);
  }
  for (const item& i : items) {
    if (!i.day) continue;
    acc& a = by_day[*i.day];
    // Twice the distance from the middle, kept in integers.
    const std::int64_t mid2 = a.newest / 2 + a.oldest / 2;
    const auto off = [&](std::int64_t w) { return w > mid2 ? w - mid2 : mid2 - w; };
    cover_pick& p = a.pick;
    const bool better = !p.set || i.preference > p.preference ||
                        (i.preference == p.preference &&
                         (off(i.wall) < off(p.wall) || (off(i.wall) == off(p.wall) && i.id < p.id)));
    if (better) p = cover_pick{i.id, i.preference, i.wall, true};
  }
  out.days.reserve(by_day.size());
  for (const auto& [k, a] : by_day) out.days.push_back(bucket{k, a.count, a.pick.id, a.newest});
  std::sort(out.days.begin(), out.days.end(), [](const bucket& a, const bucket& b) { return a.key > b.key; });
  out.undated = bucket{0, undated_count, undated.set ? undated.id : 0, 0};
  return out;
}

namespace {

std::vector<bucket> roll_up(std::span<const bucket> days, std::int32_t divisor) {
  std::vector<bucket> out;
  std::uint32_t busiest = 0;
  for (const bucket& d : days) {  // newest first, so a roll-up's days arrive together
    if (d.key <= 0) continue;
    const std::int32_t k = d.key / divisor;
    if (out.empty() || out.back().key != k) {
      out.push_back(bucket{k, 0, d.cover, d.newest});
      busiest = d.count;
    } else if (d.count > busiest) {  // a tie keeps the newer day, seen first
      out.back().cover = d.cover;
      busiest = d.count;
    }
    out.back().count += d.count;
    out.back().newest = std::max(out.back().newest, d.newest);
  }
  return out;
}

}  // namespace

std::vector<bucket> months_of(std::span<const bucket> days) { return roll_up(days, 100); }
std::vector<bucket> years_of(std::span<const bucket> days) { return roll_up(days, 10000); }

// ---- on this day -----------------------------------------------------------------------

std::vector<bucket> on_this_day(std::span<const bucket> days, day_key today) {
  std::vector<bucket> out;
  if (!valid(today)) return out;
  const civil t = civil_of(today);
  const bool feb28_plain = t.month == 2 && t.day == 28 && !is_leap(t.year);
  for (const bucket& d : days) {
    if (d.key <= 0 || d.key >= today) continue;
    const civil c = civil_of(d.key);
    if (c.year >= t.year || c.month != t.month) continue;
    if (c.day == t.day || (feb28_plain && c.day == 29)) out.push_back(d);
  }
  // Newest year first; within a year (28th and 29th) the later day first.
  std::sort(out.begin(), out.end(), [](const bucket& a, const bucket& b) { return a.key > b.key; });
  return out;
}

// ---- trips -----------------------------------------------------------------------------

double distance_km(double lat1, double lon1, double lat2, double lon2) noexcept {
  const double r = kPi / 180;
  const double dlat = (lat2 - lat1) * r, dlon = (lon2 - lon1) * r;
  const double a = std::sin(dlat / 2) * std::sin(dlat / 2) +
                   std::cos(lat1 * r) * std::cos(lat2 * r) * std::sin(dlon / 2) * std::sin(dlon / 2);
  return 6371.0088 * 2 * std::atan2(std::sqrt(a), std::sqrt(std::max(0.0, 1 - a)));
}

namespace {

double median(std::vector<double>& v) {
  if (v.empty()) return 0;
  const std::size_t mid = v.size() / 2;
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
  double m = v[mid];
  if (v.size() % 2 == 0) {
    m = (m + *std::max_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid))) / 2;
  }
  return m;
}

struct day_place {
  day_key day = 0;
  double lat = 0, lon = 0;
  std::uint32_t located = 0;
};

}  // namespace

trips_result find_trips(std::span<const located> items, const trip_options& o) {
  trips_result out;
  // One position per day: the median of its items (a stray fix does not move a day).
  std::map<day_key, std::pair<std::vector<double>, std::vector<double>>> by_day;
  for (const located& l : items) {
    if (!valid(l.day) || !std::isfinite(l.lat) || !std::isfinite(l.lon) || std::abs(l.lat) > 90 ||
        std::abs(l.lon) > 180 || (l.lat == 0 && l.lon == 0)) {
      continue;  // (0, 0) is a GPS that had no fix, not the Gulf of Guinea
    }
    auto& [lats, lons] = by_day[l.day];
    lats.push_back(l.lat);
    lons.push_back(l.lon);
  }
  if (by_day.empty()) return out;
  std::vector<day_place> days;
  days.reserve(by_day.size());
  for (auto& [k, ll] : by_day) {
    const auto n = static_cast<std::uint32_t>(ll.first.size());
    days.push_back(day_place{k, median(ll.first), median(ll.second), n});
  }

  // Home: the cells where the most days were spent.
  const double cell = o.home_cell_deg > 0 ? o.home_cell_deg : 0.5;
  std::map<std::pair<std::int64_t, std::int64_t>, std::vector<std::size_t>> cells;
  for (std::size_t i = 0; i < days.size(); ++i) {
    cells[{static_cast<std::int64_t>(std::floor(days[i].lat / cell)),
           static_cast<std::int64_t>(std::floor(days[i].lon / cell))}]
        .push_back(i);
  }
  std::vector<const std::vector<std::size_t>*> ranked;
  for (const auto& [k, v] : cells) ranked.push_back(&v);
  std::stable_sort(ranked.begin(), ranked.end(), [](auto* a, auto* b) { return a->size() > b->size(); });
  const double share_days = o.home_share * static_cast<double>(days.size());
  for (std::size_t r = 0; r < ranked.size(); ++r) {
    const auto& v = *ranked[r];
    if (r > 0 && static_cast<double>(v.size()) < share_days) break;
    std::vector<double> lats, lons;
    for (std::size_t i : v) {
      lats.push_back(days[i].lat);
      lons.push_back(days[i].lon);
    }
    out.homes.push_back(home{median(lats), median(lons), static_cast<std::uint32_t>(v.size())});
  }
  // Too few days to know where home is: no trips rather than calling everything one.
  if (out.homes.empty() || out.homes.front().days < 2) {
    out.homes.clear();
    return out;
  }

  const auto away = [&](const day_place& d) {
    for (const home& h : out.homes) {
      if (distance_km(d.lat, d.lon, h.lat, h.lon) < o.away_km) return false;
    }
    return true;
  };

  std::vector<trip> found;
  std::vector<std::size_t> run;  // indices into days of the current trip's away days
  const auto close_run = [&] {
    if (run.empty()) return;
    trip t;
    t.first = days[run.front()].day;
    t.last = days[run.back()].day;
    std::vector<double> lats, lons;
    for (std::size_t i : run) {
      t.located += days[i].located;
      lats.push_back(days[i].lat);
      lons.push_back(days[i].lon);
    }
    t.away_days = static_cast<std::uint32_t>(run.size());
    t.lat = median(lats);
    t.lon = median(lons);
    if (days_between(t.first, t.last) + 1 >= o.min_days && t.located >= o.min_located) found.push_back(t);
    run.clear();
  };
  for (std::size_t i = 0; i < days.size(); ++i) {
    const day_place& d = days[i];
    if (!away(d)) {
      close_run();  // a day at home ends a trip
      continue;
    }
    if (!run.empty()) {
      const day_place& prev = days[run.back()];
      const std::int64_t gap = days_between(prev.day, d.day) - 1;  // quiet days between
      const bool joins = gap <= 0 || (gap <= o.max_gap_days &&
                                      distance_km(prev.lat, prev.lon, d.lat, d.lon) <= o.join_km);
      if (!joins) close_run();
    }
    run.push_back(i);
  }
  close_run();
  std::reverse(found.begin(), found.end());
  out.trips = std::move(found);
  return out;
}

namespace {

std::vector<std::string_view> parts_of(std::string_view label) {
  std::vector<std::string_view> parts;
  while (!label.empty()) {
    const std::size_t comma = label.find(',');
    std::string_view p = label.substr(0, comma);
    while (!p.empty() && p.front() == ' ') p.remove_prefix(1);
    while (!p.empty() && p.back() == ' ') p.remove_suffix(1);
    if (!p.empty()) parts.push_back(p);
    if (comma == std::string_view::npos) break;
    label.remove_prefix(comma + 1);
  }
  return parts;
}

}  // namespace

std::string trip_name(std::span<const std::string> labels) {
  // Places writes "Town, Region, Country", "Region, Country" away from towns, or "Country".
  std::map<std::string, std::uint32_t> towns, regions, countries;
  std::uint32_t named = 0;
  for (const std::string& l : labels) {
    const auto p = parts_of(l);
    if (p.empty()) continue;
    ++named;
    countries[std::string(p.back())]++;
    if (p.size() >= 2) regions[std::string(p[p.size() - 2]) + ", " + std::string(p.back())]++;
    if (p.size() >= 3) towns[std::string(p.front())]++;
  }
  if (named == 0) return {};
  const auto top = [](const std::map<std::string, std::uint32_t>& m) {
    std::pair<std::string, std::uint32_t> best{"", 0};
    for (const auto& [k, n] : m) {
      if (n > best.second) best = {k, n};
    }
    return best;
  };
  // "Most of them": three in five.
  const auto most = [&](std::uint32_t n) { return n * 5 >= named * 3; };
  // A town or region names a trip within one country; one that crossed a border is named by
  // its countries.
  if (countries.size() == 1) {
    if (auto [t, n] = top(towns); n > 0 && most(n)) return t;
    if (auto [r, n] = top(regions); n > 0 && most(n)) return r.substr(0, r.find(','));
    return countries.begin()->first;
  }
  if (countries.size() == 2) {
    auto a = countries.begin(), b = std::next(a);
    if (b->second > a->second) std::swap(a, b);
    return a->first + " and " + b->first;
  }
  return top(countries).first + " and " + std::to_string(countries.size() - 1) + " more";
}

// ---- requests --------------------------------------------------------------------------

bool day_ranges::contains(std::optional<day_key> d) const noexcept {
  if (!d) return undated;
  for (const auto& [a, b] : ranges) {
    if (*d >= a && *d <= b) return true;
  }
  return false;
}

std::optional<day_ranges> parse_ranges(std::string_view text) {
  day_ranges out;
  if (text.empty()) return std::nullopt;
  const auto number = [](std::string_view s) -> std::optional<day_key> {
    day_key v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || !valid(v)) return std::nullopt;
    return v;
  };
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    const std::string_view part = text.substr(0, comma);
    if (part == "none") {
      out.undated = true;
    } else {
      const std::size_t dash = part.find('-');
      const auto a = number(part.substr(0, dash));
      const auto b = dash == std::string_view::npos ? a : number(part.substr(dash + 1));
      if (!a || !b || *b < *a) return std::nullopt;
      out.ranges.emplace_back(*a, *b);
    }
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
    if (text.empty()) return std::nullopt;  // a trailing comma
  }
  return out;
}

// ---- suggested collections ---------------------------------------------------------------

std::string_view kind_name(collection_kind k) noexcept {
  return k == collection_kind::trip ? "trip" : "on-this-day";
}

std::string place_cell(place_point p) {
  return std::to_string(static_cast<long long>(std::floor(p.lat))) + ',' +
         std::to_string(static_cast<long long>(std::floor(p.lon)));
}

std::string suggestion_id(collection_kind k, day_key first, day_key last, std::optional<place_point> place) {
  std::string text = "mv.collection.v1|";
  text += kind_name(k);
  text += '|' + std::to_string(first) + '|' + std::to_string(last) + '|';
  if (k == collection_kind::trip && place) text += place_cell(*place);
  text += '|';  // no people
  const auto fnv = [&](std::uint64_t h) {
    for (const unsigned char c : text) h = (h ^ c) * 0x100000001b3ull;
    return h;
  };
  char out[33];
  std::snprintf(out, sizeof out, "%016llx%016llx", static_cast<unsigned long long>(fnv(0xcbf29ce484222325ull)),
                static_cast<unsigned long long>(fnv(0x84222325cbf29ce4ull)));
  return out;
}

std::vector<suggested> suggest(std::span<const bucket> days, day_key today, std::span<const trip> trips,
                               std::span<const std::string> names) {
  std::vector<suggested> out;
  for (const bucket& d : on_this_day(days, today)) {
    out.push_back(suggested{suggestion_id(collection_kind::on_this_day, d.key, d.key), collection_kind::on_this_day,
                            d.key, d.key, {}, std::nullopt, d.cover, d.count});
  }
  for (std::size_t t = 0; t < trips.size(); ++t) {
    const trip& tr = trips[t];
    suggested s;
    s.kind = collection_kind::trip;
    s.first = tr.first;
    s.last = tr.last;
    s.place = place_point{tr.lat, tr.lon};
    s.id = suggestion_id(s.kind, s.first, s.last, s.place);
    if (t < names.size()) s.name = names[t];
    // Every item of its days counts, located or not; the cover is the busiest day's.
    std::uint32_t busiest = 0;
    for (const bucket& d : days) {
      if (d.key < tr.first || d.key > tr.last) continue;
      s.count += d.count;
      if (d.count > busiest) {
        busiest = d.count;
        s.cover = d.cover;
      }
    }
    out.push_back(std::move(s));
  }
  return out;
}

}  // namespace mv::ai::timeline
