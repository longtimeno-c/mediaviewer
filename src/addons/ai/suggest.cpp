// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "suggest.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <set>
#include <unordered_map>

#include "core/json.h"

namespace mv::ai::suggest {
namespace {

constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
constexpr const char* kMonthsLong[] = {"January", "February", "March",     "April",   "May",      "June",
                                       "July",    "August",   "September", "October", "November", "December"};

// Days since 1970-01-01 to y/m/d (Howard Hinnant's civil_from_days).
void civil(std::int64_t z, int& y, int& m, int& d) {
  z += 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const auto doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const std::int64_t yy = static_cast<std::int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  y = static_cast<int>(yy + (m <= 2 ? 1 : 0));
}

std::int64_t floor_div(std::int64_t a, std::int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

int days_in_month(int y, int m) {
  static const int k[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  return m == 2 && leap ? 29 : k[m - 1];
}

double km_between(double la1, double lo1, double la2, double lo2) {
  constexpr double r = 6371.0, rad = 3.14159265358979323846 / 180.0;
  const double dla = (la2 - la1) * rad, dlo = (lo2 - lo1) * rad;
  const double a = std::sin(dla / 2) * std::sin(dla / 2) +
                   std::cos(la1 * rad) * std::cos(la2 * rad) * std::sin(dlo / 2) * std::sin(dlo / 2);
  return 2 * r * std::asin(std::min(1.0, std::sqrt(a)));
}

std::string cell(double v, double step) {
  // floor to the step, written without trailing noise: 38.71 -> "38.71", -9.1 -> "-9.10"
  const double f = std::floor(v / step + 1e-9) * step;
  char buf[32];
  std::snprintf(buf, sizeof buf, step >= 1 ? "%.0f" : "%.2f", f);
  return buf;
}

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string count_text(std::size_t n, const char* one, const char* many) {
  return std::to_string(n) + " " + (n == 1 ? one : many);
}

// The most common non-empty place name among the photos, "" when none has one.
std::string common_place(const std::vector<const photo*>& ps) {
  std::map<std::string, std::size_t> n;
  for (const photo* p : ps) {
    if (!p->place.empty()) ++n[p->place];
  }
  std::string best;
  std::size_t most = 0;
  for (const auto& [k, v] : n) {
    if (v > most) {
      most = v;
      best = k;
    }
  }
  return best;
}

std::string what_of(const std::vector<const photo*>& ps) {
  std::size_t clips = 0;
  for (const photo* p : ps) clips += p->video ? 1 : 0;
  if (clips == 0) return count_text(ps.size(), "photo", "photos");
  if (clips == ps.size()) return count_text(ps.size(), "video", "videos");
  return count_text(ps.size(), "photo or video", "photos and videos");
}

suggestion make(std::string kind, const std::vector<const photo*>& ps, float (*score)(const photo&)) {
  suggestion s;
  s.kind = std::move(kind);
  std::vector<const photo*> sorted = ps;
  std::stable_sort(sorted.begin(), sorted.end(), [](const photo* a, const photo* b) {
    return a->when != b->when ? a->when < b->when : a->path < b->path;
  });
  float best = -1;
  bool best_sensitive = true;
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    s.items.push_back(sorted[i]->path);
    const float sc = score(*sorted[i]);
    // #833: a picture that is blurred is the cover only when every item is.
    const bool sensitive = sorted[i]->sensitive;
    if ((best_sensitive && !sensitive) || (sensitive == best_sensitive && sc > best)) {
      best = sc;
      best_sensitive = sensitive;
      s.cover = i;
    }
  }
  if (!sorted.empty()) {
    s.shown_first = day_of(sorted.front()->when);
    s.shown_last = day_of(sorted.back()->when);
  }
  return s;
}

float plain_score(const photo& p) { return cover_score(p); }

std::string join_names(const std::vector<std::string>& names) {
  if (names.size() == 1) return names[0];
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i) out += i + 1 == names.size() ? " and " : ", ";
    out += names[i];
  }
  return out;
}

std::string year_of(std::int32_t day) { return std::to_string(day / 10000); }

// ---- events: a burst of photos within a few hours, mostly in one spot ----
void events(const std::vector<const photo*>& all, const options& o, std::vector<suggestion>& out) {
  std::vector<suggestion> found;
  std::size_t i = 0;
  while (i < all.size()) {
    std::size_t j = i + 1;
    while (j < all.size() && all[j]->when - all[j - 1]->when <= o.event_gap_s) ++j;
    // [i, j) is one session; the densest event_span_s window inside it.
    std::size_t bi = i, bj = i, lo = i;
    for (std::size_t hi = i; hi < j; ++hi) {
      while (all[hi]->when - all[lo]->when > o.event_span_s) ++lo;
      if (hi + 1 - lo > bj - bi) {
        bi = lo;
        bj = hi + 1;
      }
    }
    if (bj - bi >= o.event_min) {
      std::vector<const photo*> ps(all.begin() + static_cast<std::ptrdiff_t>(bi),
                                   all.begin() + static_cast<std::ptrdiff_t>(bj));
      // Located ones: most within 1 km of their middle (a walk around town is a trip's or nothing).
      std::vector<double> la, lo2;
      for (const photo* p : ps) {
        if (p->lat && p->lon) {
          la.push_back(*p->lat);
          lo2.push_back(*p->lon);
        }
      }
      bool near = true;
      std::string at;
      if (!la.empty()) {
        std::vector<double> a = la, b = lo2;
        std::nth_element(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(a.size() / 2), a.end());
        std::nth_element(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(b.size() / 2), b.end());
        const double mla = a[a.size() / 2], mlo = b[b.size() / 2];
        std::size_t close = 0;
        for (std::size_t k = 0; k < la.size(); ++k) close += km_between(la[k], lo2[k], mla, mlo) <= 1.0 ? 1 : 0;
        near = static_cast<double>(close) >= o.event_near_share * static_cast<double>(la.size());
        at = cell(mla, 1) + "," + cell(mlo, 1);
      }
      if (near) {
        suggestion s = make("event", ps, plain_score);
        const std::int64_t start = ps.front()->when;
        char hour[8];
        std::snprintf(hour, sizeof hour, "@%02d", static_cast<int>(((start % 86400) + 86400) % 86400 / 3600));
        s.first = day_of(start);
        s.last = day_of(ps.back()->when);
        s.place = at + hour;  // identity: its day, its first hour and whole-degree cell
        const std::string place = common_place(ps);
        const std::string when = day_range_text(s.first, s.last);
        s.name = place.empty() ? when : place + ", " + when;
        const std::int64_t hours = std::max<std::int64_t>(1, (ps.back()->when - start + 1800) / 3600);
        s.reason = what_of(ps) + " in " + count_text(static_cast<std::size_t>(hours), "hour", "hours") +
                   (place.empty() ? std::string() : " at " + place);
        found.push_back(std::move(s));
      }
    }
    i = j;
  }
  // The most recent first.
  std::reverse(found.begin(), found.end());
  if (found.size() > o.per_kind_max) found.resize(o.per_kind_max);
  for (auto& s : found) out.push_back(std::move(s));
}

// ---- a person, or two or three people together, over time ----
void people(const std::vector<const photo*>& all, const options& o, std::vector<suggestion>& out) {
  std::map<std::string, std::vector<const photo*>> of;
  std::map<std::vector<std::string>, std::vector<const photo*>> together;
  for (const photo* p : all) {
    std::vector<std::string> names = p->people;
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    for (const auto& n : names) of[n].push_back(p);
    for (std::size_t a = 0; a < names.size(); ++a) {
      for (std::size_t b = a + 1; b < names.size(); ++b) together[{names[a], names[b]}].push_back(p);
    }
  }
  std::vector<std::pair<std::size_t, suggestion>> groups, singles;
  for (const auto& [names, ps] : together) {
    if (ps.size() < o.group_min) continue;
    suggestion s = make("person", ps, plain_score);
    for (const auto& n : names) s.people.push_back("name:" + lower(n));
    s.name = join_names(names);
    s.reason = s.name + " together in " + what_of(ps) + " since " + year_of(s.shown_first);
    groups.emplace_back(ps.size(), std::move(s));
  }
  for (const auto& [name, ps] : of) {
    if (ps.size() < o.person_min || ps.back()->when - ps.front()->when < o.person_span_s) continue;
    suggestion s = make("person", ps, plain_score);
    s.people.push_back("name:" + lower(name));
    s.name = name + " over the years";
    if (s.shown_first / 10000 == s.shown_last / 10000) s.name = name + " in " + year_of(s.shown_first);
    s.reason = name + " in " + what_of(ps) + " since " + month_text(s.shown_first);
    singles.emplace_back(ps.size(), std::move(s));
  }
  auto by_size = [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second.name < b.second.name;
  };
  std::sort(groups.begin(), groups.end(), by_size);
  std::sort(singles.begin(), singles.end(), by_size);
  std::size_t n = 0;
  for (auto& g : groups) {
    if (n++ >= o.per_kind_max / 2) break;
    out.push_back(std::move(g.second));
  }
  n = 0;
  for (auto& s : singles) {
    if (n++ >= o.per_kind_max) break;
    out.push_back(std::move(s.second));
  }
}

// ---- a place visited again and again (not home) ----
void places(const std::vector<const photo*>& all, const options& o, std::vector<suggestion>& out) {
  std::map<std::string, std::vector<const photo*>> at;
  std::set<std::int32_t> located_days;
  for (const photo* p : all) {
    if (!p->lat || !p->lon) continue;
    at[cell(*p->lat, 0.01) + "," + cell(*p->lon, 0.01)].push_back(p);
    located_days.insert(day_of(p->when));
  }
  std::vector<std::pair<std::size_t, suggestion>> found;
  for (const auto& [key, ps] : at) {
    if (ps.size() < o.place_min) continue;
    std::set<std::int32_t> days;
    std::size_t visits = 0;
    std::int64_t last_visit = 0;
    bool any = false;
    for (const photo* p : ps) {  // in capture order
      days.insert(day_of(p->when));
      if (!any || p->when - last_visit >= o.place_visit_gap_s) {
        ++visits;
        any = true;
      }
      last_visit = p->when;
    }
    if (visits < o.place_visits) continue;
    if (static_cast<double>(days.size()) > o.home_share * static_cast<double>(located_days.size())) continue;  // home
    suggestion s = make("place", ps, plain_score);
    s.place = key;  // identity: its 0.01° cell, never the name (Places coming or going moves nothing)
    const std::string name = common_place(ps);
    s.name = name.empty() ? "A place you return to" : name;
    s.reason = count_text(visits, "visit", "visits") + (name.empty() ? std::string() : " to " + name) + " since " +
               year_of(s.shown_first) + ", " + what_of(ps);
    found.emplace_back(visits, std::move(s));
  }
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second.place < b.second.place;
  });
  if (found.size() > o.per_kind_max) found.resize(o.per_kind_max);
  for (auto& f : found) out.push_back(std::move(f.second));
}

// ---- the last complete month's best ----
void highlights(const std::vector<const photo*>& all, const options& o, std::vector<suggestion>& out) {
  int y = 0, m = 0, d = 0;
  civil(floor_div(o.now, 86400), y, m, d);
  if (--m == 0) {
    m = 12;
    --y;
  }
  const std::int32_t first = y * 10000 + m * 100 + 1;
  const std::int32_t last = y * 10000 + m * 100 + days_in_month(y, m);
  std::vector<const photo*> in;
  std::size_t month_total = 0;
  for (const photo* p : all) {
    const std::int32_t day = day_of(p->when);
    if (day < first || day > last) continue;
    ++month_total;
    if (!p->near_dup && !p->video && !p->sensitive) in.push_back(p);  // #833: never a Highlight
  }
  if (in.size() < o.highlights_min) return;
  std::stable_sort(in.begin(), in.end(), [](const photo* a, const photo* b) {
    const float x = cover_score(*a), z = cover_score(*b);
    return x != z ? x > z : a->path < b->path;
  });
  if (in.size() > o.highlights_max) in.resize(o.highlights_max);
  suggestion s = make("highlights", in, plain_score);
  s.first = first;
  s.last = last;
  s.name = "Highlights of " + month_text(first);
  s.reason = "The best " + std::to_string(in.size()) + " of " + month_text(first) + "'s " +
             std::to_string(month_total) + ", without screenshots, receipts or near-duplicates";
  out.push_back(std::move(s));
}

}  // namespace

std::int32_t day_of(std::int64_t when) {
  int y = 0, m = 0, d = 0;
  civil(floor_div(when, 86400), y, m, d);
  return y * 10000 + m * 100 + d;
}

std::string month_text(std::int32_t day) {
  const int m = day / 100 % 100;
  if (m < 1 || m > 12) return std::string();
  return std::string(kMonthsLong[m - 1]) + " " + std::to_string(day / 10000);
}

std::string day_range_text(std::int32_t first, std::int32_t last) {
  const int y1 = first / 10000, m1 = first / 100 % 100, d1 = first % 100;
  const int y2 = last / 10000, m2 = last / 100 % 100, d2 = last % 100;
  if (m1 < 1 || m1 > 12 || m2 < 1 || m2 > 12) return std::string();
  const std::string long1 = kMonthsLong[m1 - 1];
  if (first == last) return std::to_string(d1) + " " + long1 + " " + std::to_string(y1);
  if (y1 == y2 && m1 == m2) {
    return std::to_string(d1) + "\xE2\x80\x93" + std::to_string(d2) + " " + long1 + " " + std::to_string(y1);
  }
  if (y1 == y2) {
    return std::to_string(d1) + " " + kMonths[m1 - 1] + " \xE2\x80\x93 " + std::to_string(d2) + " " +
           kMonths[m2 - 1] + " " + std::to_string(y1);
  }
  return std::to_string(d1) + " " + kMonths[m1 - 1] + " " + std::to_string(y1) + " \xE2\x80\x93 " +
         std::to_string(d2) + " " + kMonths[m2 - 1] + " " + std::to_string(y2);
}

float cover_score(const photo& p) {
  const float faces = static_cast<float>(std::min<std::uint32_t>(p.faces, 2));
  return p.sharp * (1.0f + 0.5f * faces) * (1.0f + 0.1f * static_cast<float>(std::clamp(p.rating, 0, 5)));
}

void mark_near_duplicates(std::vector<photo>& photos, const std::vector<std::vector<float>>& vec, float at,
                          std::int64_t window_s) {
  std::vector<std::size_t> order(photos.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) { return photos[a].when < photos[b].when; });
  for (std::size_t x = 0; x < order.size(); ++x) {
    const std::size_t a = order[x];
    if (a >= vec.size() || vec[a].empty()) continue;
    for (std::size_t y = x + 1; y < order.size(); ++y) {
      const std::size_t b = order[y];
      if (photos[b].when - photos[a].when > window_s) break;
      if (b >= vec.size() || vec[b].size() != vec[a].size()) continue;
      float dot = 0;
      for (std::size_t k = 0; k < vec[a].size(); ++k) dot += vec[a][k] * vec[b][k];
      if (dot < at) continue;
      // Keep the better shot; on a tie the earlier.
      const float sa = cover_score(photos[a]), sb = cover_score(photos[b]);
      (sb > sa ? photos[a] : photos[b]).near_dup = true;
    }
  }
}

std::vector<suggestion> suggest_all(std::vector<photo> photos, const options& o) {
  std::stable_sort(photos.begin(), photos.end(), [](const photo& a, const photo& b) {
    return a.when != b.when ? a.when < b.when : a.path < b.path;
  });
  // Screenshots, receipts and documents are in no suggestion.
  std::vector<const photo*> kept;
  for (const photo& p : photos) {
    if (!p.junk && p.when > 0) kept.push_back(&p);
  }
  std::vector<suggestion> out;
  events(kept, o, out);
  people(kept, o, out);
  places(kept, o, out);
  highlights(kept, o, out);
  return out;
}

std::string to_json(const std::vector<suggestion>& list, bool ready) {
  mv::json::writer w;
  w.begin_object().key("state").string(ready ? "ready" : "computing").key("suggestions").begin_array();
  for (const suggestion& s : list) {
    w.begin_object()
        .key("kind").string(s.kind)
        .key("first").integer(s.first)
        .key("last").integer(s.last)
        .key("place").string(s.place);
    w.key("people").begin_array();
    for (const auto& p : s.people) w.string(p);
    w.end_array();
    w.key("name").string(s.name).key("reason").string(s.reason);
    w.key("items").begin_array();
    for (const auto& p : s.items) w.string(p);
    w.end_array();
    w.key("cover").integer(static_cast<std::int64_t>(s.cover));
    w.key("shown_first").integer(s.shown_first).key("shown_last").integer(s.shown_last);
    w.end_object();
  }
  w.end_array().end_object();
  return w.str();
}

std::vector<suggestion> from_moments(const std::vector<moment>& moments, const std::vector<moment_item>& items,
                                     std::int32_t today) {
  std::vector<suggestion> out;
  for (const moment& m : moments) {
    std::vector<const moment_item*> in;
    for (const moment_item& d : items) {
      if (d.day != 0 && d.day >= m.first && d.day <= m.last && !d.path.empty()) in.push_back(&d);
    }
    if (in.empty()) continue;
    std::stable_sort(in.begin(), in.end(), [](const moment_item* a, const moment_item* b) { return a->wall < b->wall; });
    suggestion s;
    s.kind = m.kind;
    s.first = m.first;
    s.last = m.last;
    s.place = m.place;
    s.shown_first = m.first;
    s.shown_last = m.last;
    if (m.kind == "trip") {
      s.name = m.name.empty() ? day_range_text(m.first, m.last) : m.name;
      s.reason = "Away from home, " + day_range_text(m.first, m.last);
    } else {
      const int years = today / 10000 - m.first / 10000;
      s.name = "On this day, " + std::to_string(m.first / 10000);
      s.reason = years == 1 ? std::string("A year ago today") : std::to_string(years) + " years ago today";
    }
    for (std::size_t i = 0; i < in.size(); ++i) {
      if (in[i]->id == m.cover) s.cover = i;
      s.items.push_back(in[i]->path);
    }
    out.push_back(std::move(s));
  }
  return out;
}

}  // namespace mv::ai::suggest
