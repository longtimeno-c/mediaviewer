// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 10 export (docs/design/07 "Export"): the edit stack baked at full resolution
// into a *new* file (rule 5 — the original is never the target), with a
// metadata preservation policy.
//
// Two paths, chosen here and reported back so the chrome can say which ran:
//   lossless  — JPEG in, JPEG out, only rotate / flip / an MCU-aligned crop:
//               the DCT coefficients are rearranged (lossless_jpeg.h).
//   re-encode — everything else: decode, geometry on the CPU (geometry.h),
//               encode (encode.h).
//   bake      — PR 11: any colour adjust: the FP16 working image
//               (image::decode_linear — for a RAW, LibRaw's linear develop),
//               geometry and the colour kernel at full resolution
//               (edit/bake.h), encoded as sRGB.
// Either way the output is upright: EXIF Orientation = 1, EXIF pixel
// dimensions = the written size, tiff:Orientation in XMP = 1.
// #288: and one resolution — the stack's stated one (geometry::resize.stated),
// else export_options::encode.stated, else the source's (source_resolution) —
// in the JFIF density or pHYs and in
// EXIF X/YResolution where those tags exist, so the file does not contradict
// itself. A source that states none is written with none.
//
// Worker thread only. Pure bytes in, bytes out: the host reads the source and
// writes the result (io::write_new), so this is testable without a disk.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/job_system.h"
#include "core/result.h"
#include "edit/adjust.h"
#include "edit/edit_stack.h"
#include "edit/encode.h"
#include "edit/metadata_policy.h"

namespace mv::edit {

struct export_options {
  encode_options encode{};
  metadata_policy policy = metadata_policy::all;
  // Take the lossless path whenever it applies (docs/design/07: "Offer this whenever
  // the requested edit stack contains only those ops"). Off forces a re-encode.
  bool prefer_lossless = true;
  // The export dialog's size: the long edge in pixels, applied on top of the
  // stack (it replaces a resize op's pixel size; a resolution the stack
  // states is kept). 0 = the stack's own size.
  std::uint32_t long_edge = 0;
};

struct export_result {
  std::vector<std::uint8_t> bytes;
  bool lossless = false;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// `g` is relative to what the viewer displays (the decoded, oriented image).
// `carried` is the metadata of a source this module cannot read itself (HEIC,
// TIFF, RAW, WebP: meta::read_carried, which the host runs — edit/ and meta/
// are siblings). Ignored for JPEG and PNG sources, which are read here.
[[nodiscard]] result<export_result> export_image(std::span<const std::uint8_t> source,
                                                 const geometry& g, const export_options& opt,
                                                 const job_context* ctx = nullptr,
                                                 const metadata_blobs* carried = nullptr);
// PR 11: with colour adjusts. An identity `c` is exactly the overload above.
[[nodiscard]] result<export_result> export_image(std::span<const std::uint8_t> source,
                                                 const geometry& g, const colour& c,
                                                 const export_options& opt,
                                                 const job_context* ctx = nullptr,
                                                 const metadata_blobs* carried = nullptr);

// The metadata an export carries for `source` under `policy`, before the
// orientation / dimension patch. JPEG (APP1) and PNG (eXIf, iTXt XMP) are read
// here; any other source uses `carried` when given. The policy applies to
// both.
[[nodiscard]] metadata_blobs source_metadata(std::span<const std::uint8_t> source,
                                             metadata_policy policy,
                                             const metadata_blobs* carried = nullptr);

// #288: the resolution `source` states — JPEG: the JFIF density (dots/inch or
// /cm), else EXIF X/YResolution; PNG: pHYs (per metre), else eXIf; any other
// source: `carried`'s EXIF. Not stated when none says so in an absolute unit
// (JFIF unit 0, EXIF ResolutionUnit 1, pHYs unit 0). The Adjust Size sheet
// opens on it; export keeps it when the stack states none.
[[nodiscard]] resolution source_resolution(std::span<const std::uint8_t> source,
                                           const metadata_blobs* carried = nullptr);

// Enhance (#297 slice 3): the picture a file holds at full resolution, as the
// colour bake sees it — a RAW's own develop, ICC to sRGB, upright — encoded to
// 8-bit sRGB RGBA with no geometry and no colour applied.
[[nodiscard]] result<codec::raster> full_picture(std::span<const std::uint8_t> source,
                                                 const job_context* ctx = nullptr);

// docs/plans/edit-adjust.md slice 5: the same with the edit applied, as an
// export bakes it (detail, geometry, colour), upright, 8-bit sRGB RGBA: what
// Enhance gets for the photo being edited.
[[nodiscard]] result<codec::raster> edited_picture(std::span<const std::uint8_t> source,
                                                   const geometry& g, const colour& c,
                                                   const job_context* ctx = nullptr);

// New pixels for `source`, encoded with its metadata under `opt.policy`, as
// an export carries it: Orientation 1, the written size, the EXIF thumbnail
// dropped (it would show the old picture). `pixels` is sRGB RGBA8.
[[nodiscard]] result<export_result> export_pixels(std::span<const std::uint8_t> source, const codec::raster& pixels,
                                                  const export_options& opt,
                                                  const metadata_blobs* carried = nullptr);

// Enhance's merge tools: the same with the metadata already chosen (a
// source_metadata the caller added to, such as a merge's ingredients); it is
// patched for output the same way.
[[nodiscard]] result<export_result> export_pixels_with(metadata_blobs meta, const codec::raster& pixels,
                                                       const export_options& opt);

// Issue #614 (Print, docs/design/07 "Print"): the pixels an export of `g` and
// `c` would encode, before the encode — the bake (sRGB RGBA8, tagged_srgb) when
// a colour adjust is set, else the decoded, upright source through the
// geometry with its own ICC profile kept. So a print matches the export.
// `box` bounds the result for the paper: when not {0, 0}, the picture is
// scaled down (never up) until it fits inside it (`cover` false) or just
// covers it (`cover` true, the page's fill). A RAW still develops in full;
// only the resample is smaller. Worker thread only.
[[nodiscard]] result<codec::raster> render_picture(std::span<const std::uint8_t> source,
                                                   const geometry& g, const colour& c,
                                                   size2 box = {}, bool cover = false,
                                                   const job_context* ctx = nullptr);

// The long edge (pixels) `picture` scales to so it fits in `box` (or covers
// it), or 0 when it is already no bigger than that: render_picture never
// enlarges, the printer's own resample does. Pure.
[[nodiscard]] std::uint32_t shrink_to_box(size2 picture, size2 box, bool cover) noexcept;

// "IMG_0001.HEIC" → "IMG_0001-edit.jpg". The host runs it through
// io::unique_name, so an existing export is never overwritten either.
[[nodiscard]] std::string export_file_name(std::string_view source_name, image_format format);

}  // namespace mv::edit
