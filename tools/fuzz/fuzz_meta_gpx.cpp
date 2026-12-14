// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer harness (#813): meta::gpx::parse, the GPX track log a person picks
// for geotagging, and what is done with the track it gives. It is pure, built
// into mv_meta_parse. Any input may be refused, but an accepted track holds
// finite fixes in range, in strictly increasing time; matching any time to it
// gives a finite point in range or a miss; the offset estimate is finite; and
// the time, zone and offset readers never accept what they cannot format back.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "fuzz_meta.h"
#include "meta/gpx.h"

namespace {

namespace gpx = mv::meta::gpx;

void check_point(const mv::meta::geo_point& p) {
  if (!std::isfinite(p.lat) || !std::isfinite(p.lon)) mv::fuzz::meta_fail("gpx: match not finite");
  if (std::fabs(p.lat) > 90.0 || std::fabs(p.lon) > 180.0) mv::fuzz::meta_fail("gpx: match out of range");
  if (p.altitude && !std::isfinite(*p.altitude)) mv::fuzz::meta_fail("gpx: altitude not finite");
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const std::string_view text(reinterpret_cast<const char*>(data), size);

  // The small readers, on the whole input.
  if (const auto t = gpx::parse_time(text)) {
    if (gpx::format_clock(*t / 1000).size() < 19) mv::fuzz::meta_fail("gpx: time does not format");
  }
  if (const auto z = gpx::zone_of(text)) {
    if (*z < -18 * 60 || *z > 18 * 60) mv::fuzz::meta_fail("gpx: zone out of range");
    if (*z != 0 && gpx::zone_of(gpx::format_zone(*z).substr(3)) != z) mv::fuzz::meta_fail("gpx: zone does not read back");
  }
  if (const auto o = gpx::parse_offset(text)) {
    if (gpx::parse_offset(gpx::format_offset(*o)) != o) mv::fuzz::meta_fail("gpx: offset does not read back");
  }

  auto r = gpx::parse(text);
  if (!r) return 0;
  const gpx::track& t = *r;
  if (t.points.size() > gpx::kMaxPoints) mv::fuzz::meta_fail("gpx: too many points");
  for (std::size_t i = 0; i < t.points.size(); ++i) {
    const gpx::fix& f = t.points[i];
    check_point({f.lat, f.lon, f.ele});
    if (i > 0 && t.points[i - 1].t_ms >= f.t_ms) mv::fuzz::meta_fail("gpx: points not in strict time order");
  }
  if (t.points.empty()) {
    if (gpx::locate(t, 0).why != gpx::miss::empty) mv::fuzz::meta_fail("gpx: empty track matched");
    return 0;
  }
  // Every fix, the midpoints, and either end, with three gaps.
  const std::int64_t first = t.points.front().t_ms, last = t.points.back().t_ms;
  const std::size_t step = t.points.size() / 64 + 1;
  for (const std::int64_t gap : {std::int64_t{0}, std::int64_t{300}, std::int64_t{86400}}) {
    for (std::size_t i = 0; i < t.points.size(); i += step) {
      const std::int64_t at = t.points[i].t_ms;
      const gpx::match m = gpx::locate(t, at, gap);
      if (m.why != gpx::miss::none || m.by != gpx::how::exact) mv::fuzz::meta_fail("gpx: a fix's own time missed");
      check_point(m.at);
      if (i + 1 < t.points.size()) {
        const gpx::match mid = gpx::locate(t, at + (t.points[i + 1].t_ms - at) / 2, gap);
        if (mid.why == gpx::miss::none) check_point(mid.at);
      }
    }
    for (const std::int64_t at : {first - 1, last + 1, first - gap * 1000 - 1}) {
      const gpx::match m = gpx::locate(t, at, gap);
      if (m.why == gpx::miss::none) check_point(m.at);
    }
  }
  const auto& f0 = t.points[t.points.size() / 2];
  if (const auto e = gpx::offset_from(t, first, f0.lat, f0.lon)) {
    if (!std::isfinite(e->distance_m) || e->distance_m < 0) mv::fuzz::meta_fail("gpx: offset distance");
  } else {
    mv::fuzz::meta_fail("gpx: no offset for a track with points");
  }
  return 0;
}
