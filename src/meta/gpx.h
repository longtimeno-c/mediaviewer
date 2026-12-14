// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging, the pure half (docs/design/06 "Geotagging from a
// GPX track"). A GPX 1.0 / 1.1 track log read into one time-ordered list of
// fixes; a capture time matched to the track; the camera clock offset derived
// from one photo whose place is known; and the plan the preview shows.
//
// Bytes and numbers in, numbers out: no I/O, no Exiv2, no platform header (D9).
// It builds into mv_meta_parse so the libFuzzer harness (tools/fuzz/
// fuzz_meta_gpx.cpp) links it alone. The worker half -- reading each file's
// capture time and writing the coordinates -- is meta/geotag.h.
//
// Times here are seconds since the Unix epoch, UTC, as int64 milliseconds where
// a track point may carry a fraction. A camera's own stamp is a wall-clock time
// with no zone (meta::summary::date_taken_key reads it "as if UTC"); `to_utc`
// below turns it into an instant with the zone the file states or the one the
// person assumes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"
#include "meta/meta.h"

namespace mv::meta::gpx {

struct fix {
  std::int64_t t_ms = 0;  // UTC, milliseconds since the epoch
  double lat = 0, lon = 0;
  std::optional<double> ele;  // metres, when the point has <ele>
};

struct track {
  std::vector<fix> points;  // time order; one fix per instant (the first one read wins)
  std::uint32_t tracks = 0;    // <trk> elements
  std::uint32_t segments = 0;  // <trkseg> elements
  std::uint32_t skipped = 0;   // points with no usable time or position
  bool from_waypoints = false; // no timed <trkpt>: the timed <rtept> / <wpt> were used
};

// The most points a track keeps (about 100 days at one a second); more is an
// error rather than unbounded memory from a hostile file.
inline constexpr std::size_t kMaxPoints = 8u * 1000u * 1000u;

// GPX 1.0 or 1.1. <trkpt> with a lat / lon and a <time>; <ele> optional.
// Points may be out of order and spread over several tracks and segments; they
// are merged and sorted. Elements may carry a namespace prefix ("gpx:trkpt").
// Comments, CDATA, processing instructions and every other element are skipped.
// When no <trkpt> has a time, the timed <rtept> and <wpt> are used instead.
// Errors: unsupported_format when there is no <gpx> element, invalid_arg past
// kMaxPoints. A GPX with no timed point is an OK, empty track.
[[nodiscard]] result<track> parse(std::string_view xml);

// "2024-05-01T12:03:22Z", "...T12:03:22.250Z", "...T14:03:22+02:00",
// "...+0200", or no zone at all (GPX says UTC). UTC milliseconds, or nullopt.
[[nodiscard]] std::optional<std::int64_t> parse_time(std::string_view text) noexcept;

// The zone a stamp states, in minutes east of UTC: "+02:00" / "+0200" / "+02"
// / "Z" alone (EXIF OffsetTimeOriginal), or the tail of an ISO 8601 stamp
// ("2024-05-01T14:03:22+02:00"). nullopt when it states none, or for EXIF's
// "   :  " placeholder.
[[nodiscard]] std::optional<int> zone_of(std::string_view text) noexcept;

// Seconds since the epoch as "2024-05-01 12:03:22" (the clock, no zone named).
[[nodiscard]] std::string format_clock(std::int64_t seconds);
// Fixed decimals, locale-free ("38.7979000", "-9.3907000"); for coordinates.
[[nodiscard]] std::string format_fixed(double v, int decimals);

// "UTC+02:00", "UTC-05:30", "UTC".
[[nodiscard]] std::string format_zone(int minutes_east);
// "+01:30:00" style for an offset in seconds, sign always shown; "0" is "+00:00:00".
[[nodiscard]] std::string format_offset(std::int64_t seconds);
// What a person types for the camera clock offset: "+1:02:03", "-45", "-0:45",
// "90s", "+2h", "1h 5m", "-1:00:00". Seconds, or nullopt. Positive means the
// camera's clock was behind: the true time is the camera's time plus it.
[[nodiscard]] std::optional<std::int64_t> parse_offset(std::string_view text) noexcept;

// ---- Matching ------------------------------------------------------------------

inline constexpr std::int64_t kDefaultMaxGapSeconds = 5 * 60;

enum class how : std::uint8_t {
  exact,         // a fix at that very second
  interpolated,  // between the fixes either side, no more than the gap apart
  nearest,       // the fixes either side are further apart than the gap (or
                 // there is one side only), but the nearer is within it
};

enum class miss : std::uint8_t {
  none,
  empty,    // the track has no points
  outside,  // before the first fix or after the last by more than the gap
  gap,      // inside the track's span, but no fix within the gap
};

struct match {
  miss why = miss::none;  // none: `at` is the position
  how by = how::exact;
  geo_point at;
  std::int64_t gap_ms = 0;  // to the nearer fix used
};

// Where the track was at `utc_ms`. Linear between the two fixes around it
// (longitude the short way round the antimeridian; elevation when both have
// it, else the nearer fix's), when they are at most `max_gap_s` apart. Past
// that, the nearer fix when it is within `max_gap_s`, else a miss.
[[nodiscard]] match locate(const track& t, std::int64_t utc_ms, std::int64_t max_gap_s = kDefaultMaxGapSeconds);

// Great-circle distance in metres (haversine, mean Earth radius).
[[nodiscard]] double distance_m(double lat1, double lon1, double lat2, double lon2) noexcept;

// "Set from this photo": the photo was taken at (lat, lon), and its clock gives
// `camera_utc_ms` (its stamp with its zone applied, no offset yet). Where the
// track passes closest to that place -- along each leg between consecutive
// fixes, not only at the fixes -- gives the true time; when it passes near
// there more than once (within 50 m or 25% of the closest), the pass nearest
// the camera's time wins. offset_s = true time - camera time, rounded to the
// second. nullopt for an empty track.
struct offset_estimate {
  std::int64_t offset_s = 0;
  double distance_m = 0;      // from the place to the track there
  std::int64_t track_ms = 0;  // when the track was there
};
[[nodiscard]] std::optional<offset_estimate> offset_from(const track& t, std::int64_t camera_utc_ms, double lat,
                                                         double lon);

// ---- The plan the preview shows ---------------------------------------------------

// What the worker read of one file (meta/geotag.h read_facts).
struct file_facts {
  std::string path;
  bool readable = true;
  bool is_clip = false;
  // meta::summary::date_taken_key: the stamp's wall clock read as if UTC. nullopt: no stamp.
  std::optional<std::int64_t> wall_key;
  // Minutes east of UTC the file states for that stamp: EXIF OffsetTimeOriginal
  // (or OffsetTime), the zone on an XMP or container date. nullopt: none.
  std::optional<int> file_zone;
  std::optional<geo_point> where;  // the position it already has
};

enum class zone_source : std::uint8_t {
  file,     // the file said (OffsetTimeOriginal, a zone on its date)
  clip,     // a clip's container time with no zone: QuickTime stores UTC
  assumed,  // the zone the person set (default: this computer's)
};

struct settings {
  std::int64_t offset_s = 0;  // camera clock offset (true = camera + offset)
  int assumed_zone = 0;       // minutes east of UTC, for stamps that state none
  std::int64_t max_gap_s = kDefaultMaxGapSeconds;
  bool overwrite = false;  // match files that already have a position, and replace it
};

// The file's instant (UTC seconds) and which zone made it, before the offset.
struct instant {
  std::int64_t utc_s = 0;
  int zone = 0;
  zone_source source = zone_source::assumed;
};
[[nodiscard]] std::optional<instant> to_utc(const file_facts& f, int assumed_zone) noexcept;

enum class verdict : std::uint8_t {
  matched,     // will be written
  replace,     // has a position and `overwrite` is on: will be replaced
  located,     // has a position: skipped
  no_time,     // no capture time to match by
  outside,     // the time is outside the track (by more than the gap)
  gap,         // the time falls in a gap in the track
  unreadable,  // the file could not be read
};
[[nodiscard]] const char* verdict_name(verdict v) noexcept;  // "matched", ... (the ABI's JSON)
[[nodiscard]] bool writes(verdict v) noexcept;              // matched or replace

struct planned {
  verdict v = verdict::no_time;
  match m;        // when the time was matched (also for `located`, to show where)
  instant when;   // when it has a time
  std::int64_t true_utc_s = 0;  // when.utc_s + offset
};

[[nodiscard]] std::vector<planned> plan(const track& t, const std::vector<file_facts>& files, const settings& s);

struct tally {
  std::size_t matched = 0;  // matched + replace: the files a write changes
  std::size_t replace = 0;
  std::size_t located = 0;
  std::size_t unmatched = 0;  // no_time + outside + gap
  std::size_t no_time = 0;
  std::size_t unreadable = 0;
};
[[nodiscard]] tally count(const std::vector<planned>& p) noexcept;

}  // namespace mv::meta::gpx
