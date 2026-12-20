// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "image/sensitive_blur.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "io/file.h"

namespace mv::image {

namespace {

// One box pass of radius `r` along rows (step 4) or columns (step 4 * w).
void box(std::vector<float>& px, std::uint32_t w, std::uint32_t h, std::uint32_t r, bool rows) {
  const std::uint32_t lines = rows ? h : w;
  const std::uint32_t len = rows ? w : h;
  const std::size_t step = rows ? 4 : static_cast<std::size_t>(w) * 4;
  std::vector<float> line(static_cast<std::size_t>(len) * 4);
  for (std::uint32_t l = 0; l < lines; ++l) {
    const std::size_t base = rows ? static_cast<std::size_t>(l) * w * 4 : static_cast<std::size_t>(l) * 4;
    for (std::uint32_t i = 0; i < len; ++i) {
      for (int c = 0; c < 4; ++c) line[i * 4 + c] = px[base + i * step + c];
    }
    for (std::uint32_t i = 0; i < len; ++i) {
      const std::uint32_t a = i > r ? i - r : 0;
      const std::uint32_t b = std::min(len - 1, i + r);
      float sum[4] = {0, 0, 0, 0};
      for (std::uint32_t k = a; k <= b; ++k) {
        for (int c = 0; c < 4; ++c) sum[c] += line[k * 4 + c];
      }
      const float n = static_cast<float>(b - a + 1);
      for (int c = 0; c < 4; ++c) px[base + i * step + c] = sum[c] / n;
    }
  }
}

}  // namespace

void blur_sensitive(thumb_pixels& t) noexcept {
  const std::uint32_t w = t.width, h = t.height;
  if (w == 0 || h == 0 || t.rgba.size() < static_cast<std::size_t>(w) * h * 4) return;
  try {
    // Down to a few cells by area average: every source pixel counts once,
    // so no detail survives between samples.
    const std::uint32_t long_edge = std::max(w, h);
    const std::uint32_t cw = std::max<std::uint32_t>(1, (w * kSensitiveBlurCells + long_edge - 1) / long_edge);
    const std::uint32_t ch = std::max<std::uint32_t>(1, (h * kSensitiveBlurCells + long_edge - 1) / long_edge);
    std::vector<float> cell(static_cast<std::size_t>(cw) * ch * 4, 0.0f);
    std::vector<float> count(static_cast<std::size_t>(cw) * ch, 0.0f);
    for (std::uint32_t y = 0; y < h; ++y) {
      const std::uint32_t cy = static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * ch / h);
      for (std::uint32_t x = 0; x < w; ++x) {
        const std::uint32_t cx = static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * cw / w);
        const std::size_t ci = static_cast<std::size_t>(cy) * cw + cx;
        const std::uint8_t* p = &t.rgba[(static_cast<std::size_t>(y) * w + x) * 4];
        for (int c = 0; c < 4; ++c) cell[ci * 4 + c] += p[c];
        count[ci] += 1.0f;
      }
    }
    for (std::size_t i = 0; i < count.size(); ++i) {
      for (int c = 0; c < 4; ++c) cell[i * 4 + c] /= std::max(1.0f, count[i]);
    }
    // Back up, bilinear between cell centres, then three box passes of about
    // a cell's width each way: a smooth wash with no cell edges.
    std::vector<float> px(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
      const float fy = std::clamp((static_cast<float>(y) + 0.5f) * ch / h - 0.5f, 0.0f, static_cast<float>(ch - 1));
      const auto y0 = static_cast<std::uint32_t>(fy);
      const std::uint32_t y1 = std::min(ch - 1, y0 + 1);
      const float ty = fy - static_cast<float>(y0);
      for (std::uint32_t x = 0; x < w; ++x) {
        const float fx = std::clamp((static_cast<float>(x) + 0.5f) * cw / w - 0.5f, 0.0f, static_cast<float>(cw - 1));
        const auto x0 = static_cast<std::uint32_t>(fx);
        const std::uint32_t x1 = std::min(cw - 1, x0 + 1);
        const float tx = fx - static_cast<float>(x0);
        for (int c = 0; c < 4; ++c) {
          const float a = cell[(static_cast<std::size_t>(y0) * cw + x0) * 4 + c];
          const float b = cell[(static_cast<std::size_t>(y0) * cw + x1) * 4 + c];
          const float d = cell[(static_cast<std::size_t>(y1) * cw + x0) * 4 + c];
          const float e = cell[(static_cast<std::size_t>(y1) * cw + x1) * 4 + c];
          px[(static_cast<std::size_t>(y) * w + x) * 4 + c] =
              (a * (1 - tx) + b * tx) * (1 - ty) + (d * (1 - tx) + e * tx) * ty;
        }
      }
    }
    const std::uint32_t r = std::max<std::uint32_t>(1, long_edge / kSensitiveBlurCells / 2);
    for (int pass = 0; pass < 3; ++pass) {
      box(px, w, h, r, true);
      box(px, w, h, r, false);
    }
    for (std::size_t i = 0; i < px.size(); ++i) {
      t.rgba[i] = static_cast<std::uint8_t>(std::clamp(std::lround(px[i]), 0L, 255L));
    }
  } catch (...) {
    // Out of memory: a flat average rather than the picture.
    std::uint64_t sum[4] = {0, 0, 0, 0};
    const std::size_t n = static_cast<std::size_t>(w) * h;
    for (std::size_t i = 0; i < n; ++i) {
      for (int c = 0; c < 4; ++c) sum[c] += t.rgba[i * 4 + c];
    }
    for (std::size_t i = 0; i < n; ++i) {
      for (int c = 0; c < 4; ++c) t.rgba[i * 4 + c] = static_cast<std::uint8_t>(sum[c] / n);
    }
  }
}

result<std::vector<std::uint8_t>> blur_thumb_jpeg(std::span<const std::uint8_t> jpeg) {
  auto px = make_thumb_rgba(jpeg, kThumbLongEdge);
  if (!px) return err(px.error());
  blur_sensitive(*px);
  composite_thumb_matte(*px);
  return encode_thumb_rgba(px->rgba, px->width, px->height);
}

result<std::string> blurred_thumb_file(thumb_store& store, const std::string& path, std::int64_t mtime_unix,
                                       std::uint64_t size, std::int64_t moment_ms, const std::string& thumb_file) {
  // Its own row: "\x1fsensitive" cannot be in a path, so it never meets a
  // file's or a moment's key.
  thumb_key key{path + "\x1fsensitive", mtime_unix, size};
  if (moment_ms >= 0) key.path += "@" + std::to_string(moment_ms);
  if (auto hit = store.lookup(key); hit && !hit.value().empty()) return std::move(hit).value();
  auto tile = io::read_all(thumb_file);
  if (!tile) return err(tile.error());
  auto blurred = blur_thumb_jpeg(tile.value());
  if (!blurred) return err(blurred.error());
  return store.store(key, blurred.value());
}

}  // namespace mv::image
