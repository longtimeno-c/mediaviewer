// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #581: the culling view aids' tokens, and nothing else, shared the way
// adjust_kernel_tokens.h is: C++ (gfx/view_aids.h, the tests), HLSL (fxc's
// preprocessor includes this file from gfx/blit.hlsl) and MSL (blit_metal.mm
// pastes kViewAidsText). One body, so the D3D11, Metal and CPU twins cannot
// drift. Keep this file free of C++: no namespaces, no #pragma once, no
// includes; only float3, dot, sqrt, min, max, and literals with an f.
//
// The view mode (blit_params::view_mode, the cbuffer's old unused0):
//   0 normal      1 focus peaking
//   2 red only    3 green only    4 blue only    5 luma
// Isolation shows a channel as grey (luma: Rec.709 in linear light), after
// the edit's colour and before the background blend and the blinkies.
// Peaking is a 3x3 Sobel on p = sqrt(luma) (a perceptual scale, so a 0.1 step
// is as visible in the shadows as the highlights), the nine samples taken one
// screen pixel apart at the mip that matches the screen: what is sharp at the
// size it is shown is what lights up. Strength ramps from kPeakLow to
// kPeakHigh of the gradient's magnitude; the tint is the accent green over
// the photo, so the eye that is in focus reads at a glance.
#ifndef MV_GFX_VIEW_AIDS_TOKENS_H
#define MV_GFX_VIEW_AIDS_TOKENS_H

// MV_VIEW_AIDS_FN prefixes each function: `inline` in C++ (and so in the
// stringified MSL copy, which accepts it), nothing in HLSL.
#ifndef MV_VIEW_AIDS_FN
#define MV_VIEW_AIDS_FN
#endif

// clang-format off
#define MV_VIEW_AIDS_KERNEL                                                     \
  MV_VIEW_AIDS_FN float3 mv_isolate(float3 c, float mode) {                                     \
    float3 o = c;                                                               \
    if (mode > 1.5f && mode < 2.5f) o = float3(c.x, c.x, c.x);                  \
    if (mode > 2.5f && mode < 3.5f) o = float3(c.y, c.y, c.y);                  \
    if (mode > 3.5f && mode < 4.5f) o = float3(c.z, c.z, c.z);                  \
    if (mode > 4.5f) {                                                          \
      float l = dot(c, float3(0.2126f, 0.7152f, 0.0722f));                      \
      o = float3(l, l, l);                                                      \
    }                                                                           \
    return o;                                                                   \
  }                                                                             \
  MV_VIEW_AIDS_FN float mv_peak_luma(float3 c) {                                                \
    return sqrt(max(dot(c, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f));          \
  }                                                                             \
  MV_VIEW_AIDS_FN float mv_peak_strength(float l00, float l10, float l20,                       \
                         float l01, float l21,                                  \
                         float l02, float l12, float l22) {                     \
    float gx = (l20 + 2.0f * l21 + l22) - (l00 + 2.0f * l01 + l02);             \
    float gy = (l02 + 2.0f * l12 + l22) - (l00 + 2.0f * l10 + l20);             \
    float m = sqrt(gx * gx + gy * gy) * 0.25f;                                  \
    float t = (m - 0.11f) / (0.24f - 0.11f);                                    \
    return min(max(t, 0.0f), 1.0f);                                             \
  }                                                                             \
  MV_VIEW_AIDS_FN float3 mv_peak_tint(float3 rgb, float s) {                                    \
    float3 tint = float3(0.05f, 1.0f, 0.15f);                                   \
    return rgb + (tint - rgb) * (s * 0.85f);                                    \
  }
// clang-format on

#endif  // MV_GFX_VIEW_AIDS_TOKENS_H
