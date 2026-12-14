// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The culling set (issues #578, #579, #581, #582, #602): the pure parts both
// labs and both hosts share. GPU draws are checked on the hosts; this file
// covers the maths and the routing behind them.
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
#include <vector>

#include "edit/adjust.h"
#include "edit/histogram.h"
#include "image/colour.h"
#include "image/histogram64.h"
#include "image/linear.h"
#include "shell/commands.h"
#include "shell/cull_hud.h"
#include "shell/compare.h"
#include "shell/key_router.h"

using namespace mv::shell;

namespace {

key_event down(key k, std::uint8_t mods = mod_none) { return {k, mods, false, false}; }

view_state still() {
  view_state s;
  s.item = item_kind::still;
  return s;
}

}  // namespace

// ---------------------------------------------------------------------------
// Issue #578: compare's pinned reference.

TEST_CASE("compare pin: P pins in browse, stays trim preview in trim", "[shell][culling][compare]") {
  key_router r;
  CHECK(r.on_key(down(char_key('P')), still()).command == command_id::compare_pin);
  view_state clip;
  clip.item = item_kind::clip;
  clip.trim = true;
  CHECK(r.on_key(down(char_key('P')), clip).command == command_id::trim_preview);
  // Ctrl+P stays Print.
  CHECK(r.on_key(down(char_key('P'), mod_ctrl), still()).command == command_id::print);
}

TEST_CASE("compare pin: Esc unpins first, then leaves compare", "[shell][culling][compare]") {
  key_router r;
  view_state s = still();
  s.compare = true;
  s.compare_pinned = true;
  CHECK(resolve_back(s) == back_target::compare_unpin);
  CHECK(r.on_key(down(key::escape), s).back == back_target::compare_unpin);
  s.compare_pinned = false;
  CHECK(resolve_back(s) == back_target::compare);
  s.compare = false;
  CHECK(resolve_back(s) == back_target::none);
}

TEST_CASE("compare pin: the gallery and popups go first; window states after", "[shell][culling][compare]") {
  view_state s = still();
  s.compare = true;
  s.compare_pinned = true;
  s.fullscreen = true;
  s.slideshow = true;
  CHECK(resolve_back(s) == back_target::compare_unpin);
  view_state g = s;
  g.gallery_open = true;
  CHECK(resolve_back(g) == back_target::gallery);
  view_state p = s;
  p.popup_open = true;
  CHECK(resolve_back(p) == back_target::popup);
  // Focus in a strip returns to the canvas before compare is touched.
  view_state f = still();
  f.compare = true;
  f.focus = focus_kind::filmstrip;
  CHECK(resolve_back(f) == back_target::canvas_focus);
  // A clip never splits, so an armed compare is not a level Esc walks.
  view_state c = s;
  c.item = item_kind::clip;
  CHECK(resolve_back(c) == back_target::slideshow);
}

TEST_CASE("compare pin: the left half prefers the pin, and says so", "[shell][culling][compare]") {
  CHECK(compare_left_source(true, true) == compare_left::pinned);
  CHECK(compare_left_source(true, false) == compare_left::pinned);
  CHECK(compare_left_source(false, true) == compare_left::previous);
  CHECK(compare_left_source(false, false) == compare_left::none);
  CHECK(std::strcmp(compare_left_label(compare_left::pinned), "|  pinned") == 0);
  CHECK(std::strcmp(compare_left_label(compare_left::previous), "|  previous") == 0);
}

TEST_CASE("compare pin: a pinned frame of a burst keeps the identical view", "[shell][culling][compare]") {
  // Frame 3 pinned, frame 20 on the right: same size, so the same pan and zoom.
  const compare_camera c = linked_camera(120.0f, -40.0f, 2.0f, 8192, 5464, 8192, 5464, 900, 1000);
  CHECK(c.pan_x == 120.0f);
  CHECK(c.pan_y == -40.0f);
  CHECK(c.zoom == 2.0f);
}

// ---------------------------------------------------------------------------
// Issue #582: the cull HUD and the O overlay's histogram.

namespace {

// A photo-like frame: a diagonal ramp with a blown-out sky band (sRGB 255) and
// a crushed shadow block, so both clipping fractions are well away from 0.
mv::image::display_image test_frame(std::uint32_t w, std::uint32_t h) {
  mv::image::display_image d;
  d.width = w;
  d.height = h;
  d.rgba.resize(static_cast<std::size_t>(w) * h * 4);
  for (std::uint32_t y = 0; y < h; ++y) {
    for (std::uint32_t x = 0; x < w; ++x) {
      std::uint8_t* p = d.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4;
      const auto ramp = static_cast<std::uint8_t>((x * 255u / w + y * 128u / h) / 2u + 20u);
      p[0] = ramp;
      p[1] = static_cast<std::uint8_t>(ramp * 3u / 4u);
      p[2] = static_cast<std::uint8_t>(255u - ramp);
      p[3] = 255;
      if (y < h / 7) p[0] = p[1] = p[2] = 255;                       // blown sky
      if (y > h * 6 / 7 && x < w / 3) p[0] = p[1] = p[2] = 0;        // crushed corner
    }
  }
  return d;
}

}  // namespace

TEST_CASE("histogram64: packs the Adjust pane's layout from the same counts", "[culling][histogram]") {
  const auto d = test_frame(640, 427);
  const auto counts = mv::image::count_histogram(d.rgba.data(), d.width, d.height);
  mv::edit::histogram eh;
  eh.r = counts.r;
  eh.g = counts.g;
  eh.b = counts.b;
  eh.luma = counts.luma;
  eh.samples = counts.samples;
  const auto pane = mv::edit::pack_histogram(eh);
  const auto mine = mv::image::pack_histogram64(counts);
  REQUIRE(mine.valid);
  static_assert(mv::image::histogram64::kBins == mv::edit::kHistogramBins);
  for (std::size_t i = 0; i < pane.size(); ++i) CHECK(mine.bins[i] == pane[i]);
}

TEST_CASE("histogram64: clipped share matches the Adjust pane within 1 %", "[culling][histogram]") {
  // A 24 MP-ish frame scaled down to keep the test fast; the grid still
  // samples it sparsely (256 x 256 at most), as the upload worker does.
  const auto d = test_frame(3000, 2000);
  const auto mine = mv::image::sample_histogram(d);
  REQUIRE(mine.valid);
  auto working = mv::image::linear_from_srgb8(d.rgba, d.width, d.height, d.format);
  REQUIRE(working);
  auto pane = mv::edit::compute_histogram(*working, mv::edit::uniforms_of(mv::edit::colour{}));
  REQUIRE(pane);
  CHECK(pane->high_fraction() > 0.1f);
  CHECK(pane->low_fraction() > 0.03f);
  CHECK(std::fabs(mine.high_fraction() - pane->high_fraction()) < 0.01f);
  CHECK(std::fabs(mine.low_fraction() - pane->low_fraction()) < 0.01f);
  // The packed luma curve agrees too, bin for bin, within a few per mille.
  const auto pane_bins = mv::edit::pack_histogram(*pane);
  int far = 0;
  for (std::size_t i = 0; i < pane_bins.size(); ++i) {
    if (std::abs(static_cast<int>(mine.bins[i]) - static_cast<int>(pane_bins[i])) > 60) ++far;
  }
  CHECK(far <= 8);
}

TEST_CASE("histogram64: empty and transparent images are invalid or empty", "[culling][histogram]") {
  mv::image::display_image empty;
  CHECK_FALSE(mv::image::sample_histogram(empty).valid);
  mv::image::display_image clear;
  clear.width = clear.height = 16;
  clear.rgba.assign(16 * 16 * 4, 0);
  CHECK_FALSE(mv::image::sample_histogram(clear).valid);
}

TEST_CASE("cull HUD: words and stars for each rating and label", "[culling][hud]") {
  auto l = cull_hud_of(4, 0);
  CHECK(l.stars == 4);
  CHECK(l.show_stars);
  CHECK(std::strcmp(l.words, "") == 0);
  l = cull_hud_of(4, 1);
  CHECK(std::strcmp(l.words, "Red") == 0);
  CHECK(l.label == 1);
  l = cull_hud_of(-1, 3);
  CHECK(l.rejected);
  CHECK_FALSE(l.show_stars);
  CHECK(std::strcmp(l.words, "Rejected") == 0);
  l = cull_hud_of(0, 0);
  CHECK(std::strcmp(l.words, "No rating") == 0);
  CHECK(cull_hud_of(9, 0).stars == 5);
  CHECK(cull_hud_of(2, 77).label == 0);
}

TEST_CASE("cull HUD: label words parse as Lightroom and others write them", "[culling][hud]") {
  CHECK(cull_label_of("Red") == 1);
  CHECK(cull_label_of("yellow") == 2);
  CHECK(cull_label_of("GREEN") == 3);
  CHECK(cull_label_of("Blue") == 4);
  CHECK(cull_label_of("Purple") == 5);
  CHECK(cull_label_of("") == 0);
  CHECK(cull_label_of("Approved") == 0);
  for (std::uint8_t i = 1; i < kCullLabelCount; ++i) CHECK(cull_label_of(cull_label_name(i)) == i);
}

TEST_CASE("cull HUD: the flash holds, then fades over its tail, then is gone", "[culling][hud]") {
  const std::uint64_t until = 10'000;
  CHECK(cull_flash_alpha(until - kCullFlashMs, until) == 1.0f);
  CHECK(cull_flash_alpha(until - kCullFadeMs, until) == 1.0f);
  const float mid = cull_flash_alpha(until - kCullFadeMs / 2, until);
  CHECK(mid > 0.4f);
  CHECK(mid < 0.6f);
  CHECK(cull_flash_alpha(until, until) == 0.0f);
  CHECK(cull_flash_alpha(until + 5, until) == 0.0f);
  CHECK(cull_flash_alpha(5, 0) == 0.0f);
}

TEST_CASE("cull HUD: star points and the histogram polyline land in their boxes", "[culling][hud]") {
  float pts[20];
  cull_star_points(50.0f, 50.0f, 10.0f, pts);
  CHECK(std::fabs(pts[0] - 50.0f) < 1e-3f);   // first point straight up
  CHECK(std::fabs(pts[1] - 40.0f) < 1e-3f);
  for (int i = 0; i < 10; ++i) {
    const float r = std::hypot(pts[i * 2] - 50.0f, pts[i * 2 + 1] - 50.0f);
    CHECK(std::fabs(r - (i % 2 == 0 ? 10.0f : 4.5f)) < 1e-3f);
  }
  std::uint16_t bins[4 * kHudHistogramBins] = {};
  bins[0] = 1000;          // R bin 0 at the top
  bins[63] = 0;            // R bin 63 on the baseline
  bins[3 * 64 + 10] = 500;  // luma bin 10 half way
  float line[2 * kHudHistogramBins];
  histogram_polyline(bins, 0, 100.0f, 20.0f, 64.0f, 100.0f, line);
  CHECK(line[1] == 20.0f);
  CHECK(line[63 * 2 + 1] == 120.0f);
  CHECK(line[0] > 100.0f);
  CHECK(line[63 * 2] < 164.0f);
  histogram_polyline(bins, 3, 100.0f, 20.0f, 64.0f, 100.0f, line);
  CHECK(line[10 * 2 + 1] == 70.0f);
}
