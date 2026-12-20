// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #581: the culling view aids (steady clipping, focus peaking, channel
// isolation), the C++ twin of what both blits run. The kernel's body is
// gfx/view_aids_tokens.h; this header makes it callable from C++ (tests, any
// CPU check) and stringifies it for the Metal source, as adjust_kernel.h does.
#pragma once

#include <cstddef>
#include <cstdint>

#include "gfx/adjust_kernel.h"

#define MV_VIEW_AIDS_FN inline
#include "gfx/view_aids_tokens.h"

namespace mv::gfx {

// `C` cycles clipping off -> blink -> steady -> off. Steady draws the red
// and blue regions without flashing, so they can be studied, and is not a
// live state: the canvas idles with it up (docs/design/03 rule 4). The value
// is what the cbuffer's `clipping` carries.
enum class clipping_mode : std::uint8_t { off = 0, blink = 1, steady = 2 };
[[nodiscard]] constexpr clipping_mode next_clipping(clipping_mode m) noexcept {
  return m == clipping_mode::off ? clipping_mode::blink
         : m == clipping_mode::blink ? clipping_mode::steady
                                     : clipping_mode::off;
}
// Only blink animates.
[[nodiscard]] constexpr bool clipping_live(clipping_mode m) noexcept { return m == clipping_mode::blink; }

// Shift+P cycles the view mode; the value is the cbuffer's `view_mode`.
enum class view_mode : std::uint8_t { normal = 0, peaking = 1, red = 2, green = 3, blue = 4, luma = 5, count };
[[nodiscard]] constexpr view_mode next_view_mode(view_mode m) noexcept {
  const auto n = static_cast<std::uint8_t>(m) + 1;
  return n >= static_cast<std::uint8_t>(view_mode::count) ? view_mode::normal : static_cast<view_mode>(n);
}
[[nodiscard]] constexpr const char* view_mode_label(view_mode m) noexcept {
  switch (m) {
    case view_mode::peaking: return "Focus peaking";
    case view_mode::red: return "Red channel";
    case view_mode::green: return "Green channel";
    case view_mode::blue: return "Blue channel";
    case view_mode::luma: return "Luminance";
    default: return "";
  }
}
[[nodiscard]] constexpr const char* clipping_label(clipping_mode m) noexcept {
  switch (m) {
    case clipping_mode::blink: return "Clipping: blink";
    case clipping_mode::steady: return "Clipping: steady";
    default: return "";
  }
}

// The canvas state label: what is on, joined, or "" with nothing on (the hosts
// draw no pill then). Written into `out` (64 bytes is always enough).
inline void view_aids_line(clipping_mode c, view_mode v, char* out, std::size_t cap) noexcept {
  if (!out || cap == 0) return;
  out[0] = 0;
  const char* parts[2] = {view_mode_label(v), clipping_label(c)};
  std::size_t n = 0;
  for (const char* p : parts) {
    if (!p[0]) continue;
    if (n > 0) {
      for (const char* s = "   \xC2\xB7   "; *s && n + 1 < cap; ++s) out[n++] = *s;
    }
    for (; *p && n + 1 < cap; ++p) out[n++] = *p;
  }
  out[n] = 0;
}

namespace kernel {
MV_VIEW_AIDS_KERNEL
// The shader twins' copy: the tokens above, one line.
inline constexpr char kViewAidsText[] = MV_ADJUST_STRINGIFY(MV_VIEW_AIDS_KERNEL);
}  // namespace kernel

}  // namespace mv::gfx
