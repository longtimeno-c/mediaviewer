// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's merge tools (docs/design/29 "Merge"): several photos in, one new
// photo out. On OpenCV's stitching, photo, video, calib3d and features2d
// modules, built into the add-on only (docs/design/12, "Merge runs on
// OpenCV, inside Enhance").
//
//   HDR bracket   aligned to the best-exposed frame (features, then ECC on
//                 exposure-matched luminance), merged in linear light to a
//                 scene-referred picture (a RAW's own linear develop; a
//                 JPEG / HEIC through the camera's response, recovered from
//                 the bracket), moving things taken from one frame
//                 (deghosting), then tone-mapped by fusing exposures made
//                 from the merged picture (natural by default).
//   Panorama      SIFT features, bundle adjustment, cylindrical or spherical
//                 projection by the field of view, block gain compensation,
//                 graph-cut seams, multiband blending; cropped to the largest
//                 rectangle, or the full canvas with transparent edges.
//   Focus stack   each frame aligned to its neighbour (ECC, affine: focus
//                 breathing changes the scale), then a Laplacian pyramid that
//                 keeps each level's sharpest detail, cropped to what every
//                 frame covers.
//
// Pure computation over pixels in memory: the runner reads the frames
// through the host and writes the result (runner.cpp run_merge). Worker
// thread only; cancellable through `progress`.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "addons/enhance/merge_groups.h"

namespace mv::enhance::merge {

// One source photo, upright.
struct frame {
  std::uint32_t width = 0, height = 0;
  // A RAW's linear develop with no auto-brightening (the host's
  // still_open_linear): proportional to the light, 0..65535, sRGB primaries.
  std::vector<std::uint16_t> linear;
  // Otherwise display-referred 8-bit sRGB (still_open): a JPEG, a HEIC, or a
  // RAW's normal develop for a panorama or a focus stack.
  std::vector<std::uint8_t> srgb;
  shot facts;
  [[nodiscard]] bool is_linear() const noexcept { return !linear.empty(); }
};

// The fraction done (0..1); false cancels.
using progress_fn = std::function<bool(double fraction)>;

struct hdr_options {
  // "natural" (the default: what the eye saw) or "vivid" (more local
  // contrast and colour).
  std::string look = "natural";
  bool deghost = true;
};

struct pano_options {
  // Keep the whole stitched canvas (a PNG with transparent edges) rather than
  // the largest rectangle inside it.
  bool keep_canvas = false;
  // Output caps (kMaxStillPixels / kMaxStillEdge in runner.h).
  std::uint64_t max_pixels = 100'000'000;
  std::uint32_t max_edge = 16384;
};

struct merged {
  std::uint32_t width = 0, height = 0;
  std::uint32_t channels = 3;  // 4: RGBA (a panorama's full canvas)
  std::vector<std::uint8_t> pixels;  // sRGB, tightly packed
  // The frame whose metadata the new file carries (HDR: the reference
  // exposure; panorama: the middle frame; focus: the reference).
  std::size_t reference = 0;
  // Frames a panorama left out (they did not overlap the rest).
  std::vector<std::size_t> left_out;
  std::string note;   // said under "Saved as …" ("2 of 9 photos did not overlap and were left out")
  std::string error;  // why it failed ("" with pixels: ok; "" without: cancelled)
  [[nodiscard]] bool ok() const noexcept { return !pixels.empty(); }
};

[[nodiscard]] merged merge_hdr(std::vector<frame>& frames, const hdr_options& opt, const progress_fn& progress,
                               int threads);
[[nodiscard]] merged stitch(std::vector<frame>& frames, const pano_options& opt, const progress_fn& progress,
                            int threads);
[[nodiscard]] merged stack_focus(std::vector<frame>& frames, const progress_fn& progress, int threads);

// Whether this build has the merge tools (false: built without OpenCV).
[[nodiscard]] bool available() noexcept;

// How two small pictures (sRGB, upright, the host's quick decode) overlap,
// for spotting a panorama's frames: features and a homography. `matched`
// false when they share too little to say.
[[nodiscard]] pair_overlap measure_overlap(frame& a, frame& b);

// ---- the maths, exposed for tests (merge_math.cpp) ------------------------------------

// The largest axis-aligned rectangle of non-zero cells in a mask (width x
// height bytes, row-major): x, y, w, h. All 0 for an empty mask.
struct rect {
  int x = 0, y = 0, w = 0, h = 0;
};
[[nodiscard]] rect largest_rectangle(std::span<const std::uint8_t> mask, int width, int height);

// The exposure ratio b / a from paired linear luminances (pixels both
// exposures saw well): the median of b / a over pairs inside (lo, hi) in both.
// 0 when fewer than `min_pairs` qualify.
[[nodiscard]] double exposure_ratio(std::span<const float> a, std::span<const float> b, float lo, float hi,
                                    std::size_t min_pairs = 64);

// How much a linear sample (0..1, its largest channel) counts in the merge:
// 0 at and past `clip` (it saturated), rising smoothly from 0 near black.
[[nodiscard]] float linear_weight(float v, float clip) noexcept;
// The same for an 8-bit-encoded sample (0..255): Debevec's hat, with no
// weight at 0 and 255.
[[nodiscard]] float encoded_weight(int v) noexcept;

// A 3x3 homography (row-major) for a picture scaled by `s`: S H S^-1.
[[nodiscard]] std::array<double, 9> scale_homography(const std::array<double, 9>& h, double s) noexcept;
// a * b (3x3, row-major).
[[nodiscard]] std::array<double, 9> compose(const std::array<double, 9>& a, const std::array<double, 9>& b) noexcept;
// A 2x3 affine as a 3x3.
[[nodiscard]] std::array<double, 9> affine3(const std::array<double, 6>& a) noexcept;
// Where (x, y) lands under h.
struct point {
  double x = 0, y = 0;
};
[[nodiscard]] point apply(const std::array<double, 9>& h, point p) noexcept;
// The scale an affine applies (the square root of its determinant).
[[nodiscard]] double affine_scale(const std::array<double, 6>& a) noexcept;

// The projection a panorama is drawn in, from the cameras' spread: their
// directions' yaw and pitch extents (radians, including each frame's own
// field of view) and how many rows of frames there are.
enum class projection : std::uint8_t { cylindrical, spherical };
[[nodiscard]] projection choose_projection(double yaw_extent, double pitch_extent, bool multi_row) noexcept;

// sRGB transfer, 0..1 both ways.
[[nodiscard]] float srgb_to_linear(float v) noexcept;
[[nodiscard]] float linear_to_srgb(float v) noexcept;

// How the tone map brings a scene's light into a picture's range, in stops
// (log2 of linear light, 0 = the metered frame's white). The scene's middle
// goes a third of a stop above where the camera metered it, within what reads
// as neither murky nor washed out; each side of it is compressed only as far
// as its own end needs, so a scene that fits keeps its contrast. Rises
// everywhere.
struct tone_curve {
  double mid = 0;             // the scene's middle
  double to = 0;              // where it goes
  double below = 1, above = 1;  // the slope each side
  // From the light's darkest, middle and brightest (percentiles).
  [[nodiscard]] static tone_curve fit(double dark, double middle, double bright, bool vivid) noexcept;
  [[nodiscard]] double at(double stops) const noexcept;
};

}  // namespace mv::enhance::merge
