// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #582: the O overlay's RGB and luma histogram, measured once per still
// on the upload worker (beside mean_luma) and carried on the gpu_image, so
// showing it reads no file and never runs on the UI or render thread.
//
// Layering: the Adjust pane's histogram is edit/histogram.h, and image/ may
// not include edit/. This reduction is over the 8-bit display pixels (what the
// canvas shows with no edit) and packs the same layout as
// edit::pack_histogram: kBins bins per channel, R, G, B, luma, each 0..1000
// of the tallest bin that is not an end bin. The clipping fractions use the
// blinkies' thresholds (sRGB 254+ in any channel; every channel at 1 or
// below), as the pane's readout does, so the two agree on an unedited still.
#pragma once

#include <array>
#include <cstdint>

namespace mv::image {

struct display_image;

struct histogram64 {
  static constexpr int kBins = 64;
  std::array<std::uint16_t, 4 * kBins> bins{};
  // Of the samples, in parts per 10 000: clipped highlights and crushed shadows.
  std::uint16_t clipped_high = 0;
  std::uint16_t clipped_low = 0;
  bool valid = false;

  [[nodiscard]] float high_fraction() const noexcept { return clipped_high / 10000.0f; }
  [[nodiscard]] float low_fraction() const noexcept { return clipped_low / 10000.0f; }
};

// The 256-code counts behind a histogram64, before packing. Pure.
struct histogram_counts {
  std::array<std::uint32_t, 256> r{}, g{}, b{}, luma{};
  std::uint64_t samples = 0;
  std::uint64_t clipped_high = 0;
  std::uint64_t clipped_low = 0;
};

// A grid of at most kHistogramGrid x kHistogramGrid samples over the RGBA8
// pixels (transparent ones skipped). ~65 k reads: well under a millisecond.
inline constexpr std::uint32_t kHistogramGrid = 256;
[[nodiscard]] histogram_counts count_histogram(const std::uint8_t* rgba, std::uint32_t width,
                                               std::uint32_t height) noexcept;
// edit::pack_histogram's rule over these counts.
[[nodiscard]] histogram64 pack_histogram64(const histogram_counts& c) noexcept;
// Both, from a decoded still. Invalid (valid false) for an empty image.
[[nodiscard]] histogram64 sample_histogram(const display_image& src) noexcept;

}  // namespace mv::image
