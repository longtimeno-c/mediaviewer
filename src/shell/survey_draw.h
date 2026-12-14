// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #579: survey's overlay, drawn on ImGui's foreground list in the
// present that was already going out, one body for both labs (as
// cull_hud_draw.h is): the focus ring, a dimmed veil over rejected cells,
// each cell's cull line, and a "loading" hint for a cell with no pixels yet.
// The layout is shell/survey.h; the pictures themselves are blits per cell.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>

#include "imgui.h"
#include "shell/cull_hud.h"
#include "shell/cull_hud_draw.h"
#include "shell/input_state.h"
#include "shell/survey.h"

namespace mv::shell {

// `pictures[i]` is the fitted picture's rect in cell i (w 0 when the cell has
// nothing to draw yet). `accent_rgba` is input_snapshot::home.accent.
inline void draw_survey_overlay(ImDrawList* fg, ImFont* font, const survey_grid& g, int focus,
                                const std::array<input_snapshot::survey_mark, kSurveyMaxCells>& marks,
                                const std::array<survey_rect, kSurveyMaxCells>& pictures,
                                std::uint32_t accent_rgba, float dpi_scale) noexcept {
  if (!fg || g.count <= 0) return;
  const float s = dpi_scale > 0.0f ? dpi_scale : 1.0f;
  const float ring = std::round(kSurveyRingDip * s);
  for (int i = 0; i < g.count; ++i) {
    const survey_rect& cell = g.cells[static_cast<std::size_t>(i)];
    const survey_rect& pic = pictures[static_cast<std::size_t>(i)];
    const input_snapshot::survey_mark& m = marks[static_cast<std::size_t>(i)];
    if (pic.w <= 0.0f) {
      const char* wait = "\xE2\x80\xA6";  // an ellipsis: the cell's thumbnail is on its way
      const float fs = 22.0f * s;
      const ImVec2 sz = font->CalcTextSizeA(fs, 1e9f, 0.0f, wait);
      fg->AddText(font, fs, ImVec2(cell.x + (cell.w - sz.x) * 0.5f, cell.y + (cell.h - sz.y) * 0.5f),
                  IM_COL32(200, 200, 206, 160), wait);
    }
    const survey_rect& r = pic.w > 0.0f ? pic : cell;
    if (m.known && m.rating < 0) {
      // A rejected frame reads as set aside at a glance, as in Lightroom.
      fg->AddRectFilled(ImVec2(r.x, r.y), ImVec2(r.x + r.w, r.y + r.h), IM_COL32(0, 0, 0, 120));
    }
    if (m.known && (m.rating != 0 || m.label != 0)) {
      draw_cull_hud(fg, font, cull_hud_of(m.rating, m.label), cell.x + cell.w * 0.5f,
                    cell.y + cell.h - 8.0f * s, s * 0.8f, 1.0f);
    }
    if (i == focus) {
      const ImU32 accent = IM_COL32((accent_rgba >> 24) & 0xFFu, (accent_rgba >> 16) & 0xFFu,
                                    (accent_rgba >> 8) & 0xFFu, 255);
      const float o = ring * 0.5f + 1.0f;
      fg->AddRect(ImVec2(r.x - o, r.y - o), ImVec2(r.x + r.w + o, r.y + r.h + o), accent, 2.0f * s,
                  ImDrawFlags_None, ring);
    }
  }
}

}  // namespace mv::shell
