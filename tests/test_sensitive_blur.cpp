// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 sensitive content in the app: the blurred tile (image/sensitive_blur.h).
// Pure C++, made-up pixels. The set the AI pack publishes is in
// test_sensitive_set.cpp (mv_import_tests, which links mv_addon: on Windows
// mv_tests reaches the add-on host only through mediaviewer_core.dll).
#include "catch_compat.h"

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <vector>

#include "image/sensitive_blur.h"
#include "image/thumb.h"

TEST_CASE("sensitive blur: no detail survives, the colour does", "[sensitive]") {
  // A sharp checkerboard of black and white with a red half: the blur keeps
  // the halves' colours and wipes out the squares.
  mv::image::thumb_pixels t;
  t.width = 200;
  t.height = 120;
  t.rgba.resize(static_cast<std::size_t>(t.width) * t.height * 4);
  for (std::uint32_t y = 0; y < t.height; ++y) {
    for (std::uint32_t x = 0; x < t.width; ++x) {
      std::uint8_t* p = &t.rgba[(static_cast<std::size_t>(y) * t.width + x) * 4];
      const bool on = ((x / 4) + (y / 4)) % 2 == 0;
      if (x < t.width / 2) {
        p[0] = p[1] = p[2] = on ? 255 : 0;
      } else {
        p[0] = on ? 255 : 128;
        p[1] = p[2] = 0;
      }
      p[3] = 255;
    }
  }
  mv::image::blur_sensitive(t);
  // Neighbouring pixels differ by little anywhere: no square edges.
  int worst = 0;
  for (std::uint32_t y = 0; y < t.height; ++y) {
    for (std::uint32_t x = 1; x < t.width; ++x) {
      for (int c = 0; c < 3; ++c) {
        const int a = t.rgba[(static_cast<std::size_t>(y) * t.width + x) * 4 + c];
        const int b = t.rgba[(static_cast<std::size_t>(y) * t.width + x - 1) * 4 + c];
        worst = std::max(worst, std::abs(a - b));
      }
    }
  }
  CHECK(worst <= 8);
  // The left edge is grey, the right edge red.
  const std::uint8_t* left = &t.rgba[(static_cast<std::size_t>(60) * t.width + 2) * 4];
  const std::uint8_t* right = &t.rgba[(static_cast<std::size_t>(60) * t.width + t.width - 3) * 4];
  CHECK(std::abs(left[0] - 128) < 30);
  CHECK(std::abs(left[0] - left[1]) < 10);
  CHECK(right[0] > 150);
  CHECK(right[1] < 30);
  CHECK(right[3] == 255);

  // An empty image is left alone.
  mv::image::thumb_pixels none;
  mv::image::blur_sensitive(none);
  CHECK(none.rgba.empty());
}

TEST_CASE("sensitive blur: a thumbnail JPEG in, a blurred one out", "[sensitive]") {
  std::vector<std::uint8_t> rgba(64 * 48 * 4, 255);
  for (std::size_t i = 0; i < rgba.size(); i += 4) rgba[i + 1] = static_cast<std::uint8_t>(i % 251);
  auto jpeg = mv::image::encode_thumb_rgba(rgba, 64, 48);
  REQUIRE(jpeg);
  auto blurred = mv::image::blur_thumb_jpeg(*jpeg);
  REQUIRE(blurred);
  CHECK(blurred->size() > 100);
  CHECK((*blurred)[0] == 0xFF);
  CHECK((*blurred)[1] == 0xD8);
  const std::vector<std::uint8_t> junk = {1, 2, 3};
  CHECK_FALSE(mv::image::blur_thumb_jpeg(junk));
}
