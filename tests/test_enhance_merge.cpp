// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's merge tools (docs/design/29 "Merge"), without a host: which photos
// go together, from their tags; the alignment and weighting maths; the Merge
// card and its run through the engine with a fake runner; the host's command;
// and, where this build has OpenCV, each merge on a drawn scene whose answer
// is known. Real photos: tests/test_enhance_merge_media.cpp.
#include "catch_compat.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <mediaviewer/mediaviewer_addon.h>

#include "addons/enhance/engine.h"
#include "addons/enhance/merge.h"
#include "addons/enhance/merge_groups.h"
#include "core/json.h"
#include "import_fixture.h"
#include "shell/enhance_run.h"

using namespace mv::enhance;
namespace mg = mv::enhance::merge;

namespace {

mg::shot shot_at(const char* path, std::int64_t ms, double exposure_s, double bias = 0) {
  mg::shot s;
  s.path = path;
  s.taken_ms = 1'700'000'000'000 + ms;
  s.exposure_s = exposure_s;
  s.aperture = 8;
  s.iso = 100;
  s.bias_ev = bias;
  s.has_bias = true;
  s.focal_mm = 35;
  s.camera = "Camera";
  s.lens = "35mm";
  s.width = 6000;
  s.height = 4000;
  return s;
}

}  // namespace

TEST_CASE("merge groups: tags become a shot", "[enhance][merge]") {
  CHECK(*mg::rational("1/250") == Catch::Approx(0.004));
  CHECK(*mg::rational("-2/3") == Catch::Approx(-0.6667).margin(1e-3));
  CHECK(*mg::rational("28") == 28.0);
  CHECK(*mg::rational("2.8") == Catch::Approx(2.8));
  CHECK_FALSE(mg::rational(""));
  CHECK_FALSE(mg::rational("fast"));
  CHECK_FALSE(mg::rational("1/0x"));
  // One second apart, and the sub-second forms cameras write.
  const auto t = mg::taken_ms_of("2026:05:01 14:03:22", "");
  CHECK(mg::taken_ms_of("2026:05:01 14:03:23", "") == t + 1000);
  CHECK(mg::taken_ms_of("2026:05:01 14:03:22", "345") == t + 345);
  CHECK(mg::taken_ms_of("2026:05:01 14:03:22", "5") == t + 500);
  CHECK(mg::taken_ms_of("2026:05:01 14:03:22", "05") == t + 50);
  CHECK(mg::taken_ms_of("2026:05:01 14:03:22", "123456") == t + 123);
  CHECK(mg::taken_ms_of("0000:00:00 00:00:00", "") == 0);
  CHECK(mg::taken_ms_of("yesterday", "") == 0);

  const std::vector<mg::tag_pair> tags = {
      {"Exif.Photo.DateTimeOriginal", "2026:05:01 14:03:22"}, {"Exif.Photo.ExposureTime", "1/250"},
      {"Exif.Photo.FNumber", "80/10"},  {"Exif.Photo.ISOSpeedRatings", "100"},
      {"Exif.Photo.ExposureBiasValue", "-6/3"}, {"Exif.Photo.ExposureMode", "2"},
      {"Exif.Image.Model", "Camera "},  {"Exif.Photo.PixelXDimension", "6000"},
      {"Exif.Photo.PixelYDimension", "4000"}, {"Exif.Image.Orientation", "6"},
      {"Exif.CanonFi.FocusDistanceUpper", "65535"}};
  const mg::shot s = mg::shot_from_tags("a.jpg", tags);
  CHECK(s.taken_ms == t);
  CHECK(s.auto_bracket);
  CHECK(s.camera == "Camera");
  CHECK(s.bias_ev == Catch::Approx(-2.0));
  CHECK(s.width == 4000u);  // upright
  CHECK(s.height == 6000u);
  CHECK(std::isinf(s.focus_m));
  // A photo made smaller since: its own size, not the camera's.
  std::vector<mg::tag_pair> resized = tags;
  resized.push_back({"File.PixelWidth", "1200"});
  resized.push_back({"File.PixelHeight", "800"});
  CHECK(mg::shot_from_tags("a.jpg", resized).height == 1200u);
  // 1/250 at f/8 is four times the light of 1/1000.
  const mg::shot fast = shot_at("b", 0, 0.001), slow = shot_at("c", 0, 0.004);
  CHECK(*mg::exposure_ev(slow) - *mg::exposure_ev(fast) == Catch::Approx(2.0));
}

TEST_CASE("merge groups: brackets from exposure, split where one repeats", "[enhance][merge]") {
  std::vector<mg::shot> s = {shot_at("1", 0, 0.004, 0),    shot_at("2", 300, 0.001, -2),  shot_at("3", 600, 0.016, 2),
                             shot_at("4", 1500, 0.004, 0), shot_at("5", 1800, 0.001, -2), shot_at("6", 2100, 0.016, 2)};
  auto g = mg::exposure_and_focus_groups(s);
  REQUIRE(g.size() == 2);
  CHECK(g[0].k == mg::kind::hdr);
  CHECK(g[0].first == 0);
  CHECK(g[0].count == 3);
  CHECK(g[1].first == 3);
  CHECK(g[1].count == 3);
  REQUIRE(mg::group_of(g, 4));
  CHECK(mg::group_of(g, 4)->first == 3);

  // The same view, the light followed by automatic exposure: not a bracket.
  for (mg::shot& x : s) x.bias_ev = 0;
  CHECK(mg::exposure_and_focus_groups(s).empty());
  // Set by hand, it is.
  for (mg::shot& x : s) x.manual = true;
  CHECK(mg::exposure_and_focus_groups(s).size() == 2);
  // The camera's bracket mode is the surest.
  for (mg::shot& x : s) x.auto_bracket = true;
  CHECK(mg::exposure_and_focus_groups(s)[0].confidence == 1.0);

  // Minutes apart, another lens, or another framing: nothing.
  std::vector<mg::shot> far = {shot_at("1", 0, 0.004, 0), shot_at("2", 60'000, 0.001, -2)};
  CHECK(mg::exposure_and_focus_groups(far).empty());
  std::vector<mg::shot> lens = {shot_at("1", 0, 0.004, 0), shot_at("2", 300, 0.001, -2)};
  lens[1].focal_mm = 50;
  CHECK(mg::exposure_and_focus_groups(lens).empty());
  std::vector<mg::shot> turned = {shot_at("1", 0, 0.004, 0), shot_at("2", 300, 0.001, -2)};
  std::swap(turned[1].width, turned[1].height);
  CHECK(mg::exposure_and_focus_groups(turned).empty());
}

TEST_CASE("merge groups: a focus stack steps one way", "[enhance][merge]") {
  std::vector<mg::shot> s;
  for (int i = 0; i < 6; ++i) {
    s.push_back(shot_at(("f" + std::to_string(i)).c_str(), i * 400, 0.004));
    s.back().focus_m = 0.30 + 0.05 * i;
  }
  auto g = mg::exposure_and_focus_groups(s);
  REQUIRE(g.size() == 1);
  CHECK(g[0].k == mg::kind::focus);
  CHECK(g[0].count == 6);
  CHECK(mg::describe(mg::kind::focus, s, false) == "6 photos focused from 0.3 m to 0.6 m");
  // Autofocus hunting to and fro is not a stack.
  s[2].focus_m = 2.0;
  s[3].focus_m = 0.31;
  for (const mg::group& x : mg::exposure_and_focus_groups(s)) CHECK(x.k != mg::kind::focus);
}

TEST_CASE("merge groups: panorama runs, confirmed by overlap", "[enhance][merge]") {
  std::vector<mg::shot> s;
  for (int i = 0; i < 5; ++i) s.push_back(shot_at(("p" + std::to_string(i)).c_str(), i * 3000, 0.004));
  const auto runs = mg::panorama_runs(s, {});
  REQUIRE(runs.size() == 1);
  CHECK(runs[0].count == 5);
  const bool ok[4] = {true, true, false, true};
  const auto split = mg::split_run(runs[0], ok);
  REQUIRE(split.size() == 2);
  CHECK(split[0].count == 3);
  CHECK(split[1].first == 3);
  CHECK(split[1].count == 2);

  CHECK(mg::overlap_ok({0.4, 0.6, true}));
  CHECK_FALSE(mg::overlap_ok({0.98, 0.01, true}));  // the same view again: a burst
  CHECK_FALSE(mg::overlap_ok({0.03, 0.97, true}));
  CHECK_FALSE(mg::overlap_ok({0.4, 0.6, false}));

  // Frames already in a bracket are not offered as a panorama too.
  const std::vector<mg::group> taken = {{mg::kind::hdr, 0, 3, 1.0}};
  const auto rest = mg::panorama_runs(s, taken);
  REQUIRE(rest.size() == 1);
  CHECK(rest[0].first == 3);
}

TEST_CASE("merge groups: what a marked set is, and one file a shot", "[enhance][merge]") {
  std::vector<mg::shot> hdr = {shot_at("1", 0, 0.004), shot_at("2", 300, 0.001)};
  CHECK(mg::guess_kind(hdr) == mg::kind::hdr);
  CHECK(mg::describe(mg::kind::hdr, hdr, true) == "2 marked photos over 2 stops");
  CHECK(mg::describe(mg::kind::hdr, hdr, false) == "A bracket of 2 photos over 2 stops");
  std::vector<mg::shot> pano = {shot_at("1", 0, 0.004), shot_at("2", 8000, 0.004)};
  CHECK(mg::guess_kind(pano) == mg::kind::panorama);
  CHECK(mg::describe(mg::kind::panorama, pano, false) == "2 overlapping photos taken over 8 seconds");
  pano[0].focus_m = 0.3;
  pano[1].focus_m = 0.5;
  CHECK(mg::guess_kind(pano) == mg::kind::focus);

  const std::vector<std::string> paths = {"/a/IMG_1.JPG", "/a/IMG_1.CR3", "/a/IMG_2.HEIC", "/b/IMG_1.jpg"};
  CHECK(mg::one_per_shot(paths) == std::vector<std::string>{"/a/IMG_1.CR3", "/a/IMG_2.HEIC", "/b/IMG_1.jpg"});
  CHECK(mg::is_raw_name("x.NEF"));
  CHECK_FALSE(mg::is_raw_name("x.jpg"));
}

TEST_CASE("merge maths: the crop, the weights and the exposure ratio", "[enhance][merge]") {
  // 6 x 4 with two corners gone: the largest rectangle is the middle's.
  const std::vector<std::uint8_t> mask = {0, 1, 1, 1, 1, 1,  //
                                          1, 1, 1, 1, 1, 1,  //
                                          1, 1, 1, 1, 1, 1,  //
                                          1, 1, 1, 1, 1, 0};
  const mg::rect r = mg::largest_rectangle(mask, 6, 4);
  CHECK(r.w * r.h == 16);
  CHECK(mg::largest_rectangle(std::vector<std::uint8_t>(12, 0), 4, 3).w == 0);
  CHECK(mg::largest_rectangle(std::vector<std::uint8_t>(12, 1), 4, 3).h == 3);
  CHECK(mg::largest_rectangle(mask, 7, 4).w == 0);  // a short mask is refused

  CHECK(mg::linear_weight(1.0f, 1.0f) == 0.0f);
  CHECK(mg::linear_weight(0.0f, 1.0f) == 0.0f);
  CHECK(mg::linear_weight(0.5f, 1.0f) == 1.0f);
  CHECK(mg::linear_weight(0.9f, 1.0f) < 1.0f);
  CHECK(mg::encoded_weight(0) == 0.0f);
  CHECK(mg::encoded_weight(255) == 0.0f);
  CHECK(mg::encoded_weight(128) > mg::encoded_weight(20));

  // Four times the light, a tenth of the pixels moved.
  std::vector<float> a, b;
  for (int i = 0; i < 1000; ++i) {
    const float v = 0.02f + 0.0002f * static_cast<float>(i);
    a.push_back(v);
    b.push_back(i % 10 == 0 ? 0.5f : v * 4);
  }
  CHECK(mg::exposure_ratio(a, b, 0.01f, 0.95f) == Catch::Approx(4.0).margin(0.01));
  CHECK(mg::exposure_ratio(std::span(a).first(20), std::span(b).first(20), 0.01f, 0.95f) == 0.0);
}

TEST_CASE("merge maths: transforms compose and scale", "[enhance][merge]") {
  const std::array<double, 9> h = {1.01, 0.02, 14, -0.01, 0.99, -9, 1e-5, -2e-5, 1};
  // A homography found at a quarter of the size, used at the full one.
  const mg::point small = mg::apply(h, {100, 50});
  const mg::point full = mg::apply(mg::scale_homography(h, 4), {400, 200});
  CHECK(full.x == Catch::Approx(4 * small.x));
  CHECK(full.y == Catch::Approx(4 * small.y));
  const std::array<double, 9> t = mg::affine3({1, 0, 5, 0, 1, -3});
  const mg::point both = mg::apply(mg::compose(t, h), {100, 50});
  CHECK(both.x == Catch::Approx(small.x + 5));
  CHECK(both.y == Catch::Approx(small.y - 3));
  CHECK(mg::affine_scale({1.02, 0, 7, 0, 1.02, 1}) == Catch::Approx(1.02));
}

TEST_CASE("merge maths: projection and tone-map exposures", "[enhance][merge]") {
  CHECK(mg::choose_projection(2.5, 0.7, false) == mg::projection::cylindrical);
  CHECK(mg::choose_projection(2.5, 1.4, false) == mg::projection::spherical);
  CHECK(mg::choose_projection(1.5, 0.7, true) == mg::projection::spherical);
  for (const float v : {0.0f, 0.001f, 0.2f, 0.7f, 1.0f}) {
    CHECK(mg::srgb_to_linear(mg::linear_to_srgb(v)) == Catch::Approx(v).margin(1e-4));
  }
  // A scene that fits a picture keeps its contrast, a third of a stop up.
  const mg::tone_curve same = mg::tone_curve::fit(std::log2(0.05), std::log2(0.2), std::log2(0.5), false);
  for (const double v : {0.05, 0.2, 0.5}) CHECK(same.at(std::log2(v)) == Catch::Approx(std::log2(v) + 1.0 / 3).margin(1e-9));
  // One that does not: its ends come in, its middle stays, and it still rises.
  const mg::tone_curve wide = mg::tone_curve::fit(-12, std::log2(0.2), 4, false);
  CHECK(wide.at(std::log2(0.2)) == Catch::Approx(std::log2(0.2) + 1.0 / 3).margin(1e-9));
  CHECK(std::exp2(wide.at(4)) < 1.02);
  CHECK(std::exp2(wide.at(4)) > 0.6);
  CHECK(wide.at(-12) > -9);
  for (double v = -16; v < 8; v += 0.25) CHECK(wide.at(v + 0.25) > wide.at(v));
}

TEST_CASE("merge: the host's command names the marks, within its size", "[enhance][merge]") {
  using mv::shell::enhance_cards_command;
  const std::vector<std::string> two = {"/a/1.jpg", "/a/\"2\".jpg"};
  const auto v = mv::json::parse(enhance_cards_command("/a/1.jpg", two), 4);
  REQUIRE(v);
  CHECK(*v->str("path") == "/a/1.jpg");
  REQUIRE(v->find("marked")->a.size() == 2);
  CHECK(v->find("marked")->a[1].s == "/a/\"2\".jpg");
  // More than a merge takes, or a screen command holds: none are named.
  CHECK(mv::json::parse(enhance_cards_command("x", std::vector<std::string>(251, "/a/1.jpg")), 4)->find("marked")->a.empty());
  CHECK(mv::json::parse(enhance_cards_command("x", std::vector<std::string>(200, std::string(400, 'p'))), 4)
            ->find("marked")->a.empty());
}

// ---- the card -----------------------------------------------------------------------

namespace {

struct card_host {
  std::mutex m;
  std::condition_variable cv;
  std::string tree;
  // Waits until the posted cards satisfy `f`.
  template <class F>
  bool wait(F f) {
    std::unique_lock lock(m);
    return cv.wait_for(lock, std::chrono::seconds(10), [&] { return f(tree); });
  }
};

struct fake_merger final : runner {
  std::mutex m;
  merge_found found;
  std::vector<std::vector<std::string>> asked;
  std::optional<job_request> started;
  job_events events;
  bool supports(model_kind, item_kind) const override { return false; }
  std::string check(const job_request&) const override { return refuse; }
  void start(job_request r, job_events ev) override {
    started = std::move(r);
    events = std::move(ev);
  }
  void cancel() override {
    if (events.done) events.done(false, "", "");
  }
  std::optional<merge_found> find_merge(const std::string&, const std::vector<std::string>& marked) override {
    std::lock_guard lock(m);
    asked.push_back(marked);
    merge_found f = found;
    if (marked.size() >= 2) {
      f.paths = marked;
      f.marked = true;
    }
    if (f.paths.size() < 2) return std::nullopt;
    return f;
  }
  std::string refuse;
};

bool has(const std::string& tree, const char* text) { return tree.find(text) != std::string::npos; }

// The host's command for `path` with these marks, as JSON: a Windows path's
// backslashes escaped, as the hosts' own writer does.
std::string marks_command(const std::string& path, const std::vector<std::string>& marked) {
  mv::json::writer w;
  w.begin_object().key("path").string(path).key("marked").begin_array();
  for (const std::string& m : marked) w.string(m);
  w.end_array().end_object();
  return w.take();
}

}  // namespace

TEST_CASE("merge card: offered for a found bracket, then the marks; its button runs it", "[enhance][merge]") {
  mv::test::scratch_dir dir("merge_card");
  namespace fs = std::filesystem;
  fs::create_directories(dir / "self");
  fs::create_directories(dir / "data");
  std::ofstream(dir / "self/manifest.json") << R"({"id":"enhance"})";
  // Only its first bytes are looked at: a JPEG.
  const std::string photo = mv::test::utf8(dir / "IMG_2.jpg");
  std::ofstream(dir / "IMG_2.jpg", std::ios::binary) << "\xFF\xD8\xFF\xE0" << std::string(64, '\0');

  card_host host;
  engine_port p;
  p.post = [&](const char*, std::uint64_t, const std::string& tree) {
    std::lock_guard lock(host.m);
    host.tree = tree;
    host.cv.notify_all();
    return true;
  };
  engine eng(std::move(p), mv::test::utf8(dir / "self"), mv::test::utf8(dir / "data"));
  auto owned = std::make_unique<fake_merger>();
  fake_merger* runner = owned.get();
  runner->found.paths = {"/a/IMG_1.jpg", photo, "/a/IMG_3.jpg"};
  runner->found.what = "A bracket of 3 photos over 4 stops";
  runner->found.width = 6000;
  runner->found.height = 4000;
  eng.set_runner(std::move(owned));

  eng.tool_opened(1, photo);
  REQUIRE(host.wait([](const std::string& t) { return has(t, "card.merge"); }));
  CHECK(has(host.tree, "Merge these 3 as HDR"));
  CHECK(has(host.tree, "A bracket of 3 photos over 4 stops"));
  CHECK(has(host.tree, "merge.deghost"));
  CHECK(has(host.tree, "eta.merge"));

  // As a panorama instead: its own choice, not HDR's. A build without
  // panoramas offers no choice and refuses the change.
  eng.event(kToolScreen, "merge.kind", MV_SLOT_EVENT_CHANGE, "\"panorama\"");
  if (mg::built(mg::kind::panorama)) {
    CHECK(has(host.tree, "Merge these 3 as a panorama"));
    CHECK(has(host.tree, "merge.canvas"));
    CHECK_FALSE(has(host.tree, "merge.look"));
    eng.event(kToolScreen, "merge.canvas", MV_SLOT_EVENT_CHANGE, "true");
    CHECK(eng.current_prefs().merge_canvas);
  } else {
    CHECK(has(host.tree, "Merge these 3 as HDR"));
    CHECK_FALSE(has(host.tree, "merge.kind"));
  }

  // Two marked photos win over what was found, and start from their own guess.
  eng.tool_command(marks_command(photo, {"/b/1.jpg", "/b/2.jpg"}));
  REQUIRE(host.wait([](const std::string& t) { return has(t, "Merge these 2 as HDR"); }));

  eng.event(kToolScreen, "go.merge", MV_SLOT_EVENT_CLICK, "");
  REQUIRE(runner->started);
  REQUIRE(runner->started->merge);
  CHECK(runner->started->merge->paths == std::vector<std::string>{"/b/1.jpg", "/b/2.jpg"});
  CHECK(runner->started->merge->k == mg::kind::hdr);
  CHECK(runner->started->merge->deghost);
  CHECK(has(host.tree, "Merging"));
  // A second click while it runs starts nothing.
  runner->started.reset();
  eng.event(kToolScreen, "go.merge", MV_SLOT_EVENT_CLICK, "");
  CHECK_FALSE(runner->started);

  // Beside its own source, which is not the photo on screen: the whole path.
  runner->events.done(true, "/b/1-hdr.jpg", "");
  CHECK(has(host.tree, "\"path\":\"/b/1-hdr.jpg\""));
  CHECK(has(host.tree, "Saved as 1-hdr.jpg"));

  // Refused: the reason, in the tool bar's line.
  runner->refuse = "Merging these needs 9.0 GB of free memory; 1.0 GB is free.";
  eng.tool_command(R"({"photo":"merge","run":true})");
  CHECK(has(host.tree, "9.0 GB of free memory"));

  // Nothing to merge: no card at all.
  {
    std::lock_guard lock(runner->m);
    runner->found.paths.clear();
  }
  eng.tool_command(marks_command(photo, {}));
  CHECK(host.wait([](const std::string& t) { return !has(t, "card.merge"); }));
}

// ---- drawn scenes, whose answer is known -----------------------------------------------

namespace {

float noise_at(int x, int y) {
  std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(y) * 668265263u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return static_cast<float>((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}
// A scene with detail at several sizes, 0..1.
float scene(double x, double y) {
  float v = 0;
  float amp = 0.5f;
  for (const int cell : {48, 24, 12, 6}) {
    const double gx = x / cell, gy = y / cell;
    const int ix = static_cast<int>(std::floor(gx)), iy = static_cast<int>(std::floor(gy));
    const auto fx = static_cast<float>(gx - ix), fy = static_cast<float>(gy - iy);
    const float a = noise_at(ix + cell * 977, iy), b = noise_at(ix + 1 + cell * 977, iy);
    const float c = noise_at(ix + cell * 977, iy + 1), d = noise_at(ix + 1 + cell * 977, iy + 1);
    v += amp * ((a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy);
    amp *= 0.5f;
  }
  return std::clamp(v, 0.0f, 1.0f);
}

[[maybe_unused]] double mean_error(const mg::merged& m, double ox, double oy, int border) {
  double sum = 0;
  std::size_t n = 0;
  for (int y = border; y < static_cast<int>(m.height) - border; ++y) {
    for (int x = border; x < static_cast<int>(m.width) - border; ++x) {
      const double got = m.pixels[(static_cast<std::size_t>(y) * m.width + static_cast<std::size_t>(x)) * m.channels + 1] / 255.0;
      sum += std::fabs(got - scene(x + ox, y + oy));
      ++n;
    }
  }
  return n ? sum / static_cast<double>(n) : 1;
}

}  // namespace

TEST_CASE("merge: a drawn bracket keeps both ends of its range", "[enhance][merge]") {
  if (!mg::available()) SKIP("built without OpenCV");
  // Left: up to 8 times the metered white. Right: 1/60 of it.
  constexpr int w = 480, h = 320;
  std::vector<mg::frame> f;
  for (const double ev : {0.0, -3.0, 3.0}) {
    mg::frame a;
    a.width = w;
    a.height = h;
    a.facts = shot_at("x", 0, 0.01 * std::exp2(ev), ev);
    const int sx = ev < 0 ? 3 : ev > 0 ? -2 : 0;  // hand-held
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const double light = (x + sx < w / 2 ? 8.0 : 0.02) * (0.2 + 0.8 * scene(x + sx, y));
        const auto v = static_cast<std::uint16_t>(std::clamp(light * std::exp2(ev), 0.0, 1.0) * 65535);
        a.linear.insert(a.linear.end(), {v, v, v});
      }
    }
    f.push_back(std::move(a));
  }
  const mg::merged m = mg::merge_hdr(f, {}, [](double) { return true; }, 4);
  INFO(m.error);
  REQUIRE(m.ok());
  CHECK(m.channels == 3);
  // Each side shows its own detail: neither blown nor black.
  for (const int x0 : {40, w / 2 + 40}) {
    double lo = 1, hi = 0, sum = 0;
    int n = 0;
    for (std::uint32_t y = 40; y < m.height - 40; ++y) {
      for (int x = x0; x < x0 + 140; ++x) {
        const double v = m.pixels[(std::size_t{y} * m.width + static_cast<std::size_t>(x)) * 3 + 1] / 255.0;
        lo = std::min(lo, v);
        hi = std::max(hi, v);
        sum += v;
        ++n;
      }
    }
    CHECK(sum / n > 0.12);
    CHECK(sum / n < 0.95);
    // Its own contrast, in stops, nearly all still there (0.2 + 0.8 x a scene
    // of about 0.2 to 0.8 is a little over one).
    CHECK(std::log2(mg::srgb_to_linear(static_cast<float>(hi)) / mg::srgb_to_linear(static_cast<float>(lo))) > 0.7);
  }
}

TEST_CASE("merge: a drawn focus stack is sharp throughout", "[enhance][merge]") {
  if (!mg::available()) SKIP("built without OpenCV");
  constexpr int w = 480, h = 320;
  const auto frame_of = [&](int which) {
    mg::frame a;
    a.width = w;
    a.height = h;
    a.facts = shot_at("x", which * 300, 0.01);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        // A third in focus a frame; elsewhere a 9 x 9 mean.
        float v = 0;
        if (x * 3 / w == which) {
          v = scene(x, y);
        } else {
          for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) v += scene(x + dx, y + dy) / 81.0f;
          }
        }
        const auto b = static_cast<std::uint8_t>(std::lround(v * 255));
        a.srgb.insert(a.srgb.end(), {b, b, b});
      }
    }
    return a;
  };
  std::vector<mg::frame> f = {frame_of(0), frame_of(1), frame_of(2)};
  const mg::merged m = mg::stack_focus(f, [](double) { return true; }, 4);
  INFO(m.error);
  REQUIRE(m.ok());
  // Cropped evenly at most a little; compare in the middle.
  const double ox = (w - static_cast<double>(m.width)) / 2, oy = (h - static_cast<double>(m.height)) / 2;
  CHECK(mean_error(m, ox, oy, 30) < 0.03);
}

TEST_CASE("merge: a drawn panorama joins, crops full, and a cancel stops it", "[enhance][merge]") {
  if (!mg::available()) SKIP("built without OpenCV");
  // Views turned about one point: a plane texture seen through a pinhole.
  constexpr int w = 480, h = 360;
  const double focal = 420;
  std::vector<mg::frame> f;
  for (const double yaw : {-0.45, 0.0, 0.45}) {
    mg::frame a;
    a.width = w;
    a.height = h;
    a.facts = shot_at("x", 0, 0.01);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const double X = (x - w / 2) / focal, Y = (y - h / 2) / focal;
        const double c = std::cos(yaw), s = std::sin(yaw);
        const double dx = c * X + s, dz = -s * X + c;
        const double lon = std::atan2(dx, dz), lat = Y / std::sqrt(dx * dx + dz * dz);
        const auto b = static_cast<std::uint8_t>(std::lround(scene(2000 + lon * focal, 2000 + lat * focal) * 255));
        a.srgb.insert(a.srgb.end(), {b, b, b});
      }
    }
    f.push_back(std::move(a));
  }
  std::vector<mg::frame> again = f;
  const mg::merged m = mg::stitch(f, {}, [](double) { return true; }, 4);
  INFO(m.error);
  REQUIRE(m.ok());
  CHECK(m.channels == 3);
  CHECK(m.left_out.empty());
  CHECK(m.width > 700u);
  CHECK(m.height > 250u);
  mg::pano_options keep;
  keep.keep_canvas = true;
  std::vector<mg::frame> third = again;
  const mg::merged full = mg::stitch(again, keep, [](double) { return true; }, 4);
  REQUIRE(full.ok());
  CHECK(full.channels == 4);
  CHECK(full.width >= m.width);
  CHECK(full.height >= m.height);

  const mg::merged stopped = mg::stitch(third, {}, [](double v) { return v < 0.2; }, 4);
  CHECK_FALSE(stopped.ok());
  CHECK(stopped.error.empty());  // a cancel, not a failure
}
