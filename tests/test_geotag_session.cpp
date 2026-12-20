// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: the geotag session both chromes drive (abi/geotag_session.h):
// preview, set-from-this-photo, write and undo through the JSON the chromes
// read. Built where mv_tests compiles the session (the Mac; Windows drives the
// same code through mv_geotag_*).
#include <catch2/catch_test_macros.hpp>

#include <exiv2/exiv2.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "abi/geotag_session.h"
#include "core/json.h"
#include "fixtures.h"
#include "io/file.h"
#include "io/paths.h"
#include "meta/meta.h"
#include "meta/write.h"

namespace {

namespace fs = std::filesystem;
namespace gt = mv::abi::geotag;

struct scratch {
  fs::path dir;
  scratch() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() / ("mv_geotag_session_" + std::to_string(stamp));
    fs::create_directories(dir / "snapshots");
    mv::io::set_metadata_snapshot_dir_override((dir / "snapshots").string());
    mv::meta::reset_snapshot_session();
    gt::reset_for_tests();
  }
  ~scratch() {
    mv::io::set_metadata_snapshot_dir_override("");
    gt::set_labels_for_tests({});
    gt::reset_for_tests();
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  [[nodiscard]] std::string path(const std::string& f) const { return (dir / f).string(); }
  void put(const std::string& f, const std::string& text) const {
    std::ofstream o(dir / f, std::ios::binary);
    o << text;
  }
  void put(const std::string& f, const std::vector<std::uint8_t>& b) const {
    std::ofstream o(dir / f, std::ios::binary);
    o.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
  }
  [[nodiscard]] std::vector<std::uint8_t> read(const std::string& f) const {
    auto b = mv::io::read_all(path(f));
    return b ? *b : std::vector<std::uint8_t>{};
  }
};

std::vector<std::uint8_t> camera_jpeg(const char* stamp) {
  std::vector<std::uint8_t> rgb(32 * 24 * 3, 90);
  const auto base = fixtures::jpeg_rgb(32, 24, rgb.data());
  auto image = Exiv2::ImageFactory::open(base.data(), base.size());
  Exiv2::ExifData exif;
  exif["Exif.Photo.DateTimeOriginal"] = stamp;
  image->setExifData(exif);
  image->writeMetadata();
  Exiv2::BasicIo& io = image->io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

mv::json::value answer(const std::string& text) {
  INFO(text);
  auto v = mv::json::parse(text, 64);
  REQUIRE(v);
  REQUIRE(v->k == mv::json::kind::object);
  return *v;
}

std::string str(const mv::json::value& v, const char* key) {
  const std::string* s = v.str(key);
  return s ? *s : std::string();
}

constexpr const char* kTrack = R"(<gpx version="1.1"><trk><trkseg>
  <trkpt lat="38.0" lon="-9.0"><time>2024-05-01T12:00:00Z</time></trkpt>
  <trkpt lat="38.1" lon="-9.1"><time>2024-05-01T12:01:40Z</time></trkpt>
  <trkpt lat="40.0" lon="-8.0"><time>2024-05-01T12:03:00Z</time></trkpt>
</trkseg></trk></gpx>)";

std::string request(const scratch& s, const std::vector<std::string>& files, const std::string& extra = "") {
  std::string r = "{\"gpx\":\"" + s.path("walk.gpx") + "\",\"zone_min\":120,\"files\":[";
  for (std::size_t i = 0; i < files.size(); ++i) r += (i ? ",\"" : "\"") + s.path(files[i]) + "\"";
  return r + "]" + extra + "}";
}

}  // namespace

TEST_CASE("geotag session: preview groups by place, write, undo", "[geotag][session]") {
  scratch s;
  s.put("walk.gpx", kTrack);
  const auto a0 = camera_jpeg("2024:05:01 14:00:25");  // local UTC+2: 12:00:25 UTC
  const auto b0 = camera_jpeg("2024:05:01 14:00:50");
  const auto c0 = camera_jpeg("2024:05:01 14:02:30");
  const auto d0 = camera_jpeg("2024:05:01 18:00:00");  // after the track
  s.put("a.jpg", a0);
  s.put("b.jpg", b0);
  s.put("c.jpg", c0);
  s.put("d.jpg", d0);
  gt::set_labels_for_tests([](const std::vector<std::pair<double, double>>& pts)
                               -> mv::result<std::vector<std::string>> {
    std::vector<std::string> out;
    for (const auto& pt : pts) out.push_back(pt.first < 39 ? "Sintra, Portugal" : "Coimbra, Portugal");
    return out;
  });

  const auto files = std::vector<std::string>{"a.jpg", "b.jpg", "c.jpg", "d.jpg"};
  const auto pv = answer(gt::preview(request(s, files)));
  CHECK(str(pv, "error").empty());
  CHECK(pv.integer("matched") == 3);
  CHECK(pv.integer("unmatched") == 1);
  CHECK(pv.integer("located") == 0);
  CHECK(str(pv, "zone") == "UTC+02:00");
  CHECK(pv.boolean("places") == true);
  const mv::json::value* groups = pv.find("groups");
  REQUIRE(groups);
  REQUIRE(groups->a.size() == 2);
  CHECK(str(groups->a[0], "place") == "Sintra, Portugal");
  CHECK(groups->a[0].integer("count") == 2);
  CHECK(str(groups->a[1], "place") == "Coimbra, Portugal");
  const mv::json::value* list = pv.find("files");
  REQUIRE(list);
  REQUIRE(list->a.size() == 4);
  CHECK(str(list->a[0], "state") == "matched");
  CHECK(str(list->a[0], "zone_from") == "assumed");
  CHECK(str(list->a[3], "state") == "outside");
  CHECK(s.read("a.jpg") == a0);  // a preview writes nothing

  const auto w = answer(gt::write(request(s, files)));
  CHECK(str(w, "error").empty());
  CHECK(w.integer("written") == 3);
  CHECK(gt::can_undo());
  auto m = mv::meta::read(s.path("a.jpg"));
  REQUIRE(m);
  REQUIRE(m->s.where);
  CHECK(std::fabs(m->s.where->lat - 38.025) < 1e-5);
  CHECK(s.read("d.jpg") == d0);

  // Written files are located now: a second preview skips them.
  const auto again = answer(gt::preview(request(s, files)));
  CHECK(again.integer("located") == 3);
  CHECK(again.integer("matched") == 0);

  const auto u = answer(gt::undo());
  CHECK(str(u, "error").empty());
  CHECK(u.integer("undone") == 3);
  CHECK_FALSE(gt::can_undo());
  CHECK(s.read("a.jpg") == a0);
  CHECK(s.read("b.jpg") == b0);
  CHECK(s.read("c.jpg") == c0);
  CHECK(str(answer(gt::undo()), "error") == "There is nothing to undo");
}

TEST_CASE("geotag session: set the offset from a photo, then match with it", "[geotag][session]") {
  scratch s;
  s.put("walk.gpx", kTrack);
  // The camera runs 10 minutes slow: it says 13:50:25 for 12:00:25 UTC at +2.
  s.put("a.jpg", camera_jpeg("2024:05:01 13:50:25"));
  gt::set_labels_for_tests([](const std::vector<std::pair<double, double>>&) -> mv::result<std::vector<std::string>> {
    return mv::err(mv::status::not_found);  // no Places add-on
  });
  const auto o = answer(gt::offset_from("{\"gpx\":\"" + s.path("walk.gpx") + "\",\"zone_min\":120,\"file\":\"" +
                                        s.path("a.jpg") + "\",\"point\":\"38.025, -9.025\"}"));
  CHECK(str(o, "error").empty());
  CHECK(o.integer("offset_s") == 600);
  CHECK(str(o, "offset") == "+00:10:00");

  const auto off = answer(gt::preview(request(s, {"a.jpg"})));
  CHECK(off.integer("matched") == 0);
  const auto on = answer(gt::preview(request(s, {"a.jpg"}, ",\"offset_s\":600")));
  CHECK(on.integer("matched") == 1);
  CHECK(on.boolean("places") == false);

  // A photo with no place given and none of its own.
  const auto no_place = answer(gt::offset_from("{\"gpx\":\"" + s.path("walk.gpx") + "\",\"file\":\"" +
                                               s.path("a.jpg") + "\",\"point\":\"\"}"));
  CHECK(str(no_place, "error") == "Say where this photo was taken");
}

TEST_CASE("geotag session: a position added to a sidecar since the preview is kept", "[geotag][session]") {
  scratch s;
  s.put("walk.gpx", kTrack);
  s.put("a.jpg", camera_jpeg("2024:05:01 14:00:25"));
  CHECK(answer(gt::preview(request(s, {"a.jpg"}))).integer("matched") == 1);  // its facts are cached
  // What the Location row or another app leaves beside a RAW: the file's own stamp does not move.
  s.put("a.xmp", R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
<rdf:Description xmlns:exif="http://ns.adobe.com/exif/1.0/" exif:GPSLatitude="51,30.000000N" exif:GPSLongitude="0,6.000000W"/>
</rdf:RDF></x:xmpmeta>)");
  const auto pv = answer(gt::preview(request(s, {"a.jpg"})));
  CHECK(pv.integer("matched") == 0);
  CHECK(pv.integer("located") == 1);
  CHECK(answer(gt::write(request(s, {"a.jpg"}))).integer("written") == 0);
}

TEST_CASE("geotag session: undo keeps a rating given after the geotag", "[geotag][session]") {
  scratch s;
  s.put("walk.gpx", kTrack);
  s.put("a.jpg", camera_jpeg("2024:05:01 14:00:25"));
  const auto w = answer(gt::write(request(s, {"a.jpg"})));
  REQUIRE(w.integer("written") == 1);
  // The stamps a host files its edits by, before and after.
  const mv::json::value* changed = w.find("changed");
  REQUIRE(changed);
  REQUIRE(changed->a.size() == 1);
  CHECK(str(changed->a[0], "path") == s.path("a.jpg"));
  CHECK(changed->a[0].integer("size") == static_cast<std::int64_t>(fs::file_size(s.path("a.jpg"))));
  CHECK(changed->a[0].integer("old_size") != changed->a[0].integer("size"));

  mv::meta::write_fields rating;
  rating.rating = mv::meta::change<int>::to(4);
  REQUIRE(mv::meta::write(s.path("a.jpg"), rating, (s.dir / "snapshots").string()));
  CHECK(answer(gt::undo()).integer("undone") == 1);
  const auto m = mv::meta::read(s.path("a.jpg"));
  REQUIRE(m);
  CHECK_FALSE(m->s.where);
  CHECK(m->s.rating == 4);
}

TEST_CASE("geotag session: errors a person can act on", "[geotag][session]") {
  scratch s;
  CHECK(str(answer(gt::preview("not json")), "error") == "Bad request");
  CHECK(str(answer(gt::preview("{\"files\":[]}")), "error") == "Choose a GPX track log");
  s.put("x.gpx", "<kml/>");
  CHECK(str(answer(gt::preview("{\"gpx\":\"" + s.path("x.gpx") + "\"}")), "error") == "That is not a GPX file");
  CHECK(str(answer(gt::preview("{\"gpx\":\"" + s.path("missing.gpx") + "\"}")), "error") ==
        "The track log cannot be read");
}
