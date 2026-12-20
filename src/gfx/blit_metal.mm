// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gfx/blit_metal.h"

#import <Metal/Metal.h>

#include <string>

#include "core/trace.h"
#include "gfx/adjust_kernel.h"
#include "gfx/view_aids.h"

namespace mv::gfx {
namespace {

// Line-for-line twin of gfx/blit.hlsl's vs_main/catmull_rom_1d/texel/
// sample_catmull/background_at/sample_filtered/image_px_at/finish/ps_main.
// Buffer(0) here is the Camera cbuffer's register(b0) twin (docs/design/15 binding
// note); no Tile buffer — the tiled path is not ported in PR 17.
// PR 11: the source is kMslHead, the colour kernel's own tokens
// (gfx/adjust_kernel.h — the HLSL twin pastes the same text), then kMsl.
constexpr const char kMslHead[] = R"(
#include <metal_stdlib>
using namespace metal;

struct Camera {
  float2 pan;
  float zoom;
  float opacity;
  float2 window_size;
  float2 image_size;
  float2 origin;
  float2 texture_size;
  float view_mode;  // issue #581 (gfx/view_aids.h); the retired background mode's slot (#408)
  float clipping;
  float time;
  float grid;
  // PR 10 geometry (rotate / flip / straighten / crop): output uv -> source
  // uv, affine. xyz of each row are the matrix; map0.w > 0.5 means samples
  // that land outside the source show the background (a straightened frame's
  // corners in crop mode). The identity leaves every pixel as before.
  float4 map0;
  float4 map1;
  // PR 11 colour adjust (edit::adjust_uniforms a0 .. a5); adj1.w > 0.5 runs
  // mv_adjust, which never reads adj1.w itself.
  float4 adj0;
  float4 adj1;
  float4 adj2;
  float4 adj3;
  float4 adj4;
  float4 adj5;
  float4 theme_background;  // the theme's canvas, linear RGB
};

// Slice 2: the levels and curves table is buffer(1) (gfx::adjust_table).
#define MV_ADJUST_LUT_PARAM constant float4* lut,
)";

constexpr const char kMsl[] = R"(
struct VSOut { float4 pos [[position]]; };

vertex VSOut vs_main(uint id [[vertex_id]]) {
  VSOut o;
  float2 uv = float2(float((id << 1) & 2), float(id & 2));
  o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
  return o;
}

static float4 catmull_rom_1d(float4 a, float4 b, float4 c, float4 d, float t) {
  float t2 = t * t;
  float t3 = t2 * t;
  return 0.5 * ((2.0 * b) +
                (-a + c) * t +
                (2.0 * a - 5.0 * b + 4.0 * c - d) * t2 +
                (-a + 3.0 * b - 3.0 * c + d) * t3);
}

static float4 texel(texture2d<float> tex, sampler samp_point, int2 p, float2 tex_size) {
  return tex.sample(samp_point, (float2(p) + 0.5) / tex_size, level(0));
}

static float4 sample_catmull(texture2d<float> tex, sampler samp_point, float2 uv,
                             float2 tex_size) {
  float2 pos = uv * tex_size - 0.5;
  float2 f = fract(pos);
  int2 i = int2(floor(pos));
  float4 rows[4];
  for (int y = -1; y <= 2; ++y) {
    float4 c0 = texel(tex, samp_point, i + int2(-1, y), tex_size);
    float4 c1 = texel(tex, samp_point, i + int2( 0, y), tex_size);
    float4 c2 = texel(tex, samp_point, i + int2( 1, y), tex_size);
    float4 c3 = texel(tex, samp_point, i + int2( 2, y), tex_size);
    rows[y + 1] = catmull_rom_1d(c0, c1, c2, c3, f.x);
  }
  return saturate(catmull_rom_1d(rows[0], rows[1], rows[2], rows[3], f.y));
}

// Issue #408: around the picture and through its alpha is the theme's canvas,
// the colour the chrome paints; there is no canvas background of its own.
static float3 background_at(constant Camera& cam, float2 screen) {
  (void)screen;
  return cam.theme_background.rgb;
}

static float4 sample_filtered(constant Camera& cam, texture2d<float> img, sampler samp_aniso,
                              sampler samp_point, float2 uv, float2 tex_size) {
  if (cam.zoom >= 4.0) return img.sample(samp_point, uv, level(0));
  if (cam.zoom >= 1.0) return sample_catmull(img, samp_point, uv, tex_size);
  return img.sample(samp_aniso, uv);
}

static float2 image_px_at(constant Camera& cam, float2 screen) {
  return cam.pan + (screen - (cam.origin + cam.window_size * 0.5)) / cam.zoom;
}

// Issue #581: focus peaking's nine samples, one screen pixel apart, at the
// mip that matches the screen (blit.hlsl's src_at / peak_at).
static float2 src_at(constant Camera& cam, float2 image_px) {
  float3 h = float3(image_px / cam.image_size, 1.0);
  return float2(dot(cam.map0.xyz, h), dot(cam.map1.xyz, h));
}

static float peak_at(constant Camera& cam, texture2d<float> tex, sampler samp, float2 image_px,
                     float2 tex_size) {
  float2 per = float2(length(float2(cam.map0.x, cam.map1.x)), length(float2(cam.map0.y, cam.map1.y)));
  float texels = max(tex_size.x * per.x / cam.image_size.x, tex_size.y * per.y / cam.image_size.y) / cam.zoom;
  float lod = max(0.0, log2(max(texels, 1e-6)));
  float l[9];
  for (int j = -1; j <= 1; ++j) {
    for (int i = -1; i <= 1; ++i) {
      float3 c = tex.sample(samp, src_at(cam, image_px + float2(i, j) / cam.zoom), level(lod)).rgb;
      l[(j + 1) * 3 + (i + 1)] = mv_peak_luma(c);
    }
  }
  return mv_peak_strength(l[0], l[1], l[2], l[3], l[5], l[6], l[7], l[8]);
}

static float4 finish(constant Camera& cam, constant float4* lut, float4 c, float2 screen,
                     float2 image_px, float peak) {
  // PR 11: the edit's colour, in linear light, before anything is composited.
  // The vignette's place: offset from the output's centre, corner at 1.
  if (cam.adj1.w > 0.5) {
    float4 pos = float4((image_px - cam.image_size * 0.5) * (2.0 / length(cam.image_size)), 0.0, 0.0);
    c.rgb = mv_adjust(lut, c.rgb, pos, cam.adj0, cam.adj1, cam.adj2, cam.adj3, cam.adj4, cam.adj5);
  }
  // Issue #581: R / G / B / luma isolation shows a channel as grey.
  if (cam.view_mode > 1.5) c.rgb = mv_isolate(c.rgb, cam.view_mode);
  float3 bg = background_at(cam, screen);
  float3 rgb = mix(bg, c.rgb, saturate(c.a));
  if (peak > 0.0) rgb = mv_peak_tint(rgb, peak);

  // Issue #581: clipping 2 is steady (no flash, the canvas idles with it up).
  if (cam.clipping > 0.5 && (cam.clipping > 1.5 || fract(cam.time * 2.0) < 0.5)) {
    float hi = max(c.r, max(c.g, c.b));
    if (hi >= 0.9911) rgb = float3(1.0, 0.0, 0.0);
    else if (hi <= 0.0003) rgb = float3(0.0, 0.25, 1.0);
  }

  if (cam.grid > 0.5 && cam.zoom >= 4.0) {
    float2 f = fract(image_px);
    float edge = 1.0 / cam.zoom;
    if (f.x < edge || f.y < edge) rgb *= 0.6;
  }
  return float4(rgb, cam.opacity);
}

fragment float4 ps_main(VSOut vin [[stage_in]],
                        constant Camera& cam [[buffer(0)]],
                        constant float4* lut [[buffer(1)]],
                        texture2d<float> img [[texture(0)]],
                        sampler samp_aniso [[sampler(0)]],
                        sampler samp_point [[sampler(1)]]) {
  float2 image_px = image_px_at(cam, vin.pos.xy);
  float2 uv = image_px / cam.image_size;
  if (any(uv < 0.0) || any(uv > 1.0)) {
    return float4(background_at(cam, vin.pos.xy), cam.opacity);
  }
  float3 h = float3(uv, 1.0);
  float2 src = float2(dot(cam.map0.xyz, h), dot(cam.map1.xyz, h));
  if (cam.map0.w > 0.5 && (any(src < 0.0) || any(src > 1.0))) {
    return float4(background_at(cam, vin.pos.xy), cam.opacity);
  }
  float peak = (cam.view_mode > 0.5 && cam.view_mode < 1.5)
                   ? peak_at(cam, img, samp_aniso, image_px, cam.texture_size) : 0.0;
  return finish(cam, lut, sample_filtered(cam, img, samp_aniso, samp_point, src, cam.texture_size),
               vin.pos.xy, image_px, peak);
}
)";

struct alignas(16) camera_cb {
  float pan_x, pan_y;
  float zoom;
  float opacity;
  float window_w, window_h;
  float image_w, image_h;
  float origin_x, origin_y;
  float texture_w, texture_h;
  float view_mode, clipping, time, grid;  // view_mode: issue #581, the retired background mode's slot (#408)
  float map0[4];
  float map1[4];
  float adj[kAdjustVectors][4];  // adj0 .. adj5
  float theme_background[4];
};

static_assert(sizeof(camera_cb) == 208, "keep in sync with the MSL Camera struct");

}  // namespace

blitter_mac::~blitter_mac() { destroy(); }

expected blitter_mac::create(void* mtl_device, std::uint64_t pixel_format) noexcept {
  destroy();
  if (!mtl_device) return err(status::invalid_arg);

  id<MTLDevice> device = (__bridge id<MTLDevice>)mtl_device;

  NSError* compile_error = nil;
  // Issue #581: then the view aids, the same tokens blit.hlsl includes.
  const std::string source = std::string(kMslHead) + kernel::kAdjustKernelText + "\n" +
                             kernel::kViewAidsText + "\n" + kMsl;
  id<MTLLibrary> library = [device newLibraryWithSource:@(source.c_str())
                                                  options:nil
                                                    error:&compile_error];
  if (!library) {
    MV_LOG_ERROR("blitter_mac: MSL compile failed: %s",
                compile_error ? compile_error.localizedDescription.UTF8String : "unknown");
    return err(status::internal);
  }
  id<MTLFunction> vs = [library newFunctionWithName:@"vs_main"];
  id<MTLFunction> ps = [library newFunctionWithName:@"ps_main"];
  if (!vs || !ps) return err(status::internal);

  MTLRenderPipelineDescriptor* desc = [MTLRenderPipelineDescriptor new];
  desc.vertexFunction = vs;
  desc.fragmentFunction = ps;
  desc.colorAttachments[0].pixelFormat = static_cast<MTLPixelFormat>(pixel_format);

  NSError* pso_error = nil;
  id<MTLRenderPipelineState> opaque = [device newRenderPipelineStateWithDescriptor:desc
                                                                              error:&pso_error];
  if (!opaque) {
    MV_LOG_ERROR("blitter_mac: opaque PSO failed: %s",
                pso_error ? pso_error.localizedDescription.UTF8String : "unknown");
    return err(status::internal);
  }

  // The fade: blended in linear light (the drawable is _sRGB), same as the
  // D3D11 blend_alpha_ state.
  desc.colorAttachments[0].blendingEnabled = YES;
  desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
  desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
  desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
  desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
  desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;

  pso_error = nil;
  id<MTLRenderPipelineState> blend = [device newRenderPipelineStateWithDescriptor:desc
                                                                             error:&pso_error];
  if (!blend) {
    MV_LOG_ERROR("blitter_mac: blend PSO failed: %s",
                pso_error ? pso_error.localizedDescription.UTF8String : "unknown");
    return err(status::internal);
  }

  MTLSamplerDescriptor* aniso_desc = [MTLSamplerDescriptor new];
  aniso_desc.minFilter = MTLSamplerMinMagFilterLinear;
  aniso_desc.magFilter = MTLSamplerMinMagFilterLinear;
  aniso_desc.mipFilter = MTLSamplerMipFilterLinear;
  aniso_desc.maxAnisotropy = 16;
  aniso_desc.sAddressMode = MTLSamplerAddressModeClampToEdge;
  aniso_desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
  id<MTLSamplerState> aniso = [device newSamplerStateWithDescriptor:aniso_desc];

  MTLSamplerDescriptor* point_desc = [MTLSamplerDescriptor new];
  point_desc.minFilter = MTLSamplerMinMagFilterNearest;
  point_desc.magFilter = MTLSamplerMinMagFilterNearest;
  point_desc.mipFilter = MTLSamplerMipFilterNearest;
  point_desc.sAddressMode = MTLSamplerAddressModeClampToEdge;
  point_desc.tAddressMode = MTLSamplerAddressModeClampToEdge;
  id<MTLSamplerState> point = [device newSamplerStateWithDescriptor:point_desc];

  if (!aniso || !point) return err(status::internal);

  pipeline_opaque_ = (__bridge_retained void*)opaque;
  pipeline_blend_ = (__bridge_retained void*)blend;
  sampler_aniso_ = (__bridge_retained void*)aniso;
  sampler_point_ = (__bridge_retained void*)point;
  return {};
}

void blitter_mac::destroy() noexcept {
  if (sampler_point_) { (void)(__bridge_transfer id)sampler_point_; sampler_point_ = nullptr; }
  if (sampler_aniso_) { (void)(__bridge_transfer id)sampler_aniso_; sampler_aniso_ = nullptr; }
  if (pipeline_blend_) { (void)(__bridge_transfer id)pipeline_blend_; pipeline_blend_ = nullptr; }
  if (pipeline_opaque_) { (void)(__bridge_transfer id)pipeline_opaque_; pipeline_opaque_ = nullptr; }
}

void blitter_mac::draw(void* encoder_ptr, void* texture_ptr, const blit_params_mac& p) noexcept {
  if (!encoder_ptr || !texture_ptr || !pipeline_opaque_ || !pipeline_blend_) return;

  id<MTLRenderCommandEncoder> encoder = (__bridge id<MTLRenderCommandEncoder>)encoder_ptr;
  id<MTLTexture> texture = (__bridge id<MTLTexture>)texture_ptr;
  id<MTLRenderPipelineState> pso =
      (__bridge id<MTLRenderPipelineState>)(p.opacity < 0.999f ? pipeline_blend_
                                                                : pipeline_opaque_);

  camera_cb cb{};
  cb.pan_x = p.pan_x;
  cb.pan_y = p.pan_y;
  cb.zoom = (p.zoom > 0.0f) ? p.zoom : 1.0f;
  cb.opacity = p.opacity < 0.0f ? 0.0f : (p.opacity > 1.0f ? 1.0f : p.opacity);
  cb.window_w = p.window_w;
  cb.window_h = p.window_h;
  cb.image_w = p.image_w;
  cb.image_h = p.image_h;
  cb.origin_x = p.origin_x;
  cb.origin_y = p.origin_y;
  cb.texture_w = p.texture_w > 0.0f ? p.texture_w : p.image_w;
  cb.texture_h = p.texture_h > 0.0f ? p.texture_h : p.image_h;
  cb.clipping = static_cast<float>(p.clipping);
  cb.view_mode = static_cast<float>(p.view_mode);  // issue #581, the old unused0
  cb.time = p.time_seconds;
  cb.grid = p.pixel_grid ? 1.0f : 0.0f;
  for (int i = 0; i < 3; ++i) cb.theme_background[i] = p.theme_background[i];
  cb.map0[0] = p.uv_map[0];
  cb.map0[1] = p.uv_map[1];
  cb.map0[2] = p.uv_map[2];
  cb.map0[3] = p.clip_to_source ? 1.0f : 0.0f;
  cb.map1[0] = p.uv_map[3];
  cb.map1[1] = p.uv_map[4];
  cb.map1[2] = p.uv_map[5];
  cb.map1[3] = 0.0f;
  for (int v = 0; v < kAdjustVectors; ++v) {
    for (int i = 0; i < 4; ++i) cb.adj[v][i] = p.adjust_u.a[v][i];
  }
  cb.adj[1][3] = p.adjust ? 1.0f : 0.0f;

  [encoder setRenderPipelineState:pso];
  [encoder setFragmentBytes:&cb length:sizeof(cb) atIndex:0];
  // Slice 2: the table, copied with the draw only while levels, a curve,
  // selective colour or a red-eye fix is set; otherwise one row stands in
  // (the kernel does not read it).
  if (p.adjust && reads_table(p.adjust_u)) {
    [encoder setFragmentBytes:&p.adjust_t length:sizeof(adjust_table) atIndex:1];
  } else {
    [encoder setFragmentBytes:&p.adjust_t length:16 atIndex:1];
  }
  [encoder setFragmentTexture:texture atIndex:0];
  [encoder setFragmentSamplerState:(__bridge id<MTLSamplerState>)sampler_aniso_ atIndex:0];
  [encoder setFragmentSamplerState:(__bridge id<MTLSamplerState>)sampler_point_ atIndex:1];
  [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

}  // namespace mv::gfx
