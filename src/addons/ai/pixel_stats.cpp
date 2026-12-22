// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/pixel_stats.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

namespace mv::ai {

void fit_long_edge(rgb_frame& img, std::uint32_t edge) {
  const std::uint32_t w = img.width, h = img.height;
  const std::uint32_t long_edge = std::max(w, h);
  if (edge == 0 || long_edge <= edge || w == 0 || h == 0) return;
  const std::uint32_t dw = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::uint64_t{w} * edge / long_edge));
  const std::uint32_t dh = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::uint64_t{h} * edge / long_edge));
  std::vector<std::uint8_t> out(static_cast<std::size_t>(dw) * dh * 3);
  const std::uint8_t* src = img.rgb.data();
  for (std::uint32_t y = 0; y < dh; ++y) {
    const std::uint32_t y0 = static_cast<std::uint32_t>(std::uint64_t{y} * h / dh);
    std::uint32_t y1 = static_cast<std::uint32_t>((std::uint64_t{y + 1} * h + dh - 1) / dh);
    if (y1 <= y0) y1 = y0 + 1;
    for (std::uint32_t x = 0; x < dw; ++x) {
      const std::uint32_t x0 = static_cast<std::uint32_t>(std::uint64_t{x} * w / dw);
      std::uint32_t x1 = static_cast<std::uint32_t>((std::uint64_t{x + 1} * w + dw - 1) / dw);
      if (x1 <= x0) x1 = x0 + 1;
      std::uint32_t r = 0, g = 0, b = 0, n = 0;
      for (std::uint32_t sy = y0; sy < y1 && sy < h; ++sy) {
        const std::uint8_t* row = src + static_cast<std::size_t>(sy) * w * 3;
        for (std::uint32_t sx = x0; sx < x1 && sx < w; ++sx) {
          r += row[sx * 3];
          g += row[sx * 3 + 1];
          b += row[sx * 3 + 2];
          ++n;
        }
      }
      if (n == 0) n = 1;
      std::uint8_t* p = out.data() + (static_cast<std::size_t>(y) * dw + x) * 3;
      p[0] = static_cast<std::uint8_t>(r / n);
      p[1] = static_cast<std::uint8_t>(g / n);
      p[2] = static_cast<std::uint8_t>(b / n);
    }
  }
  img.width = dw;
  img.height = dh;
  img.rgb = std::move(out);
}

pixel_measure measure_pixels(const rgb_frame& img) {
  pixel_measure m;
  if (img.width == 0 || img.height == 0 || img.rgb.size() < std::size_t{img.width} * img.height * 3) return m;
  rgb_frame small;
  const rgb_frame* p = &img;
  if (std::max(img.width, img.height) > kStatsEdge) {
    small.width = img.width;
    small.height = img.height;
    small.rgb = img.rgb;
    fit_long_edge(small, kStatsEdge);
    p = &small;
  }
  const std::uint32_t w = p->width, h = p->height;
  const std::size_t n = std::size_t{w} * h;
  // Luma 0..255, Rec. 709 weights on the (sRGB-encoded) values.
  std::vector<float> y(n);
  double sum = 0, sum2 = 0;
  std::size_t dark = 0, bright = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint8_t* q = p->rgb.data() + i * 3;
    const float v = 0.2126f * q[0] + 0.7152f * q[1] + 0.0722f * q[2];
    y[i] = v;
    sum += v;
    sum2 += double{v} * v;
    if (v <= 16.0f) ++dark;
    if (v >= 250.0f) ++bright;
  }
  const double mean = sum / static_cast<double>(n);
  const double var = std::max(0.0, sum2 / static_cast<double>(n) - mean * mean);
  m.edge = std::max(w, h);
  m.mean = static_cast<float>(mean / 255.0);
  m.spread = static_cast<float>(std::sqrt(var) / 255.0);
  m.dark = static_cast<float>(static_cast<double>(dark) / static_cast<double>(n));
  m.bright = static_cast<float>(static_cast<double>(bright) / static_cast<double>(n));
  // The variance of the 4-neighbour Laplacian over the interior: the usual
  // focus measure. A picture under 3 px a side has no interior (0).
  if (w >= 3 && h >= 3) {
    double ls = 0, ls2 = 0;
    std::size_t k = 0;
    for (std::uint32_t r = 1; r + 1 < h; ++r) {
      for (std::uint32_t c = 1; c + 1 < w; ++c) {
        const std::size_t i = std::size_t{r} * w + c;
        const double l = 4.0 * y[i] - y[i - 1] - y[i + 1] - y[i - w] - y[i + w];
        ls += l;
        ls2 += l * l;
        ++k;
      }
    }
    const double lm = ls / static_cast<double>(k);
    m.sharp = static_cast<float>(std::max(0.0, ls2 / static_cast<double>(k) - lm * lm));
  }
  return m;
}

}  // namespace mv::ai
