// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604: taking metadata out of a copy of a file, byte by byte (docs/design/06
// "What this file reveals").
//
// Nothing moves. Every change is made where the bytes already are: an IFD entry
// is taken out of its directory (the entries after it move up one slot inside
// the same directory, as codec::exif_strip_gps does) and its value is zeroed;
// a C2PA store, an EXIF thumbnail or a clip's location box is overwritten with
// zeros (a box becomes `free`); an XMP packet is rewritten to exactly the
// length it had. Offsets elsewhere in the file (a RAW's strips, a HEIF's
// `iloc`, a clip's `stco`, an MPF table, a maker note's absolute pointers) stay
// right without being touched, so the pixels and every tag not named are the
// same bytes as before. The one exception is PNG, which has no offsets: there a
// dropped text or `caBX` chunk is left out of the output.
//
// Portable and pure (D9): bytes in, bytes out, no Exiv2. XMP is the caller's,
// through `plan::xmp` (meta/privacy.cpp rewrites the packet with Exiv2). Every
// walk is bounds-checked and capped, and `tools/fuzz/fuzz_meta_strip.cpp`
// fuzzes all of it. Never throws.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "meta/parse.h"

namespace mv::meta::strip {

// What to take out. Empty lists and false flags leave that part alone.
struct plan {
  bool gps = false;                    // the EXIF GPS IFD; a CR3's CMT4 GPS block
  std::vector<std::uint16_t> tags;     // entries taken out of IFD0 and the Exif IFD
  bool maker_note = false;             // the Exif IFD's MakerNote, whole (never on a RAW)
  bool thumbnail = false;              // IFD1 and the thumbnail it points at (EXIF blocks only)
  bool c2pa = false;                   // JPEG APP11 JUMBF, PNG caBX, BMFF c2pa / C2PA uuid
  std::vector<std::string> png_text;   // PNG tEXt / zTXt / iTXt keywords whose chunks are left out
  std::vector<std::uint16_t> iptc;     // IPTC datasets (record << 8 | dataset) blanked to spaces
  bool clip_location = false;          // ©xyz, com.apple.quicktime.location.* items
  bool clip_people = false;            // ©aut / ©ART, com.apple.quicktime.author / artist / copyright
  // Rewrites an XMP packet in place to the same length. False when it cannot
  // (the change would not fit): the packet is then left as it was and counted
  // in report::xmp_failed. Null leaves every packet alone.
  using xmp_fn = bool (*)(void* ctx, std::span<std::uint8_t> packet);
  xmp_fn xmp = nullptr;
  void* xmp_ctx = nullptr;
};

// What was found and done, for the result line and the tests.
struct report {
  int exif_blocks = 0;     // EXIF blocks walked
  int entries_removed = 0; // IFD entries taken out (the GPS pointer and MakerNote count)
  int xmp_packets = 0;     // packets handed to plan::xmp
  int xmp_failed = 0;      // ... that it could not rewrite
  int c2pa_stores = 0;     // stores zeroed or left out
  int text_chunks = 0;     // PNG text chunks left out
  int iptc_values = 0;     // IPTC values blanked
  int clip_items = 0;      // clip boxes made `free`
  int secondary_images = 0;// MPF images and motion-photo trailers walked
  bool damaged = false;    // a structure too damaged to walk: the caller refuses the copy
};

// One change to a file, by offset. `zeros` > 0 writes that many zero bytes
// after `bytes`. Patches never overlap and never change the file's size.
struct patch {
  std::uint64_t offset = 0;
  std::vector<std::uint8_t> bytes;
  std::uint64_t zeros = 0;
};

// An EXIF block (a TIFF header and what follows): what `p` names out of IFD0,
// the Exif IFD and IFD1. `whole_file` is a TIFF or a TIFF-based RAW read as a
// whole: there IFD1 is not a thumbnail (a CR2's IFD1 leads to the raw data), so
// the thumbnail and the maker note are never touched. In place, same size.
// Also hands IFD0's XMP (tag 700) to plan::xmp.
void strip_tiff(std::span<std::uint8_t> tiff, const plan& p, bool whole_file, report& r) noexcept;

// A whole JPEG: its EXIF, XMP, IPTC (Photoshop APP13), APP11 C2PA, and the same
// for every image an MPF table lists and a motion photo's MP4 trailer. In place.
void strip_jpeg(std::span<std::uint8_t> jpeg, const plan& p, report& r) noexcept;

// A whole PNG. Chunks named by the plan are left out (`out` is shorter); eXIf
// and the XMP iTXt are rewritten in place with a new CRC. False on a file that
// is not a PNG or is damaged before IEND.
bool strip_png(std::span<const std::uint8_t> png, const plan& p, std::vector<std::uint8_t>& out,
               report& r) noexcept;

// An ISO-BMFF file (HEIC / AVIF, MP4 / MOV, CR3), walked through `file`
// without reading it whole (a clip can be many gigabytes): HEIF Exif and XMP
// items, a CR3's CMT boxes, a clip's udta / meta location and author items,
// XMP uuid / XMP_ boxes, and top-level C2PA boxes. The changes come back as
// patches for the caller to apply to its copy.
void plan_bmff(parse::byte_source& file, const plan& p, std::vector<patch>& out, report& r) noexcept;

// Applies patches to a buffer (the tests, and JPEG trailers). False when one
// falls outside it.
bool apply_patches(std::span<std::uint8_t> buf, std::span<const patch> patches) noexcept;

// CRC-32 as PNG chunks use it.
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> b) noexcept;

}  // namespace mv::meta::strip
