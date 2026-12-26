// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging. The parser (meta/gpx.h), matching (interpolation,
// the gap, the camera clock offset, zones), "set from this photo", the plan,
// and the worker half (meta/geotag.h): a file's capture time and stated zone,
// the write through the checked writer, and its one-step undo.
#include <catch2/catch_test_macros.hpp>

#include <exiv2/exiv2.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "fixtures.h"
#include "io/file.h"
#include "meta/geotag.h"
#include "meta/gpx.h"
#include "meta/meta.h"
#include "meta/write.h"

namespace {

namespace fs = std::filesystem;
namespace gpx = mv::meta::gpx;

bool near(double a, double b, double eps = 1e-7) { return std::fabs(a - b) < eps; }

std::int64_t utc(const char* iso) {
  const auto t = gpx::parse_time(iso);
  REQUIRE(t);
  return *t;
}

// Two fixes 100 s apart, a third 20 minutes later: a gap.
constexpr const char* kTrack = R"(<?xml version="1.0" encoding="UTF-8"?>
<gpx version="1.1" creator="test" xmlns="http://www.topografix.com/GPX/1/1">
  <metadata><time>2020-01-01T00:00:00Z</time></metadata>
  <trk><name>Walk</name><trkseg>
    <trkpt lat="38.0" lon="-9.0"><ele>10</ele><time>2024-05-01T12:00:00Z</time></trkpt>
    <trkpt lat="38.1" lon="-9.1"><ele>20</ele><time>2024-05-01T12:01:40Z</time></trkpt>
    <trkpt lat="38.2" lon="-9.2"><time>2024-05-01T12:21:40Z</time></trkpt>
  </trkseg></trk>
</gpx>)";

gpx::track track_of(const char* xml) {
  auto t = gpx::parse(xml);
  REQUIRE(t);
  return *t;
}

}  // namespace

TEST_CASE("gpx: a GPX 1.1 track's points, times and elevations", "[meta][gpx]") {
  const gpx::track t = track_of(kTrack);
  REQUIRE(t.points.size() == 3);
  CHECK(t.tracks == 1);
  CHECK(t.segments == 1);
  CHECK(t.skipped == 0);
  CHECK_FALSE(t.from_waypoints);
  CHECK(t.points[0].t_ms == utc("2024-05-01T12:00:00Z"));
  CHECK(near(t.points[1].lat, 38.1));
  CHECK(near(t.points[1].lon, -9.1));
  REQUIRE(t.points[1].ele);
  CHECK(near(*t.points[1].ele, 20));
  CHECK_FALSE(t.points[2].ele);  // missing elevation is fine
}

TEST_CASE("gpx: GPX 1.0, several tracks and segments, unsorted points, prefixes", "[meta][gpx]") {
  const char* xml = R"(<gpx:gpx version="1.0" xmlns:gpx="http://www.topografix.com/GPX/1/0">
  <!-- a comment with <trkpt lat="0" lon="0"> inside -->
  <gpx:trk><gpx:trkseg>
    <gpx:trkpt lon='2.0' lat='48.0'><gpx:time>2024-05-01T10:00:20Z</gpx:time></gpx:trkpt>
  </gpx:trkseg><gpx:trkseg>
    <gpx:trkpt lat="48.0" lon="1.0"><gpx:time><![CDATA[2024-05-01T10:00:00Z]]></gpx:time></gpx:trkpt>
  </gpx:trkseg></gpx:trk>
  <gpx:trk><gpx:trkseg>
    <gpx:trkpt lat="48.0" lon="3.0"><gpx:time>2024-05-01T12:00:10+02:00</gpx:time></gpx:trkpt>
    <gpx:trkpt lat="49.0" lon="3.0"><gpx:time>2024-05-01T10:00:10Z</gpx:time></gpx:trkpt>
    <gpx:trkpt lat="91.0" lon="3.0"><gpx:time>2024-05-01T10:00:30Z</gpx:time></gpx:trkpt>
    <gpx:trkpt lat="48.0" lon="3.0"/>
  </gpx:trkseg></gpx:trk>
</gpx:gpx>)";
  const gpx::track t = track_of(xml);
  CHECK(t.tracks == 2);
  CHECK(t.segments == 3);
  CHECK(t.skipped == 2);  // latitude out of range; no time
  REQUIRE(t.points.size() == 3);  // two fixes at 10:00:10 UTC: the first read wins
  CHECK(near(t.points[0].lon, 1.0));
  CHECK(near(t.points[1].lon, 3.0));
  CHECK(near(t.points[1].lat, 48.0));
  CHECK(near(t.points[2].lon, 2.0));
}

TEST_CASE("gpx: waypoints stand in only when no track point has a time", "[meta][gpx]") {
  const char* xml = R"(<gpx><wpt lat="1" lon="2"><time>2024-01-01T00:00:00Z</time></wpt>
    <wpt lat="5" lon="6"><name>no time</name></wpt></gpx>)";
  const gpx::track t = track_of(xml);
  CHECK(t.from_waypoints);
  REQUIRE(t.points.size() == 1);
  const char* both = R"(<gpx><wpt lat="1" lon="2"><time>2024-01-01T00:00:00Z</time></wpt>
    <trk><trkseg><trkpt lat="3" lon="4"><time>2024-01-01T00:00:00Z</time></trkpt></trkseg></trk></gpx>)";
  const gpx::track u = track_of(both);
  CHECK_FALSE(u.from_waypoints);
  REQUIRE(u.points.size() == 1);
  CHECK(near(u.points[0].lat, 3));
}

TEST_CASE("gpx: not a GPX, empty, truncated", "[meta][gpx]") {
  CHECK(gpx::parse("<kml><Placemark/></kml>").error() == mv::status::unsupported_format);
  CHECK(gpx::parse("").error() == mv::status::unsupported_format);
  const gpx::track empty = track_of("<gpx></gpx>");
  CHECK(empty.points.empty());
  // Cut off inside a point: what was read so far is kept.
  const gpx::track cut = track_of(R"(<gpx><trk><trkseg><trkpt lat="1" lon="2"><time>2024-01-01T00:00:00Z</time>)");
  CHECK(cut.points.size() == 1);
  CHECK(track_of(R"(<gpx><trkpt lat="1" lon="2)").points.empty());
}

TEST_CASE("gpx: times, zones and offsets", "[meta][gpx]") {
  CHECK(gpx::parse_time("1970-01-01T00:00:00Z") == 0);
  CHECK(gpx::parse_time("1970-01-01T00:00:01.250Z") == 1250);
  CHECK(gpx::parse_time("1970-01-01T02:00:00+02:00") == 0);
  CHECK(gpx::parse_time("1970-01-01T00:00:00-0130") == 90 * 60 * 1000);
  CHECK(gpx::parse_time("1970-01-01T00:00:00") == 0);  // no zone: GPX says UTC
  CHECK_FALSE(gpx::parse_time("1970-13-01T00:00:00Z"));
  CHECK_FALSE(gpx::parse_time("yesterday"));
  CHECK_FALSE(gpx::parse_time("1970-01-01T00:00:00Zjunk"));

  CHECK(gpx::zone_of("+02:00") == 120);
  CHECK(gpx::zone_of("-05:30") == -330);
  CHECK(gpx::zone_of("+0100") == 60);
  CHECK(gpx::zone_of("Z") == 0);
  CHECK(gpx::zone_of("2024-05-01T14:03:22+02:00") == 120);
  CHECK(gpx::zone_of("2024-05-01T12:03:22.000000Z") == 0);
  CHECK_FALSE(gpx::zone_of("2024-05-01"));            // a date's '-' is no zone
  CHECK_FALSE(gpx::zone_of("2024:05:01 14:03:22"));   // EXIF: none stated
  CHECK_FALSE(gpx::zone_of("   :  "));                // EXIF's blank placeholder
  CHECK(gpx::format_zone(120) == "UTC+02:00");
  CHECK(gpx::format_zone(-330) == "UTC-05:30");
  CHECK(gpx::format_zone(0) == "UTC");

  CHECK(gpx::parse_offset("+1:02:03") == 3723);
  CHECK(gpx::parse_offset("-0:45") == -2700);
  CHECK(gpx::parse_offset("90") == 90);
  CHECK(gpx::parse_offset("90s") == 90);
  CHECK(gpx::parse_offset("-2h") == -7200);
  CHECK(gpx::parse_offset("1h 5m 3s") == 3903);
  CHECK(gpx::parse_offset("1 hour 2 min") == 3720);
  CHECK_FALSE(gpx::parse_offset("1:75"));
  CHECK_FALSE(gpx::parse_offset("1 2"));
  CHECK_FALSE(gpx::parse_offset("soon"));
  CHECK_FALSE(gpx::parse_offset(""));
  CHECK(gpx::format_offset(3723) == "+01:02:03");
  CHECK(gpx::format_offset(-2700) == "-00:45:00");
  CHECK(gpx::format_clock(0) == "1970-01-01 00:00:00");
  CHECK(gpx::format_clock(utc("2024-02-29T23:59:58Z") / 1000) == "2024-02-29 23:59:58");
  CHECK(gpx::format_fixed(-9.39070004, 7) == "-9.3907000");
  CHECK(gpx::format_fixed(-0.00000001, 7) == "0.0000000");
}

TEST_CASE("gpx: interpolation between the fixes either side", "[meta][gpx][match]") {
  const gpx::track t = track_of(kTrack);
  // A quarter of the way from 12:00:00 to 12:01:40.
  const gpx::match m = gpx::locate(t, utc("2024-05-01T12:00:25Z"));
  REQUIRE(m.why == gpx::miss::none);
  CHECK(m.by == gpx::how::interpolated);
  CHECK(near(m.at.lat, 38.025));
  CHECK(near(m.at.lon, -9.025));
  REQUIRE(m.at.altitude);
  CHECK(near(*m.at.altitude, 12.5));
  CHECK(m.gap_ms == 25000);
  // Exactly on a fix.
  const gpx::match e = gpx::locate(t, utc("2024-05-01T12:01:40Z"));
  CHECK(e.by == gpx::how::exact);
  CHECK(near(e.at.lat, 38.1));
}

TEST_CASE("gpx: the maximum gap leaves a file unmatched", "[meta][gpx][match]") {
  const gpx::track t = track_of(kTrack);
  // 12:01:40 -> 12:21:40 is 20 minutes: wider than the default 5.
  const gpx::match mid = gpx::locate(t, utc("2024-05-01T12:11:40Z"));
  CHECK(mid.why == gpx::miss::gap);
  // Near enough to one side: that fix.
  const gpx::match near_end = gpx::locate(t, utc("2024-05-01T12:04:00Z"));
  REQUIRE(near_end.why == gpx::miss::none);
  CHECK(near_end.by == gpx::how::nearest);
  CHECK(near(near_end.at.lat, 38.1));
  CHECK(near_end.gap_ms == 140000);
  // With a 30-minute gap the 20-minute leg interpolates.
  const gpx::match wide = gpx::locate(t, utc("2024-05-01T12:11:40Z"), 30 * 60);
  REQUIRE(wide.why == gpx::miss::none);
  CHECK(wide.by == gpx::how::interpolated);
  CHECK(near(wide.at.lat, 38.15));
  // Before the start and after the end.
  CHECK(gpx::locate(t, utc("2024-05-01T11:56:00Z")).why == gpx::miss::none);
  CHECK(gpx::locate(t, utc("2024-05-01T11:54:59Z")).why == gpx::miss::outside);
  CHECK(gpx::locate(t, utc("2024-05-01T12:27:00Z")).why == gpx::miss::outside);
  CHECK(gpx::locate(t, utc("2024-05-01T12:00:00Z"), 0).by == gpx::how::exact);
  CHECK(gpx::locate(gpx::track{}, 0).why == gpx::miss::empty);
}

TEST_CASE("gpx: interpolation goes the short way round the antimeridian", "[meta][gpx][match]") {
  const gpx::track t = track_of(R"(<gpx><trk><trkseg>
    <trkpt lat="0" lon="179.5"><time>2024-01-01T00:00:00Z</time></trkpt>
    <trkpt lat="0" lon="-179.5"><time>2024-01-01T00:01:00Z</time></trkpt></trkseg></trk></gpx>)");
  const gpx::match m = gpx::locate(t, utc("2024-01-01T00:00:45Z"));
  REQUIRE(m.why == gpx::miss::none);
  CHECK(near(m.at.lon, -179.75));
}

TEST_CASE("gpx: capture times in UTC, from the file's zone, a clip's or the assumed one", "[meta][gpx][zone]") {
  gpx::file_facts f;
  f.wall_key = utc("2024-05-01T14:00:25Z") / 1000;  // the camera's clock read "as if UTC"
  // No zone stated: the assumed one.
  auto a = gpx::to_utc(f, 120);
  REQUIRE(a);
  CHECK(a->source == gpx::zone_source::assumed);
  CHECK(a->utc_s == utc("2024-05-01T12:00:25Z") / 1000);
  // OffsetTimeOriginal wins over the assumption.
  f.file_zone = 60;
  a = gpx::to_utc(f, 120);
  CHECK(a->source == gpx::zone_source::file);
  CHECK(a->utc_s == utc("2024-05-01T13:00:25Z") / 1000);
  // A clip with no zone: QuickTime's UTC.
  gpx::file_facts c;
  c.is_clip = true;
  c.wall_key = utc("2024-05-01T12:00:25Z") / 1000;
  a = gpx::to_utc(c, 120);
  CHECK(a->source == gpx::zone_source::clip);
  CHECK(a->utc_s == *c.wall_key);
  CHECK_FALSE(gpx::to_utc(gpx::file_facts{}, 0));
}

TEST_CASE("gpx: the plan with a camera clock offset, located files and the gap", "[meta][gpx][plan]") {
  const gpx::track t = track_of(kTrack);
  std::vector<gpx::file_facts> files(6);
  // Local time UTC+2, the camera 30 s slow.
  files[0].wall_key = utc("2024-05-01T13:59:55Z") / 1000;  // 12:00:25 UTC after the offset
  files[1].wall_key = utc("2024-05-01T13:59:55Z") / 1000;
  files[1].where = mv::meta::geo_point{1, 2, std::nullopt};  // already located
  files[2].wall_key = utc("2024-05-01T14:11:10Z") / 1000;   // in the 20-minute gap
  files[3] = {};                                             // no capture time
  files[4].readable = false;
  files[5].wall_key = utc("2024-05-01T23:00:00Z") / 1000;   // long after the track
  gpx::settings s;
  s.assumed_zone = 120;
  s.offset_s = 30;
  auto p = gpx::plan(t, files, s);
  REQUIRE(p.size() == 6);
  CHECK(p[0].v == gpx::verdict::matched);
  CHECK(near(p[0].m.at.lat, 38.025));
  CHECK(p[0].true_utc_s == utc("2024-05-01T12:00:25Z") / 1000);
  CHECK(p[1].v == gpx::verdict::located);
  CHECK(p[2].v == gpx::verdict::gap);
  CHECK(p[3].v == gpx::verdict::no_time);
  CHECK(p[4].v == gpx::verdict::unreadable);
  CHECK(p[5].v == gpx::verdict::outside);
  gpx::tally n = gpx::count(p);
  CHECK(n.matched == 1);
  CHECK(n.located == 1);
  CHECK(n.unmatched == 3);
  CHECK(n.no_time == 1);
  CHECK(n.unreadable == 1);

  // Without the offset the first file is 5 s before the first fix: within
  // the gap, so it takes that fix.
  s.offset_s = 0;
  p = gpx::plan(t, files, s);
  CHECK(p[0].v == gpx::verdict::matched);
  CHECK(p[0].m.by == gpx::how::nearest);
  CHECK(near(p[0].m.at.lat, 38.0));

  // Overwrite: the located file is replaced.
  s.offset_s = 30;
  s.overwrite = true;
  p = gpx::plan(t, files, s);
  CHECK(p[1].v == gpx::verdict::replace);
  CHECK(gpx::writes(p[1].v));
  n = gpx::count(p);
  CHECK(n.matched == 2);
  CHECK(n.replace == 1);
}

TEST_CASE("gpx: set the offset from a photo whose place is known", "[meta][gpx][offset]") {
  const gpx::track t = track_of(kTrack);
  // The photo was taken at the quarter point (passed at 12:00:25 UTC), and
  // the camera says 11:58:00 UTC: its clock was 145 s behind.
  const auto e = gpx::offset_from(t, utc("2024-05-01T11:58:00Z"), 38.025, -9.025);
  REQUIRE(e);
  CHECK(e->offset_s == 145);
  CHECK(e->distance_m < 1.0);
  CHECK(e->track_ms == utc("2024-05-01T12:00:25Z"));
  // A camera running ahead gives a negative offset.
  const auto ahead = gpx::offset_from(t, utc("2024-05-01T13:00:25Z"), 38.025, -9.025);
  REQUIRE(ahead);
  CHECK(ahead->offset_s == -3600);
  CHECK_FALSE(gpx::offset_from(gpx::track{}, 0, 0, 0));
}

TEST_CASE("gpx: a track that passes a place twice takes the pass nearest the camera's time", "[meta][gpx][offset]") {
  // Out along a line and back along it.
  const gpx::track t = track_of(R"(<gpx><trk><trkseg>
    <trkpt lat="0" lon="0"><time>2024-01-01T10:00:00Z</time></trkpt>
    <trkpt lat="0" lon="0.01"><time>2024-01-01T10:10:00Z</time></trkpt>
    <trkpt lat="0" lon="0"><time>2024-01-01T10:20:00Z</time></trkpt></trkseg></trk></gpx>)");
  // The midpoint is passed at 10:05 and 10:15.
  const auto early = gpx::offset_from(t, utc("2024-01-01T10:06:00Z"), 0, 0.005);
  REQUIRE(early);
  CHECK(early->offset_s == -60);
  const auto late = gpx::offset_from(t, utc("2024-01-01T10:14:30Z"), 0, 0.005);
  REQUIRE(late);
  CHECK(late->offset_s == 30);
}

// ---- The worker half: real files -------------------------------------------------

namespace {

struct scratch_dir {
  fs::path dir;
  explicit scratch_dir(const std::string& name) {
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() /
          ("mv_meta_gpx_" + name + "_" + std::to_string(stamp) + "_" + std::to_string(counter++));
    fs::remove_all(dir);
    fs::create_directories(dir);
  }
  ~scratch_dir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  [[nodiscard]] std::string path(const std::string& file) const { return (dir / file).string(); }
  [[nodiscard]] std::string snapshots() const { return (dir / "snapshots").string(); }
  void write(const std::string& file, const std::vector<std::uint8_t>& bytes) const {
    std::ofstream f(dir / file, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  [[nodiscard]] std::vector<std::uint8_t> read(const std::string& file) const {
    auto b = mv::io::read_all((dir / file).string());
    return b ? *b : std::vector<std::uint8_t>{};
  }
};

std::vector<std::uint8_t> bytes_of(Exiv2::Image& image) {
  Exiv2::BasicIo& io = image.io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

// A camera JPEG taken at `stamp` (EXIF form), with OffsetTimeOriginal when
// `zone` is not empty, and a fix when `gps`.
std::vector<std::uint8_t> camera_jpeg(const char* stamp, const char* zone, bool gps) {
  std::vector<std::uint8_t> rgb(64 * 48 * 3, 128);
  const auto base = fixtures::jpeg_rgb(64, 48, rgb.data());
  auto image = Exiv2::ImageFactory::open(base.data(), base.size());
  Exiv2::ExifData exif;
  exif["Exif.Image.Make"] = "ACME";
  exif["Exif.Photo.DateTimeOriginal"] = stamp;
  if (zone && *zone) exif["Exif.Photo.OffsetTimeOriginal"] = zone;
  if (gps) {
    exif["Exif.GPSInfo.GPSLatitudeRef"] = "N";
    exif["Exif.GPSInfo.GPSLatitude"].setValue("48/1 51/1 3024/100");
    exif["Exif.GPSInfo.GPSLongitudeRef"] = "E";
    exif["Exif.GPSInfo.GPSLongitude"].setValue("2/1 17/1 4020/100");
  }
  image->setExifData(exif);
  image->writeMetadata();
  return bytes_of(*image);
}

}  // namespace

TEST_CASE("geotag: a file's capture time and the zone it states", "[meta][gpx][geotag]") {
  scratch_dir d("facts");
  d.write("a.jpg", camera_jpeg("2024:05:01 14:00:25", "+02:00", false));
  d.write("b.jpg", camera_jpeg("2024:05:01 14:00:25", "", true));
  const gpx::file_facts a = mv::meta::geotag::read_facts(d.path("a.jpg"));
  CHECK(a.readable);
  CHECK_FALSE(a.is_clip);
  REQUIRE(a.wall_key);
  CHECK(*a.wall_key == utc("2024-05-01T14:00:25Z") / 1000);
  CHECK(a.file_zone == 120);
  CHECK_FALSE(a.where);
  const gpx::file_facts b = mv::meta::geotag::read_facts(d.path("b.jpg"));
  CHECK_FALSE(b.file_zone);
  REQUIRE(b.where);
  CHECK(near(b.where->lat, 48.0 + 51.0 / 60 + 30.24 / 3600, 1e-6));
  CHECK_FALSE(mv::meta::geotag::read_facts(d.path("missing.jpg")).readable);
}

TEST_CASE("geotag: write a plan, read it back, undo it byte for byte", "[meta][gpx][geotag][write]") {
  scratch_dir d("write");
  mv::meta::reset_snapshot_session();
  const auto a0 = camera_jpeg("2024:05:01 14:00:25", "+02:00", false);
  const auto b0 = camera_jpeg("2024:05:01 14:00:25", "", true);
  // A PNG is written through its sidecar.
  std::vector<std::uint8_t> rgba(16 * 16 * 4, 200);
  d.write("a.jpg", a0);
  d.write("b.jpg", b0);
  d.write("c.png", fixtures::png_rgba(16, 16, rgba.data()));
  const gpx::track t = track_of(kTrack);

  std::vector<gpx::file_facts> files = {mv::meta::geotag::read_facts(d.path("a.jpg")),
                                        mv::meta::geotag::read_facts(d.path("b.jpg")),
                                        mv::meta::geotag::read_facts(d.path("c.png"))};
  CHECK_FALSE(files[2].wall_key);  // no stamp: never written
  gpx::settings s;
  s.assumed_zone = 120;
  auto p = gpx::plan(t, files, s);
  REQUIRE(p[0].v == gpx::verdict::matched);
  REQUIRE(p[1].v == gpx::verdict::located);  // never overwritten unless asked
  REQUIRE(p[2].v == gpx::verdict::no_time);

  auto rep = mv::meta::geotag::write_plan(files, p, d.snapshots());
  REQUIRE(rep.failed.empty());
  REQUIRE(rep.written.size() == 1);
  CHECK(rep.written[0].by_revert);
  CHECK(d.read("b.jpg") == b0);

  auto m = mv::meta::read(d.path("a.jpg"));
  REQUIRE(m);
  REQUIRE(m->s.where);
  CHECK(near(m->s.where->lat, 38.025, 1e-5));
  CHECK(near(m->s.where->lon, -9.025, 1e-5));
  REQUIRE(m->s.where->altitude);
  CHECK(near(*m->s.where->altitude, 12.5, 0.01));

  const auto undone = mv::meta::geotag::undo(rep.written, d.snapshots());
  CHECK(undone.undone == 1);
  CHECK(undone.failed.empty());
  CHECK(d.read("a.jpg") == a0);

  // Overwrite, asked for: b's fix is replaced. A file already written this
  // session is undone by putting its old position back.
  REQUIRE(mv::meta::write(d.path("b.jpg"), [] {
    mv::meta::write_fields f;
    f.rating = mv::meta::change<int>::to(3);
    return f;
  }(), d.snapshots()));
  files[1] = mv::meta::geotag::read_facts(d.path("b.jpg"));
  s.overwrite = true;
  p = gpx::plan(t, files, s);
  REQUIRE(p[1].v == gpx::verdict::replace);
  rep = mv::meta::geotag::write_plan(files, p, d.snapshots());
  REQUIRE(rep.written.size() == 2);
  CHECK_FALSE(rep.written[1].by_revert);
  auto mb = mv::meta::read(d.path("b.jpg"));
  REQUIRE(mb->s.where);
  CHECK(near(mb->s.where->lat, 38.025, 1e-5));
  REQUIRE(mv::meta::geotag::undo(rep.written, d.snapshots()).failed.empty());
  mb = mv::meta::read(d.path("b.jpg"));
  REQUIRE(mb->s.where);
  CHECK(near(mb->s.where->lat, 48.0 + 51.0 / 60 + 30.24 / 3600, 1e-6));
  CHECK(mb->s.date_taken_key == utc("2024-05-01T14:00:25Z") / 1000);
}
