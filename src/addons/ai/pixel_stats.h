// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 (Clear-out, S0): a still's pixel statistics — how dark, how flat, how
// sharp — for the "Black, blank and pocket shots" pile and, later, the best
// of a burst. Measured once per still on its picture fitted to kStatsEdge on
// the long side, so every photo is measured at one scale whatever pass
// decoded it (the picture pass's decode, or the backfill's for a photo
// indexed before this). Pure: no I/O, no model; [any thread].
#pragma once

#include <cstdint>

#include "addons/ai/host.h"

namespace mv::ai {

// The long edge the statistics are measured at. The picture pass decodes at
// least 448 px (engine.cpp process_photos), so its decode serves without a
// second read.
inline constexpr std::uint32_t kStatsEdge = 448;

struct pixel_measure {
  std::uint32_t edge = 0;  // the long edge measured (<= kStatsEdge; 0 nothing)
  float mean = 0;          // luma (Rec. 709 weights) 0..1
  float spread = 0;        // luma standard deviation 0..1
  float sharp = 0;         // variance of the 4-neighbour Laplacian of luma, 0..255 units
  float dark = 0;          // fraction of pixels with luma <= 16/255
  float bright = 0;        // fraction of pixels with luma >= 250/255
};

// Box filter fitting the long edge (never enlarging): the host's decode_still
// fit, on pixels already decoded. The picture pass decodes a photo owed its
// text once at a larger edge and shrinks it to its own edge with this.
void fit_long_edge(rgb_frame& img, std::uint32_t edge);

// Measures `img` (packed RGB). A picture larger than kStatsEdge is box-fitted
// to it first (a copy; `img` is untouched). An empty picture measures as
// edge 0.
[[nodiscard]] pixel_measure measure_pixels(const rgb_frame& img);

}  // namespace mv::ai
