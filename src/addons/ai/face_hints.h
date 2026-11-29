// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// People: faces the camera marked (docs/design/17 "Faces the camera marked").
// An iPhone writes the faces it found into the photo's XMP (MWG regions); the
// host reads them (host::face_hints). They are hints, never faces: a box has
// no landmarks, so it cannot be aligned for the embedder. A hint People's own
// full-frame pass did not find is looked at again, cut from the photo at a
// larger size, and what the detector finds there is a face like any other.
// Pure geometry: no model, no I/O, tested on its own.
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include <mediaviewer/mediaviewer_addon.h>

#include "addons/ai/faces.h"

namespace mv::ai {

// A hint is People's when a face it found overlaps it by this (IoU).
inline constexpr float kHintFoundIou = 0.3f;
// The crop around a hint, as a multiple of its longer side: room for the
// detector to see a whole head (and a box that is a little off).
inline constexpr float kHintCropScale = 3.0f;
// The face found in a hint's crop must overlap the hint by this.
inline constexpr float kHintMatchIou = 0.2f;
// The long edge a hint's crop is cut from (the photo, for a 12 MP camera).
inline constexpr std::uint32_t kHintEdge = 4096;

struct face_rect {
  float x = 0, y = 0, w = 0, h = 0;  // 0..1, top-left corner
};

[[nodiscard]] inline float face_iou(const face_rect& a, const face_rect& b) noexcept {
  const float ix = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
  const float iy = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
  const float inter = ix * iy;
  const float uni = a.w * a.h + b.w * b.h - inter;
  return uni > 0 ? inter / uni : 0.0f;
}

[[nodiscard]] inline face_rect rect_of(const face_in& f) noexcept { return {f.x, f.y, f.w, f.h}; }
[[nodiscard]] inline face_rect rect_of(const mv_addon_face_hint& h) noexcept { return {h.x, h.y, h.w, h.h}; }

// The hints no face in `found` already is, in the hints' order.
[[nodiscard]] inline std::vector<face_rect> unfound_hints(std::span<const mv_addon_face_hint> hints,
                                                          std::span<const face_in> found) {
  std::vector<face_rect> out;
  for (const mv_addon_face_hint& h : hints) {
    const face_rect r = rect_of(h);
    if (!(r.w > 0 && r.h > 0 && r.x >= 0 && r.y >= 0 && r.x + r.w <= 1.0001f && r.y + r.h <= 1.0001f)) continue;
    const bool known = std::any_of(found.begin(), found.end(),
                                   [&](const face_in& f) { return face_iou(rect_of(f), r) >= kHintFoundIou; });
    if (!known) out.push_back(r);
  }
  return out;
}

struct pixel_rect {
  std::uint32_t x = 0, y = 0, w = 0, h = 0;
};

// The square around a hint, kHintCropScale times its longer side in pixels of
// a width x height picture, moved (then cut) to stay inside it.
[[nodiscard]] inline pixel_rect hint_crop(const face_rect& r, std::uint32_t width, std::uint32_t height) noexcept {
  const float fw = static_cast<float>(width), fh = static_cast<float>(height);
  const float side = std::max(r.w * fw, r.h * fh) * kHintCropScale;
  const float sw = std::min(side, fw), sh = std::min(side, fh);
  const float cx = (r.x + r.w / 2) * fw, cy = (r.y + r.h / 2) * fh;
  const float x0 = std::clamp(cx - sw / 2, 0.0f, fw - sw);
  const float y0 = std::clamp(cy - sh / 2, 0.0f, fh - sh);
  pixel_rect p;
  p.x = static_cast<std::uint32_t>(x0);
  p.y = static_cast<std::uint32_t>(y0);
  p.w = std::min(width - p.x, static_cast<std::uint32_t>(sw + 0.5f));
  p.h = std::min(height - p.y, static_cast<std::uint32_t>(sh + 0.5f));
  return p;
}

// A face found in a crop, moved into the whole picture's 0..1 (box and landmarks).
inline void face_from_crop(face_in& f, const pixel_rect& c, std::uint32_t width, std::uint32_t height) noexcept {
  const float fw = static_cast<float>(width), fh = static_cast<float>(height);
  const float sx = static_cast<float>(c.w) / fw, sy = static_cast<float>(c.h) / fh;
  const float ox = static_cast<float>(c.x) / fw, oy = static_cast<float>(c.y) / fh;
  f.x = ox + f.x * sx;
  f.y = oy + f.y * sy;
  f.w *= sx;
  f.h *= sy;
  for (std::size_t k = 0; k < f.landmarks.size(); k += 2) {
    f.landmarks[k] = ox + f.landmarks[k] * sx;
    f.landmarks[k + 1] = oy + f.landmarks[k + 1] * sy;
  }
}

// Of the faces found in a hint's crop (already in the whole picture's 0..1),
// the hint's own: the best overlap, at least kHintMatchIou. -1 when none.
[[nodiscard]] inline int hint_match(std::span<const face_in> got, const face_rect& hint) noexcept {
  int best = -1;
  float best_iou = kHintMatchIou;
  for (std::size_t i = 0; i < got.size(); ++i) {
    const float iou = face_iou(rect_of(got[i]), hint);
    if (iou >= best_iou) {
      best_iou = iou;
      best = static_cast<int>(i);
    }
  }
  return best;
}

}  // namespace mv::ai
