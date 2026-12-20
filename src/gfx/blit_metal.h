// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Image blit, Metal twin of gfx/blit.hlsl (docs/design/15 "Shaders": hand-written
// HLSL/MSL twins, same algorithm, register binding documented in a comment).
// Single-texture path only — the tiled-pyramid path (vs_tile/ps_tile) is PR 4/7
// territory and stays D3D11-only until Milestone F reaches image tiling.
#pragma once

#include <cstdint>

#include "core/result.h"
#include "gfx/adjust_kernel.h"

namespace mv::gfx {

struct blit_params_mac {
  float pan_x = 0.0f;
  float pan_y = 0.0f;
  float zoom = 1.0f;
  float window_w = 1.0f;
  float window_h = 1.0f;
  float image_w = 1.0f;
  float image_h = 1.0f;
  // The bound texture's own size when smaller than the image. 0 = image size.
  float texture_w = 0.0f;
  float texture_h = 0.0f;
  float opacity = 1.0f;
  float origin_x = 0.0f;
  float origin_y = 0.0f;
  // The theme's canvas token, linear RGB — same as blit_params (issue #408).
  float theme_background[3] = {0.016f, 0.018f, 0.024f};
  std::uint8_t clipping = 0;   // gfx::clipping_mode (issue #581: 2 steady)
  std::uint8_t view_mode = 0;  // gfx::view_mode (issue #581)
  float time_seconds = 0.0f;
  bool pixel_grid = true;
  // PR 10 edit geometry: output uv -> source uv (edit::placement::map). With
  // a map, image_w/h are the *edited* size and texture_w/h must be the
  // texture's own. `clip_to_source` shows the background where a sample
  // falls outside the source (crop mode's straightened frame).
  float uv_map[6] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  bool clip_to_source = false;
  // PR 11 colour adjust, twin of blit_params: MV_ADJUST_KERNEL (the same
  // tokens as the HLSL, gfx/adjust_kernel.h) on the sample, before the
  // background blend and the blinkies. edit::adjust_uniforms' a0 .. a5.
  bool adjust = false;
  adjust_vectors adjust_u;
  adjust_table adjust_t;  // slices 2-3: read when reads_table(adjust_u)
};

class blitter_mac {
 public:
  blitter_mac() = default;
  ~blitter_mac();

  blitter_mac(const blitter_mac&) = delete;
  blitter_mac& operator=(const blitter_mac&) = delete;

  // `mtl_device` is id<MTLDevice>, `pixel_format` is MTLPixelFormat (the
  // drawable's — MTLPixelFormatBGRA8Unorm_sRGB in the lab, matching main_mac.mm).
  [[nodiscard]] expected create(void* mtl_device, std::uint64_t pixel_format) noexcept;
  void destroy() noexcept;

  // `encoder` is id<MTLRenderCommandEncoder>, `texture` is id<MTLTexture>.
  void draw(void* encoder, void* texture, const blit_params_mac& p) noexcept;

 private:
  void* pipeline_opaque_ = nullptr;   // id<MTLRenderPipelineState>
  void* pipeline_blend_ = nullptr;    // id<MTLRenderPipelineState>
  void* sampler_aniso_ = nullptr;     // id<MTLSamplerState>
  void* sampler_point_ = nullptr;     // id<MTLSamplerState>
};

}  // namespace mv::gfx
