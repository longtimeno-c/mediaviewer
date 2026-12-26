// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The merge tools' shared OpenCV pieces (merge_hdr.cpp, merge_pano.cpp,
// merge_focus.cpp). Internal to the add-on.
#pragma once

#include <opencv2/core.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "addons/enhance/merge.h"

namespace mv::enhance::merge::cvx {

// A frame's 8-bit sRGB pixels as a Mat (RGB order), sharing its memory.
[[nodiscard]] cv::Mat srgb_view(frame& f);
// A frame's 16-bit linear pixels as a Mat (RGB order), sharing its memory.
[[nodiscard]] cv::Mat linear_view(frame& f);

// sRGB 8-bit -> linear float (0..1), three channels.
[[nodiscard]] cv::Mat srgb8_to_linear(const cv::Mat& rgb8);
// Linear float (any range) -> sRGB 8-bit, with a little noise so smooth
// gradients (a sky) do not band. Values are clamped to 0..1 first.
[[nodiscard]] cv::Mat linear_to_srgb8(const cv::Mat& lin, bool dither = true);
// Linear luminance (Rec. 709 weights) of a 3-channel float picture.
[[nodiscard]] cv::Mat luminance(const cv::Mat& rgb32);
// Downscaled (area) so the long edge is at most `edge`; the scale used
// (<= 1) in `scale`.
[[nodiscard]] cv::Mat shrink(const cv::Mat& m, int edge, double& scale);

// The packed bytes of an 8-bit Mat (3 or 4 channels).
[[nodiscard]] std::vector<std::uint8_t> bytes_of(const cv::Mat& m8);

// 3x3 double <-> std::array.
[[nodiscard]] std::array<double, 9> arr9(const cv::Mat& m);
[[nodiscard]] cv::Mat mat9(const std::array<double, 9>& a);

// The four corners of a w x h picture moved by a homography: the largest
// distance any corner moved, as a share of the picture's diagonal.
[[nodiscard]] double corner_shift(const cv::Mat& h, int w, int h_px);

// Laplacian pyramid helpers (float Mats).
[[nodiscard]] std::vector<cv::Mat> gaussian_pyramid(const cv::Mat& m, int levels);
[[nodiscard]] std::vector<cv::Mat> laplacian_pyramid(const cv::Mat& m, int levels);
[[nodiscard]] cv::Mat collapse(const std::vector<cv::Mat>& lap);
// Levels so the coarsest is about `top` pixels on its short side.
[[nodiscard]] int pyramid_levels(int w, int h, int top = 16);

// Thrown inside a merge when `progress` says cancel; caught at the top.
struct cancelled {};
inline void step(const progress_fn& p, double f) {
  if (p && !p(f)) throw cancelled{};
}

}  // namespace mv::enhance::merge::cvx
