// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The merge tools' maths that needs no OpenCV (merge.h "the maths"): built on
// every platform, so its tests run everywhere.
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "addons/enhance/merge.h"

namespace mv::enhance::merge {

rect largest_rectangle(std::span<const std::uint8_t> mask, int width, int height) {
  rect best;
  if (width <= 0 || height <= 0 || mask.size() < static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
    return best;
  }
  // Row by row, each column's run of set cells ending here; the largest
  // rectangle under that histogram (a stack of rising bars).
  std::vector<int> run(static_cast<std::size_t>(width), 0);
  std::vector<int> stack;
  stack.reserve(static_cast<std::size_t>(width) + 1);
  long long best_area = 0;
  for (int y = 0; y < height; ++y) {
    const std::uint8_t* row = mask.data() + static_cast<std::size_t>(y) * width;
    for (int x = 0; x < width; ++x) run[static_cast<std::size_t>(x)] = row[x] ? run[static_cast<std::size_t>(x)] + 1 : 0;
    stack.clear();
    for (int x = 0; x <= width; ++x) {
      const int h = x < width ? run[static_cast<std::size_t>(x)] : 0;
      while (!stack.empty() && run[static_cast<std::size_t>(stack.back())] >= h) {
        const int top = run[static_cast<std::size_t>(stack.back())];
        stack.pop_back();
        const int left = stack.empty() ? 0 : stack.back() + 1;
        const long long area = static_cast<long long>(top) * (x - left);
        if (area > best_area) {
          best_area = area;
          best = rect{left, y - top + 1, x - left, top};
        }
      }
      stack.push_back(x);
    }
  }
  return best;
}

double exposure_ratio(std::span<const float> a, std::span<const float> b, float lo, float hi, std::size_t min_pairs) {
  std::vector<float> r;
  const std::size_t n = std::min(a.size(), b.size());
  r.reserve(n / 4 + 1);
  for (std::size_t i = 0; i < n; ++i) {
    const float x = a[i], y = b[i];
    if (x > lo && x < hi && y > lo && y < hi) r.push_back(y / x);
  }
  if (r.size() < min_pairs) return 0;
  const auto mid = r.begin() + static_cast<std::ptrdiff_t>(r.size() / 2);
  std::nth_element(r.begin(), mid, r.end());
  return static_cast<double>(*mid);
}

float linear_weight(float v, float clip) noexcept {
  if (!(v > 0) || !(clip > 0)) return 0;
  if (v >= clip) return 0;
  // Smoothly to 0 over the top fifth below the clip (a sample near it may
  // already be on the sensor's shoulder), and from 0 near black: a sample
  // under 1/2000 of full scale is mostly noise.
  const float top = clip * 0.8f;
  float w = 1;
  if (v > top) {
    const float t = (clip - v) / (clip - top);
    w = t * t * (3 - 2 * t);
  }
  const float floor = clip / 2000.0f;
  if (v < 8 * floor) {
    const float t = std::max(0.0f, (v - floor) / (7 * floor));
    w *= t * t * (3 - 2 * t);
  }
  return w;
}

float encoded_weight(int v) noexcept {
  if (v <= 0 || v >= 255) return 0;
  return static_cast<float>(v <= 127 ? v : 255 - v) / 127.0f;
}

std::array<double, 9> compose(const std::array<double, 9>& a, const std::array<double, 9>& b) noexcept {
  std::array<double, 9> c{};
  for (int r = 0; r < 3; ++r) {
    for (int k = 0; k < 3; ++k) {
      double s = 0;
      for (int j = 0; j < 3; ++j) s += a[static_cast<std::size_t>(r * 3 + j)] * b[static_cast<std::size_t>(j * 3 + k)];
      c[static_cast<std::size_t>(r * 3 + k)] = s;
    }
  }
  return c;
}

std::array<double, 9> scale_homography(const std::array<double, 9>& h, double s) noexcept {
  const std::array<double, 9> S{s, 0, 0, 0, s, 0, 0, 0, 1};
  const std::array<double, 9> Si{1 / s, 0, 0, 0, 1 / s, 0, 0, 0, 1};
  std::array<double, 9> r = compose(compose(S, h), Si);
  if (r[8] != 0) {
    const double n = r[8];
    for (double& v : r) v /= n;
  }
  return r;
}

std::array<double, 9> affine3(const std::array<double, 6>& a) noexcept {
  return {a[0], a[1], a[2], a[3], a[4], a[5], 0, 0, 1};
}

point apply(const std::array<double, 9>& h, point p) noexcept {
  const double x = h[0] * p.x + h[1] * p.y + h[2];
  const double y = h[3] * p.x + h[4] * p.y + h[5];
  const double w = h[6] * p.x + h[7] * p.y + h[8];
  if (w == 0) return {x, y};
  return {x / w, y / w};
}

double affine_scale(const std::array<double, 6>& a) noexcept {
  const double det = a[0] * a[4] - a[1] * a[3];
  return det > 0 ? std::sqrt(det) : 0;
}

projection choose_projection(double yaw_extent, double pitch_extent, bool multi_row) noexcept {
  (void)yaw_extent;
  // Cylindrical keeps verticals straight and is the natural look for a row;
  // past about 65 degrees tall (or several rows) it stretches the top and
  // bottom without bound, and a sphere is the honest shape.
  constexpr double kTall = 65.0 * 3.14159265358979323846 / 180.0;
  if (multi_row || pitch_extent > kTall) return projection::spherical;
  return projection::cylindrical;
}

float srgb_to_linear(float v) noexcept {
  if (v <= 0.04045f) return v / 12.92f;
  return std::pow((v + 0.055f) / 1.055f, 2.4f);
}

float linear_to_srgb(float v) noexcept {
  if (v <= 0.0031308f) return std::max(0.0f, v * 12.92f);
  return 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

tone_curve tone_curve::fit(double dark, double middle, double bright, bool vivid) noexcept {
  tone_curve c;
  c.mid = middle;
  // A third of a stop up: what a camera's own curve adds to its middle tones,
  // which linear light lacks.
  c.to = std::clamp(middle + 1.0 / 3, std::log2(0.14), std::log2(0.36));
  // The brightest light stops short of white: the detail on it needs room.
  const double top = std::log2(0.75), floor = std::log2(vivid ? 0.022 : 0.016);
  if (bright > middle) c.above = std::clamp((top - c.to) / (bright - middle), 0.15, 1.0);
  if (dark < middle) c.below = std::clamp((c.to - floor) / (middle - dark), 0.3, 1.0);
  return c;
}

double tone_curve::at(double stops) const noexcept {
  // One slope runs into the other over about a stop and a half (a softplus).
  constexpr double kBlend = 0.5;
  const double d = stops - mid;
  const double up = d > 30 * kBlend ? d : kBlend * std::log1p(std::exp(d / kBlend));
  return to + below * d + (above - below) * (up - kBlend * std::log(2.0));
}

}  // namespace mv::enhance::merge
