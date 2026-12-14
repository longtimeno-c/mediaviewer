// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #579: survey view (Shift+G, docs/design/16 "Survey"). The marked
// stills, or the still on screen and its neighbours, side by side on the
// canvas: up to nine cells, a focus ring the arrows move, and the cull keys
// acting on the focused cell. Pure maths beside compare.h, so both labs (and
// the tests) lay out, pick and move identically; the render thread calls
// survey_layout per frame, the hosts call survey_pick and survey_move.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mv::shell {

inline constexpr int kSurveyMaxCells = 9;
// Backing pixels between cells, per DIP, and the focus ring's width.
inline constexpr float kSurveyGapDip = 8.0f;
inline constexpr float kSurveyRingDip = 3.0f;

struct survey_rect {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;
};

struct survey_grid {
  int count = 0;  // cells laid out (0 when the canvas is too small)
  int cols = 0;
  int rows = 0;
  std::array<survey_rect, kSurveyMaxCells> cells{};
};

// Columns for n cells: one alone, two side by side, up to four 2x2, else 3x3.
[[nodiscard]] constexpr int survey_cols(int n) noexcept {
  return n <= 1 ? 1 : n <= 4 ? 2 : 3;
}
[[nodiscard]] constexpr int survey_rows(int n) noexcept {
  if (n <= 0) return 0;
  const int c = survey_cols(n);
  return (n + c - 1) / c;
}

// The canvas rect cut into the grid for `n` cells (clamped to 1..9), whole
// pixels so a viewport / scissor edge never lands mid-texel, row-major. A
// short last row is centred, as Lightroom's survey is.
[[nodiscard]] inline survey_grid survey_layout(int n, float x, float y, float w, float h,
                                               float dpi_scale) noexcept {
  survey_grid g;
  n = std::clamp(n, 0, kSurveyMaxCells);
  if (n == 0) return g;
  const float scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
  const float gap = std::round(kSurveyGapDip * scale);
  const int cols = survey_cols(n);
  const int rows = survey_rows(n);
  const float x0 = std::round(x);
  const float y0 = std::round(y);
  const float cw = std::floor((std::floor(w) - gap * static_cast<float>(cols + 1)) / static_cast<float>(cols));
  const float ch = std::floor((std::floor(h) - gap * static_cast<float>(rows + 1)) / static_cast<float>(rows));
  if (cw < 32.0f || ch < 32.0f) return g;
  g.count = n;
  g.cols = cols;
  g.rows = rows;
  for (int i = 0; i < n; ++i) {
    const int r = i / cols;
    const int c = i % cols;
    const int in_row = std::min(cols, n - r * cols);
    // Centre a short last row.
    const float row_w = static_cast<float>(in_row) * cw + static_cast<float>(in_row - 1) * gap;
    const float full_w = static_cast<float>(cols) * cw + static_cast<float>(cols - 1) * gap;
    const float shift = std::floor((full_w - row_w) * 0.5f);
    g.cells[static_cast<std::size_t>(i)] = survey_rect{
        x0 + gap + shift + static_cast<float>(c) * (cw + gap),
        y0 + gap + static_cast<float>(r) * (ch + gap), cw, ch};
  }
  return g;
}

// A picture of `img_w` x `img_h` fitted and centred in `cell`, whole pixels.
// A small file is enlarged to fill its cell too: survey is for comparing.
[[nodiscard]] inline survey_rect survey_fit(float img_w, float img_h, const survey_rect& cell) noexcept {
  if (img_w <= 0.0f || img_h <= 0.0f || cell.w <= 0.0f || cell.h <= 0.0f) return cell;
  const float s = std::min(cell.w / img_w, cell.h / img_h);
  const float w = std::round(img_w * s);
  const float h = std::round(img_h * s);
  return survey_rect{std::round(cell.x + (cell.w - w) * 0.5f), std::round(cell.y + (cell.h - h) * 0.5f), w, h};
}

// Which items survey shows. `candidates` are folder indices in folder order:
// the marked stills when anything is marked, else every still. The window of
// at most nine holds `current` when it is a candidate (centred on it as far as
// the ends allow), else starts at the first candidate after it (or the last
// nine). `focus` is current's cell, else 0.
struct survey_pick_result {
  std::vector<std::uint32_t> items;
  int focus = 0;
};

[[nodiscard]] inline survey_pick_result survey_pick(std::span<const std::uint32_t> candidates,
                                                    std::uint32_t current) {
  survey_pick_result out;
  const std::size_t n = candidates.size();
  if (n == 0) return out;
  const std::size_t take = std::min<std::size_t>(n, kSurveyMaxCells);
  // Where current is, or would be.
  const auto it = std::lower_bound(candidates.begin(), candidates.end(), current);
  const std::size_t at = static_cast<std::size_t>(it - candidates.begin());
  const bool exact = it != candidates.end() && *it == current;
  std::size_t first = 0;
  if (exact) {
    // Centre on current: four before it in a full 3x3, as many as fit at the ends.
    const std::size_t before = (take - 1) / 2;
    first = at > before ? at - before : 0;
  } else {
    first = at;
  }
  if (first + take > n) first = n - take;
  out.items.assign(candidates.begin() + static_cast<std::ptrdiff_t>(first),
                   candidates.begin() + static_cast<std::ptrdiff_t>(first + take));
  out.focus = exact ? static_cast<int>(at - first) : 0;
  return out;
}

// The arrows move the focus ring. Left / right walk the cells in reading order
// (wrapping across rows, stopping at the ends); up / down move a row and stay
// put at the top or bottom, or when the row below is short of that column.
enum class survey_dir : std::uint8_t { left, right, up, down };

[[nodiscard]] constexpr int survey_move(int focus, survey_dir d, int cols, int n) noexcept {
  if (n <= 0 || cols <= 0) return 0;
  focus = focus < 0 ? 0 : (focus >= n ? n - 1 : focus);
  switch (d) {
    case survey_dir::left: return focus > 0 ? focus - 1 : focus;
    case survey_dir::right: return focus + 1 < n ? focus + 1 : focus;
    case survey_dir::up: return focus - cols >= 0 ? focus - cols : focus;
    case survey_dir::down: return focus + cols < n ? focus + cols : focus;
  }
  return focus;
}

// The cell under a canvas point, or -1 (a click focuses a cell).
[[nodiscard]] inline int survey_hit(const survey_grid& g, float px, float py) noexcept {
  for (int i = 0; i < g.count; ++i) {
    const survey_rect& r = g.cells[static_cast<std::size_t>(i)];
    if (px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h) return i;
  }
  return -1;
}

}  // namespace mv::shell
