// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #582: the cull HUD and the O overlay's histogram, drawn on ImGui's
// foreground list in the present that was already going out. One body for
// both labs (present_lab.cpp, present_lab_mac.mm), as compare_overlay.h is, so
// D3D11 and Metal look the same. The maths and words are shell/cull_hud.h.
#pragma once

#include <cstdint>
#include <cstdio>

#include "image/histogram64.h"
#include "imgui.h"
#include "shell/cull_hud.h"

namespace mv::shell {

namespace cull_detail {
inline ImU32 rgba(std::uint32_t rgb, float a) noexcept {
  return IM_COL32((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu,
                  static_cast<int>(a * 255.0f + 0.5f));
}
}  // namespace cull_detail

// The cull line, centred on `cx` with its bottom at `bottom`: a dark pill with
// five stars (lit or outlined), then the label's swatch and word, or a red
// cross and "Rejected". `alpha` fades the whole pill (the flash's tail).
inline void draw_cull_hud(ImDrawList* fg, ImFont* font, const cull_hud_line& line, float cx,
                          float bottom, float dpi_scale, float alpha) noexcept {
  if (!fg || alpha <= 0.0f) return;
  using cull_detail::rgba;
  const float s = dpi_scale > 0.0f ? dpi_scale : 1.0f;
  const float fs = 16.0f * s;
  const float star_r = 8.0f * s;
  const float star_gap = 4.0f * s;
  const float pad_x = 14.0f * s;
  const float h = 34.0f * s;
  const float swatch = 10.0f * s;
  const float gap = 10.0f * s;
  const float words_w = line.words[0] ? font->CalcTextSizeA(fs, 1e9f, 0.0f, line.words).x : 0.0f;
  float w = pad_x * 2.0f;
  if (line.show_stars) w += 5.0f * (star_r * 2.0f) + 4.0f * star_gap;
  if (line.rejected) w += star_r * 2.0f;
  if (line.label != 0) w += gap + swatch;
  if (words_w > 0.0f) w += (line.label != 0 ? 6.0f * s : gap) + words_w;
  const float x0 = cx - w * 0.5f;
  const float y0 = bottom - h;
  const float my = y0 + h * 0.5f;
  fg->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + w, bottom), rgba(0x141418, 0.78f * alpha), h * 0.5f);
  float x = x0 + pad_x;
  const ImU32 lit = rgba(0xF5F5F8, alpha);
  const ImU32 dim = rgba(0x8A8A92, alpha);
  if (line.show_stars) {
    for (int i = 0; i < 5; ++i) {
      float pts[20];
      cull_star_points(x + star_r, my, star_r, pts);
      ImVec2 v[10];
      for (int k = 0; k < 10; ++k) v[k] = ImVec2(pts[k * 2], pts[k * 2 + 1]);
      if (i < line.stars) {
        // A star is concave: fill it as five triangles from the centre.
        for (int k = 0; k < 10; ++k) fg->AddTriangleFilled(ImVec2(x + star_r, my), v[k], v[(k + 1) % 10], lit);
      } else {
        fg->AddPolyline(v, 10, dim, ImDrawFlags_Closed, 1.2f * s);
      }
      x += star_r * 2.0f + (i < 4 ? star_gap : 0.0f);
    }
  }
  if (line.rejected) {
    const ImU32 red = rgba(0xE5484D, alpha);
    const float r = star_r * 0.8f;
    fg->AddLine(ImVec2(x + star_r - r, my - r), ImVec2(x + star_r + r, my + r), red, 2.5f * s);
    fg->AddLine(ImVec2(x + star_r - r, my + r), ImVec2(x + star_r + r, my - r), red, 2.5f * s);
    x += star_r * 2.0f;
  }
  if (line.label != 0) {
    x += gap;
    fg->AddCircleFilled(ImVec2(x + swatch * 0.5f, my), swatch * 0.5f, rgba(cull_label_rgb(line.label), alpha), 16);
    x += swatch;
  }
  if (words_w > 0.0f) {
    x += line.label != 0 ? 6.0f * s : gap;
    fg->AddText(font, fs, ImVec2(x, my - fs * 0.5f), lit, line.words);
  }
}

// The histogram in the O overlay: a w x h box with its top-right at
// (right, top), the luma filled grey and R, G, B as lines over it, and the
// clipped / crushed share under it. Nothing for an invalid one (a clip).
inline void draw_histogram(ImDrawList* fg, ImFont* font, const image::histogram64& h, float right,
                           float top, float dpi_scale) noexcept {
  if (!fg || !h.valid) return;
  using cull_detail::rgba;
  const float s = dpi_scale > 0.0f ? dpi_scale : 1.0f;
  const float w = 192.0f * s;
  const float bh = 72.0f * s;
  const float pad = 6.0f * s;
  const float fs = 13.0f * s;
  const float x0 = right - w;
  fg->AddRectFilled(ImVec2(x0 - pad, top - pad), ImVec2(right + pad, top + bh + pad + fs * 1.4f),
                    rgba(0x141418, 0.72f), 6.0f * s);
  float pts[2 * kHudHistogramBins];
  ImVec2 v[kHudHistogramBins + 2];
  histogram_polyline(h.bins.data(), 3, x0, top, w, bh, pts);
  // Luma as a filled area: the polyline closed along the baseline.
  for (int i = 0; i < kHudHistogramBins; ++i) {
    const ImVec2 a(pts[i * 2], pts[i * 2 + 1]);
    const ImVec2 b(i + 1 < kHudHistogramBins ? pts[i * 2 + 2] : a.x, i + 1 < kHudHistogramBins ? pts[i * 2 + 3] : a.y);
    fg->AddQuadFilled(ImVec2(a.x, top + bh), a, b, ImVec2(b.x, top + bh), rgba(0xB4B4BC, 0.45f));
  }
  const std::uint32_t colours[3] = {0xFF5A5A, 0x5AE070, 0x5A9CFF};
  for (int c = 0; c < 3; ++c) {
    histogram_polyline(h.bins.data(), c, x0, top, w, bh, pts);
    for (int i = 0; i < kHudHistogramBins; ++i) v[i] = ImVec2(pts[i * 2], pts[i * 2 + 1]);
    fg->AddPolyline(v, kHudHistogramBins, rgba(colours[c], 0.9f), ImDrawFlags_None, 1.2f * s);
  }
  char words[64];
  std::snprintf(words, sizeof(words), "clipped %.1f %%   crushed %.1f %%", h.high_fraction() * 100.0f,
                h.low_fraction() * 100.0f);
  const ImU32 hi = h.clipped_high > 0 ? rgba(0xFF8080, 1.0f) : rgba(0xE6E6EB, 1.0f);
  fg->AddText(font, fs, ImVec2(x0, top + bh + pad * 0.5f), hi, words);
}

// Issue #581: the view aids' state ("Focus peaking", "Clipping: steady"), a
// small pill centred on `cx` with its top at `top`. Nothing when `text` is "".
inline void draw_view_aids_label(ImDrawList* fg, ImFont* font, const char* text, float cx, float top,
                                 float dpi_scale) noexcept {
  if (!fg || !text || !text[0]) return;
  using cull_detail::rgba;
  const float s = dpi_scale > 0.0f ? dpi_scale : 1.0f;
  const float fs = 14.0f * s;
  const float pad_x = 12.0f * s;
  const float h = 26.0f * s;
  const float w = font->CalcTextSizeA(fs, 1e9f, 0.0f, text).x + pad_x * 2.0f;
  fg->AddRectFilled(ImVec2(cx - w * 0.5f, top), ImVec2(cx + w * 0.5f, top + h), rgba(0x141418, 0.78f), h * 0.5f);
  fg->AddText(font, fs, ImVec2(cx - w * 0.5f + pad_x, top + (h - fs) * 0.5f), rgba(0xF5F5F8, 1.0f), text);
}

}  // namespace mv::shell
