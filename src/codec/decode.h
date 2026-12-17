// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Decoder registry. Adding a format is one file plus one line in decode.cpp
// (docs/design/04-image-pipeline.md).
#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "codec/anim.h"
#include "codec/raster.h"
#include "core/job_system.h"
#include "core/result.h"

namespace mv::codec {

// `ctx` may be null (tests). When present, cancelled() is checked between
// scanline blocks so a generation bump abandons a large decode.
// `raw_thread_limit` also caps a HEIC grid's tile threads (the bundled path).
// `page` picks a page of a multi-page file (TIFF, PDF, DOCX, an ICO's sizes, a
// HEIC's top-level images); the raster says
// which page it is and how many there are. `invalid_arg` for a page past the
// end, or any page but 0 of a single-page format
// (docs/plans/audio-and-documents.md §2.3).
[[nodiscard]] result<raster> decode(std::span<const std::uint8_t> bytes,
                                    const job_context* ctx = nullptr,
                                    unsigned raw_thread_limit = 4,
                                    std::uint32_t page = 0);

// `scale_denom` is libjpeg-turbo's DCT scale: 1, 2, 4, or 8. Other values
// decode at 1:1. Preview uploads use 4; the full decode is always 1.
[[nodiscard]] result<raster> decode_jpeg(std::span<const std::uint8_t> bytes,
                                         const job_context* ctx = nullptr,
                                         int scale_denom = 1);

struct jpeg_size {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

// Reads the JPEG header only — no pixels, no scanlines. Lets a caller choose
// `scale_denom` from the real dimensions instead of guessing.
[[nodiscard]] result<jpeg_size> jpeg_dimensions(std::span<const std::uint8_t> bytes);
[[nodiscard]] result<raster> decode_png(std::span<const std::uint8_t> bytes,
                                        const job_context* ctx = nullptr);
[[nodiscard]] result<raster> decode_bmp(std::span<const std::uint8_t> bytes,
                                        const job_context* ctx = nullptr);
// GIF / WebP as a still: frame 0 only, composited on its canvas (PR 6). Later
// frames are not decoded, so this is also the animation's first pixel (rule 3).
[[nodiscard]] result<raster> decode_gif(std::span<const std::uint8_t> bytes,
                                        const job_context* ctx = nullptr);
[[nodiscard]] result<raster> decode_webp(std::span<const std::uint8_t> bytes,
                                         const job_context* ctx = nullptr);
[[nodiscard]] result<raster> decode_tiff(std::span<const std::uint8_t> bytes,
                                         const job_context* ctx = nullptr);
// One page of a multi-page TIFF. Pages are the full-resolution images in file
// order; reduced-resolution subfiles (a scanner's thumbnail IFD) are skipped.
// The raster carries page and page_count.
[[nodiscard]] result<raster> decode_tiff_page(std::span<const std::uint8_t> bytes,
                                              std::uint32_t page,
                                              const job_context* ctx = nullptr);
// The still is the largest entry (then the deepest); page_count is how many
// entries the directory describes.
[[nodiscard]] result<raster> decode_ico(std::span<const std::uint8_t> bytes,
                                        const job_context* ctx = nullptr);
// One size of an ICO (issue #211). Pages are the entries in the still's rank
// order: page 0 is decode_ico(), then smaller sizes, largest first.
[[nodiscard]] result<raster> decode_ico_page(std::span<const std::uint8_t> bytes,
                                             std::uint32_t page,
                                             const job_context* ctx = nullptr);
// `thread_limit` > 1 decodes a grid's tiles in parallel (an iPhone still is
// 48 tiles); pixels do not depend on it.
// A file with several top-level images (a burst or image collection, issue
// #211) is paged: page 0 is the primary, then the other top-level images in
// file order. Not pages: thumbnails, auxiliary images (alpha, depth, gain
// maps), a derived image's inputs, the primary's alternatives (`altr`, e.g. a
// `tmap`), and an `msf1` sequence (played as an animation). The raster carries
// page and page_count; `invalid_arg` for a page past the end.
[[nodiscard]] result<raster> decode_heic(std::span<const std::uint8_t> bytes,
                                         const job_context* ctx = nullptr,
                                         unsigned thread_limit = 1,
                                         std::uint32_t page = 0);
// The primary image's largest thumbnail item (an iPhone writes 320x240), with
// the primary's colour when it carries none. First pixel for HEIC (docs/design/04).
// `unsupported_format` when there is none, or it is not smaller than the image
// or not its shape (a thumbnail without the primary's rotation).
[[nodiscard]] result<raster> decode_heic_thumbnail(std::span<const std::uint8_t> bytes,
                                                   const job_context* ctx = nullptr);
[[nodiscard]] result<raster> decode_avif(std::span<const std::uint8_t> bytes,
                                         const job_context* ctx = nullptr);
// PDF (docs/plans/audio-and-documents.md §2.4), rendered by the OS: CoreGraphics
// on macOS (pdf_mac.cpp), Windows.Data.Pdf on Windows (pdf_win.cpp) — no bundled
// PDF library. One page, white behind it, `kPdfLongEdge` px on its long edge, in
// sRGB; the raster carries page and page_count. A password-protected file
// (one that does not open with the empty password) is the locked card, one
// page. `invalid_arg` for a page past the end. `long_edge` is the page's size;
// the first pixel and the thumbnails ask for kPdfPreviewEdge.
inline constexpr std::uint32_t kPdfLongEdge = 3200;
inline constexpr std::uint32_t kPdfPreviewEdge = 1024;
[[nodiscard]] result<raster> decode_pdf(std::span<const std::uint8_t> bytes, std::uint32_t page = 0,
                                        const job_context* ctx = nullptr,
                                        std::uint32_t long_edge = kPdfLongEdge);

// DOCX (docs/plans/audio-and-documents.md §2.5): laid out and drawn by codec/
// itself (docx.cpp over codec/text: HarfBuzz + FreeType, fonts found by the
// OS, bytes read by the reader image installs), so it is the same everywhere. A page is `long_edge` px on its long edge
// in sRGB on white; the raster carries page and page_count, which do not
// depend on the size. Readable pages, not Word's: see docx.cpp for what is drawn.
inline constexpr std::uint32_t kDocxLongEdge = 3200;
inline constexpr std::uint32_t kDocxPreviewEdge = 1024;
[[nodiscard]] result<raster> decode_docx(std::span<const std::uint8_t> bytes, std::uint32_t page = 0,
                                         const job_context* ctx = nullptr,
                                         std::uint32_t long_edge = kDocxLongEdge);
// A DOCX's words for Local search (#354, docs/plans/document-search.md §2): one
// entry per paragraph in reading order (table cells row by row), list labels
// kept, tabs and breaks as spaces, hidden runs and pictures left out. `page` is
// where decode_docx draws the paragraph's first line (a cell's: its row), so a
// match opens on the page that shows it. Nothing is drawn and no picture is
// decoded; the layout still shapes every word, so it belongs on a worker.
struct docx_paragraph {
  std::uint32_t page = 0;
  std::string text;  // UTF-8
};
[[nodiscard]] result<std::vector<docx_paragraph>> docx_text(std::span<const std::uint8_t> bytes,
                                                            const job_context* ctx = nullptr);

// PPTX (issue #429): a slide a page, laid out and drawn by codec/ itself
// (pptx.cpp over the DOCX zip, XML and text path), the same everywhere. A
// slide is `long_edge` px on its long edge in sRGB; the raster carries page
// and page_count. Readable slides, not PowerPoint's: see pptx.cpp.
inline constexpr std::uint32_t kPptxLongEdge = 3200;
inline constexpr std::uint32_t kPptxPreviewEdge = 1024;
[[nodiscard]] result<raster> decode_pptx(std::span<const std::uint8_t> bytes, std::uint32_t page = 0,
                                         const job_context* ctx = nullptr,
                                         std::uint32_t long_edge = kPptxLongEdge);

// Several pages of one document from one open of the file: the page sidebar
// (issue #429) asks for a window of small pages at once, and opening a PDF or
// laying out a DOCX per page would make page 250 cost 250 layouts. `pages` are
// rendered in the order given at `long_edge`; a page past the end is skipped.
// `sink` takes each page and returns false to stop early. Returns the page
// count. PDF and DOCX (and PPTX) only; anything else is `unsupported_format`.
using page_sink = bool (*)(void* user, raster&& page);
[[nodiscard]] result<std::uint32_t> decode_pages(std::span<const std::uint8_t> bytes,
                                                 std::span<const std::uint32_t> pages,
                                                 std::uint32_t long_edge, const job_context* ctx,
                                                 void* user, page_sink sink);
[[nodiscard]] result<std::uint32_t> decode_pdf_pages(std::span<const std::uint8_t> bytes,
                                                     std::span<const std::uint32_t> pages,
                                                     std::uint32_t long_edge,
                                                     const job_context* ctx, void* user,
                                                     page_sink sink);
[[nodiscard]] result<std::uint32_t> decode_docx_pages(std::span<const std::uint8_t> bytes,
                                                      std::span<const std::uint32_t> pages,
                                                      std::uint32_t long_edge,
                                                      const job_context* ctx, void* user,
                                                      page_sink sink);
[[nodiscard]] result<std::uint32_t> decode_pptx_pages(std::span<const std::uint8_t> bytes,
                                                      std::span<const std::uint32_t> pages,
                                                      std::uint32_t long_edge,
                                                      const job_context* ctx, void* user,
                                                      page_sink sink);

// How many LibRaw threads the image on screen may use. Leaves processors for
// the present loop; prefetch passes 1 instead. Output pixels do not depend on it.
[[nodiscard]] unsigned raw_foreground_threads() noexcept;
// Upper bound a benchmark may request. One decode never exceeds this, so a
// RAW job cannot occupy every logical processor the present thread needs.
[[nodiscard]] unsigned raw_thread_ceiling() noexcept;

[[nodiscard]] result<raster> decode_raw(std::span<const std::uint8_t> bytes,
                                        const job_context* ctx = nullptr,
                                        unsigned thread_limit = 4);

// PR 11: the same develop as decode_raw, at 16 bits with a linear curve — the
// adjust pane's working data and the export bake's source (docs/design/07: the
// pane waits for this, never for the embedded preview). Same size and
// orientation as decode_raw.
[[nodiscard]] result<raster16> decode_raw_linear(std::span<const std::uint8_t> bytes,
                                                 const job_context* ctx = nullptr);

// Enhance's HDR merge (docs/design/29 "Merge"): the same develop at 16 bits,
// linear, but with NO auto-brightening (a fixed white point from the camera's
// white level) and AHD demosaic, so each frame of a bracket stays
// proportional to the light it caught: a -2 EV frame is a quarter of the
// 0 EV one, and its highlights are not pushed to clipping. Same size and
// orientation as decode_raw.
[[nodiscard]] result<raster16> decode_raw_scene_linear(std::span<const std::uint8_t> bytes,
                                                       const job_context* ctx = nullptr);

// Embedded JPEG/preview inside a RAW, if any. `unsupported_format` when the
// file is not RAW or has no usable preview. First pixel for CR2/NEF/ARW
// (docs/design/04). Does not write the original bytes.
[[nodiscard]] result<raster> decode_raw_preview(std::span<const std::uint8_t> bytes,
                                                const job_context* ctx = nullptr);

// True when LibRaw (or a non-TIFF RAW magic) says this buffer is a camera RAW.
// TIFF-container RAWs probe as `tiff`; decode() uses this to reclassify.
[[nodiscard]] bool looks_like_raw(std::span<const std::uint8_t> bytes) noexcept;

// OS codec (WIC on Windows) tried first (D3). `unsupported_format` means fall
// through to the bundled decoder. Implementation is codec/os_decode_win.cpp.
[[nodiscard]] result<raster> try_os_decode(std::span<const std::uint8_t> bytes,
                                           const job_context* ctx = nullptr);

// Frame-at-a-time animation (docs/design/04). The bytes are shared, not copied, and
// kept alive by the source. `unsupported_format` when the file is known to be
// a still (a one-frame WebP, a PNG without acTL); a one-frame GIF can only be
// told apart by asking for a second frame.
[[nodiscard]] result<std::unique_ptr<animation_source>> open_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);
[[nodiscard]] result<std::unique_ptr<animation_source>> open_gif_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);
[[nodiscard]] result<std::unique_ptr<animation_source>> open_webp_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);
[[nodiscard]] result<std::unique_ptr<animation_source>> open_apng_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);
[[nodiscard]] result<std::unique_ptr<animation_source>> open_heic_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);
[[nodiscard]] result<std::unique_ptr<animation_source>> open_avif_animation(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes);

// Tests and tools only: every frame of one play, within `max_bytes` of RGBA.
// `unsupported_format` for a still or an animation over the budget. Playback
// never calls this — it would be the full decode before the first frame.
[[nodiscard]] result<animation_frames> decode_animation(
    std::span<const std::uint8_t> bytes, const job_context* ctx = nullptr,
    std::size_t max_bytes = kAnimationByteBudget);

// RGBA8 in, JPEG bytes out. `quality` is 1–100. Used for the filmstrip cache
// (docs/design/04 spec jpg512.4); alpha is dropped, so thumbnails
// composite first (image::composite_thumb_matte). Not an export path.
[[nodiscard]] result<std::vector<std::uint8_t>> encode_jpeg_rgba(
    std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height, int quality);

}  // namespace mv::codec
