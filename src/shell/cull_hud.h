// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #582: the on-canvas cull HUD and the O overlay's histogram, the pure
// half. In fullscreen with the chrome hidden the rating is shown nowhere, so
// keyboard culling there was blind: a small line ("five stars, four lit, and
// Red", or "Rejected") shows with `O` and flashes for about two seconds after
// any rate, label, reject or clear key.
//
// Pure maths and words, no ImGui: shell/cull_hud_draw.h is the one draw body
// both labs call, and the tests check this half. The render thread only ever
// sees the bytes the host put in meta_overlay; nothing here reads a file.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace mv::shell {

// The colour labels as meta_writer.h's colour_label numbers them (none 0,
// red 1 .. purple 5), and the words Lightroom and Bridge write.
inline constexpr int kCullLabelCount = 6;
[[nodiscard]] constexpr const char* cull_label_name(std::uint8_t label) noexcept {
  switch (label) {
    case 1: return "Red";
    case 2: return "Yellow";
    case 3: return "Green";
    case 4: return "Blue";
    case 5: return "Purple";
    default: return "";
  }
}

// xmp:Label's word to its number, case-insensitive (other apps write "red").
// 0 for none or a word no key gives.
[[nodiscard]] constexpr char cull_lower(char c) noexcept {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}
[[nodiscard]] constexpr std::uint8_t cull_label_of(std::string_view word) noexcept {
  for (std::uint8_t l = 1; l < kCullLabelCount; ++l) {
    const std::string_view name = cull_label_name(l);
    if (name.size() != word.size()) continue;
    bool same = true;
    for (std::size_t i = 0; i < name.size() && same; ++i) same = cull_lower(name[i]) == cull_lower(word[i]);
    if (same) return l;
  }
  return 0;
}

// The label's swatch, 0xRRGGBB (Lightroom's hues, readable on a dark pill).
[[nodiscard]] constexpr std::uint32_t cull_label_rgb(std::uint8_t label) noexcept {
  switch (label) {
    case 1: return 0xE5484D;
    case 2: return 0xF5D90A;
    case 3: return 0x46A758;
    case 4: return 0x3E8EDE;
    case 5: return 0x8E4EC6;
    default: return 0x000000;
  }
}

// What the HUD shows for a rating (-1 rejected, 0 none, 1..5 stars) and a
// label: how many of the five stars are lit (0 when rejected), and the words
// after them. The stars are drawn as shapes (the canvas font has no ★).
struct cull_hud_line {
  bool rejected = false;
  int stars = 0;           // lit, 0..5
  bool show_stars = true;  // false when rejected
  std::uint8_t label = 0;  // 0 none
  char words[32] = {};     // "Rejected", "Red", "No rating", "Red" ...
};

[[nodiscard]] inline cull_hud_line cull_hud_of(int rating, std::uint8_t label) noexcept {
  cull_hud_line out;
  out.label = label < kCullLabelCount ? label : 0;
  const auto put = [&](const char* s) {
    std::size_t i = 0;
    for (; s[i] && i + 1 < sizeof(out.words); ++i) out.words[i] = s[i];
    out.words[i] = '\0';
  };
  if (rating < 0) {
    out.rejected = true;
    out.show_stars = false;
    put("Rejected");
    return out;
  }
  out.stars = std::clamp(rating, 0, 5);
  if (out.label != 0) put(cull_label_name(out.label));
  else if (out.stars == 0) put("No rating");
  return out;
}

// The flash after a cull key: fully up, then a fade over its last
// kCullFadeMs. 0 once `until_ms` has passed (or with no flash).
inline constexpr std::uint64_t kCullFlashMs = 2000;
inline constexpr std::uint64_t kCullFadeMs = 400;
[[nodiscard]] constexpr float cull_flash_alpha(std::uint64_t now_ms, std::uint64_t until_ms) noexcept {
  if (until_ms == 0 || now_ms >= until_ms) return 0.0f;
  const std::uint64_t left = until_ms - now_ms;
  if (left >= kCullFadeMs) return 1.0f;
  return static_cast<float>(left) / static_cast<float>(kCullFadeMs);
}

// A five-pointed star's ten points around (cx, cy), the first pointing up:
// outer radius r, inner r * 0.45. Written to out[0..19] as x, y pairs.
inline void cull_star_points(float cx, float cy, float r, float out[20]) noexcept {
  constexpr float kPi = 3.14159265358979f;
  for (int i = 0; i < 10; ++i) {
    const float rad = (i % 2 == 0) ? r : r * 0.45f;
    const float a = -kPi * 0.5f + static_cast<float>(i) * kPi / 5.0f;
    out[i * 2] = cx + rad * std::cos(a);
    out[i * 2 + 1] = cy + rad * std::sin(a);
  }
}

// The histogram in the O overlay: image::histogram64's packed bins (R, G, B,
// luma; 64 each, 0..1000) as a polyline over a w x h box at (x, y), bin 0 at
// the left and 1000 at the top. out holds 64 x, y pairs.
inline constexpr int kHudHistogramBins = 64;
inline void histogram_polyline(const std::uint16_t* bins, int channel, float x, float y, float w,
                               float h, float out[2 * kHudHistogramBins]) noexcept {
  const std::uint16_t* c = bins + channel * kHudHistogramBins;
  for (int i = 0; i < kHudHistogramBins; ++i) {
    const float v = static_cast<float>(std::min<std::uint16_t>(c[i], 1000)) / 1000.0f;
    out[i * 2] = x + w * (static_cast<float>(i) + 0.5f) / static_cast<float>(kHudHistogramBins);
    out[i * 2 + 1] = y + h * (1.0f - v);
  }
}

}  // namespace mv::shell
