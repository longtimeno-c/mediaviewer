// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "image/histogram64.h"

#include <algorithm>
#include <cmath>

#include "image/colour.h"

namespace mv::image {
namespace {

// sRGB code -> linear light, and back to the nearest code (the pane computes
// luma in linear light and encodes it; so does this).
struct srgb_tables {
  float to_linear[256];
  srgb_tables() noexcept {
    for (int i = 0; i < 256; ++i) {
      const float c = static_cast<float>(i) / 255.0f;
      to_linear[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }
  }
};

const srgb_tables& tables() noexcept {
  static const srgb_tables t;
  return t;
}

std::size_t encode(float lin) noexcept {
  lin = std::clamp(lin, 0.0f, 1.0f);
  const float c = lin <= 0.0031308f ? lin * 12.92f : 1.055f * std::pow(lin, 1.0f / 2.4f) - 0.055f;
  return static_cast<std::size_t>(std::lround(c * 255.0f));
}

}  // namespace

histogram_counts count_histogram(const std::uint8_t* rgba, std::uint32_t width,
                                 std::uint32_t height) noexcept {
  histogram_counts h;
  if (!rgba || width == 0 || height == 0) return h;
  const srgb_tables& t = tables();
  const std::uint32_t step_x = std::max(1u, width / kHistogramGrid);
  const std::uint32_t step_y = std::max(1u, height / kHistogramGrid);
  for (std::uint32_t y = step_y / 2; y < height; y += step_y) {
    const std::uint8_t* row = rgba + static_cast<std::size_t>(y) * width * 4;
    for (std::uint32_t x = step_x / 2; x < width; x += step_x) {
      const std::uint8_t* p = row + static_cast<std::size_t>(x) * 4;
      if (p[3] == 0) continue;  // transparent: nothing is shown
      ++h.r[p[0]];
      ++h.g[p[1]];
      ++h.b[p[2]];
      const float l = 0.2126f * t.to_linear[p[0]] + 0.7152f * t.to_linear[p[1]] + 0.0722f * t.to_linear[p[2]];
      ++h.luma[encode(l)];
      // edit::kClipHighLinear (0.9911) is sRGB 254; kClipLowLinear (0.0003) is 1.
      const std::uint8_t hi = std::max(p[0], std::max(p[1], p[2]));
      if (hi >= 254) ++h.clipped_high;
      else if (hi <= 1) ++h.clipped_low;
      ++h.samples;
    }
  }
  return h;
}

histogram64 pack_histogram64(const histogram_counts& h) noexcept {
  histogram64 out;
  constexpr int kBins = histogram64::kBins;
  constexpr int kPer = 256 / kBins;
  const std::array<std::uint32_t, 256>* channels[4] = {&h.r, &h.g, &h.b, &h.luma};
  std::uint64_t binned[4][kBins] = {};
  std::uint64_t peak = 0;
  for (int c = 0; c < 4; ++c) {
    for (int i = 0; i < 256; ++i) binned[c][i / kPer] += (*channels[c])[static_cast<std::size_t>(i)];
    for (int i = 1; i + 1 < kBins; ++i) peak = std::max(peak, binned[c][i]);
  }
  if (peak == 0) {
    for (int c = 0; c < 4; ++c) peak = std::max({peak, binned[c][0], binned[c][kBins - 1]});
  }
  if (h.samples == 0) return out;
  if (peak > 0) {
    for (int c = 0; c < 4; ++c) {
      for (int i = 0; i < kBins; ++i) {
        const std::uint64_t v = std::min<std::uint64_t>(binned[c][i] * 1000 / peak, 1000);
        out.bins[static_cast<std::size_t>(c * kBins + i)] = static_cast<std::uint16_t>(v);
      }
    }
  }
  out.clipped_high = static_cast<std::uint16_t>((h.clipped_high * 10000 + h.samples / 2) / h.samples);
  out.clipped_low = static_cast<std::uint16_t>((h.clipped_low * 10000 + h.samples / 2) / h.samples);
  out.valid = true;
  return out;
}

histogram64 sample_histogram(const display_image& src) noexcept {
  if (src.width == 0 || src.height == 0 ||
      src.rgba.size() < static_cast<std::size_t>(src.width) * src.height * 4) {
    return {};
  }
  return pack_histogram64(count_histogram(src.rgba.data(), src.width, src.height));
}

}  // namespace mv::image
