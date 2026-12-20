// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Image blit: linear sample of an 8-bit sRGB texture into the 8-bit sRGB
// swapchain. Filter follows docs/design/03: anisotropic/trilinear when zoomed out,
// Catmull-Rom between 100 % and 400 %, nearest above 400 %.
#pragma once

#include <span>

#include "core/result.h"
#include "gfx/adjust_kernel.h"
#include "gfx/device.h"

namespace mv::gfx {

struct blit_params {
  float pan_x = 0.0f;
  float pan_y = 0.0f;
  float zoom = 1.0f;
  float window_w = 1.0f;
  float window_h = 1.0f;
  // The image the camera is looking at, in full-resolution pixels.
  float image_w = 1.0f;
  float image_h = 1.0f;
  // The bound texture's own size when it is smaller than the image (a preview
  // or a tiled image's overview stretched over the same rect). 0 = image size.
  float texture_w = 0.0f;
  float texture_h = 0.0f;
  // < 1 blends over what is already in the target (preview → full fade).
  float opacity = 1.0f;
  // Top-left of the usable canvas in swapchain pixels. The command-bar strip
  // is above this; fit/pan are in this rect, not the full client.
  float origin_x = 0.0f;
  float origin_y = 0.0f;
  // What shows around the picture and through its alpha: the theme's canvas
  // token, linear RGB, resolved by the host's UI thread (issue #408: there is
  // no canvas background of its own). Then the docs/design/16 view overlays,
  // all in the same draw (no extra pass).
  float theme_background[3] = {0.016f, 0.018f, 0.024f};
  // Display-referred clipping warnings (gfx::clipping_mode): 1 blinks on
  // `time_seconds`, 2 is steady (issue #581).
  std::uint8_t clipping = 0;
  // Issue #581 (gfx::view_mode): 0 normal, 1 focus peaking, 2..4 R / G / B, 5 luma.
  std::uint8_t view_mode = 0;
  float time_seconds = 0.0f;
  // One-pixel grid, drawn only at >= 400 % whatever this says.
  bool pixel_grid = true;
  // PR 10 edit geometry, twin of blit_params_mac: output uv -> source uv
  // (edit::placement::map).
  float uv_map[6] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  bool clip_to_source = false;
  // The tile path's half (draw_tiles): the inverse map, and the source's
  // full-resolution size (0 = image_w/h, i.e. unedited). Tiles are chosen and
  // placed in the source's pixels and reach the screen through these.
  float uv_inverse[6] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
  float source_w = 0.0f;
  float source_h = 0.0f;
  // PR 11 colour adjust, twin of blit_params_mac: gfx/adjust_kernel.h's
  // MV_ADJUST_KERNEL on every sample, tiles included, before the background
  // blend and the clipping blinkies (so `C` blinks what the edit clips).
  // The uniforms are edit::adjust_uniforms' a0 .. a5.
  bool adjust = false;
  adjust_vectors adjust_u;
  adjust_table adjust_t;  // slices 2-3: read when reads_table(adjust_u)
};

// One tile of a tiled pyramid (image/tiles.h), as the render thread draws it.
// `srv` is a 260x260 two-mip texture whose content starts 2 texels in.
struct tile_quad {
  ID3D11ShaderResourceView* srv = nullptr;
  float origin_x = 0.0f;  // content top-left, in pixels of its level
  float origin_y = 0.0f;
  float scale_x = 1.0f;   // full-resolution pixels per level pixel
  float scale_y = 1.0f;
  float content_w = 256.0f;  // level pixels of real content (edge tiles are smaller)
  float content_h = 256.0f;
};

class blitter {
 public:
  blitter() = default;
  ~blitter();

  blitter(const blitter&) = delete;
  blitter& operator=(const blitter&) = delete;

  [[nodiscard]] expected create(ID3D11Device* device);
  void destroy() noexcept;

  void draw(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* image, const blit_params& p) noexcept;

  // The background `draw` puts down, without sampling a texture: the base
  // pass of a tiled frame whose ready tiles cover the view
  // (image::tile_set::covers_view), in place of an overview they would
  // overdraw (issue #164).
  void draw_background(ID3D11DeviceContext* ctx, const blit_params& p) noexcept;

  // Tiles over whatever `draw` put down, in order (coarse first). Only the
  // tiles' own rects are rasterised. `p` is the same camera as the base draw.
  // The tiles' records go up in one buffer write per frame; each tile is one
  // instanced draw, since each is its own texture.
  void draw_tiles(ID3D11DeviceContext* ctx, std::span<const tile_quad> tiles,
                  const blit_params& p) noexcept;

 private:
  void bind_camera(ID3D11DeviceContext* ctx, const blit_params& p, float texture_w,
                   float texture_h) noexcept;

  com_ptr<ID3D11VertexShader> vs_;
  com_ptr<ID3D11PixelShader> ps_;
  com_ptr<ID3D11PixelShader> background_ps_;
  com_ptr<ID3D11VertexShader> tile_vs_;
  com_ptr<ID3D11PixelShader> tile_ps_;
  com_ptr<ID3D11InputLayout> tile_layout_;
  com_ptr<ID3D11Buffer> cb_;
  com_ptr<ID3D11Buffer> lut_cb_;  // slice 2: register(b1), the levels and curves table
  adjust_table lut_shown_;        // what lut_cb_ holds
  com_ptr<ID3D11Buffer> tile_instances_;  // dynamic per-instance tile records
  com_ptr<ID3D11SamplerState> aniso_;
  com_ptr<ID3D11SamplerState> point_;
  com_ptr<ID3D11BlendState> blend_;
  com_ptr<ID3D11BlendState> blend_alpha_;
  com_ptr<ID3D11RasterizerState> raster_;
};

}  // namespace mv::gfx
