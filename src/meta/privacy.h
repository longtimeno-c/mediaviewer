// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604 "What this file reveals" (docs/design/06): before a file is shared, the
// Metadata pane lists what it gives away -- where it was taken, the camera's
// and lens's serial numbers, the owner's and creator's names, folders on the
// computer that edited it, its edit history, an AI prompt, who signed its
// Content Credentials, a hidden thumbnail that shows a different picture, and
// identifiers in the camera's maker note -- each in plain words with the value.
//
// Two ways out, both through code that already guards the file:
//   * Remove (this file, in place): only for a file the PR 12 / PR 29 writer
//     edits in place (a plain JPEG) and tags it may remove, as one write_fields
//     through the same checked rewrite, snapshot and Revert as any tag edit.
//   * Save a copy without these: a new file beside the original, which is never
//     opened for writing (rule 5). The copy is the original's bytes with the
//     findings taken out where they sit (meta/strip.h: nothing moves, so pixels,
//     maker-note offsets, a HEIF's iloc and a clip's sample tables are
//     untouched), then read back: if any finding it set out to drop is still
//     there, the copy is deleted and the save fails.
//
// Shared by both hosts; portable (D9). Nothing here logs a path or a value
// (rule 6) or leaves the machine.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"
#include "meta/meta.h"
#include "meta/write.h"

namespace mv::meta {

// In the order the strip lists them (most identifying first). Values are
// stable: the hosts pass them back as numbers.
enum class privacy_kind : std::uint8_t {
  location = 0,     // GPS position (EXIF GPS, XMP exif:GPS*, a clip's ISO 6709 / ©xyz)
  route = 1,        // a clip's GPS track in its telemetry (GoPro, DJI)
  place_names = 2,  // city / region / country / sublocation written as words
  owner = 3,        // the camera owner's name
  creator = 4,      // artist / by-line / creator and their contact details
  copyright = 5,
  camera_serial = 6,
  lens_serial = 7,
  maker_note = 8,   // serials and owner names inside the camera's maker note
  file_paths = 9,   // folders on the editing computer, in XMP and other text
  edit_history = 10,// XMP edit history, derived-from and ingredient records
  ai_prompt = 11,   // a generator's prompt and settings (PNG parameters, ComfyUI, UserComment)
  c2pa_signer = 12, // who signed the Content Credentials
  thumbnail = 13,   // an embedded thumbnail that shows a different picture
};
inline constexpr int kPrivacyKinds = 14;

struct privacy_finding {
  privacy_kind kind = privacy_kind::location;
  std::string title;   // "Where it was taken"
  std::string value;   // what the file says, one line, at most ~120 bytes
  std::string source;  // where it is: "EXIF GPS", "XMP", "PNG text", "maker note" ...
  std::vector<std::string> keys;  // the raw_tags holding it (All tags' keys)
  bool removable = false;   // Remove on this file, in place (see above)
  bool copy_drops = false;  // Save a copy without these takes it out
};

// What a copy can be edited as, sniffed from the file's first bytes (never the
// extension). `tiff` covers TIFF and the TIFF-shaped RAWs (DNG, CR2, NEF, ARW,
// PEF, ORF, RW2): there IFD1 and the maker note are never touched. `none`: no
// copy (GIF, WebP, BMP, RAF, anything unknown).
enum class copy_container : std::uint8_t { none, jpeg, png, tiff, heif, cr3, clip };
[[nodiscard]] copy_container sniff_container(std::span<const std::uint8_t> head) noexcept;

// Pure: the findings in `m`, in kind order, at most one per kind; copy_drops
// says what a copy of a file of container `c` can take out. The thumbnail
// finding needs the file's bytes (thumbnail_finding).
[[nodiscard]] std::vector<privacy_finding> privacy_findings(const metadata& m, copy_container c);

// Worker only: sniffs the file, then privacy_findings and thumbnail_finding.
// What both hosts run once the pane's full read is in.
[[nodiscard]] std::vector<privacy_finding> privacy_scan(std::string_view utf8_path, const metadata& m) noexcept;

// The one write_fields that removes `which` (the findings' removable ones; the
// rest are skipped). Empty when none is removable.
[[nodiscard]] write_fields privacy_removal(const metadata& m, std::span<const privacy_finding> which);

// Worker only. A JPEG whose EXIF thumbnail shows a different picture from the
// image (another shape, as after a crop, or different content): the thumbnail
// and the image are decoded small and compared. nullopt when it matches, when
// there is none, and for every other format. Reads the file.
[[nodiscard]] std::optional<privacy_finding> thumbnail_finding(std::string_view utf8_path, const metadata& m) noexcept;

// Pure helpers, exposed for the tests.
// " (shareable)" before the extension: "IMG_1.jpg" -> "IMG_1 (shareable).jpg".
[[nodiscard]] std::string private_copy_name(std::string_view file_name);
// True for text that names a folder on a computer: "/Users/…", "C:\…",
// "\\server\…", "/home/…", "/Volumes/…", "file:///…".
[[nodiscard]] bool looks_like_path(std::string_view text) noexcept;
// The AUTOMATIC1111 parameters block's shape: "Steps: 20, Sampler: …".
[[nodiscard]] bool looks_like_generation_parameters(std::string_view text) noexcept;

struct private_copy {
  std::string path;                     // the new file
  std::vector<privacy_kind> dropped;    // taken out and checked gone
  bool sidecar = false;                 // a cleaned XMP sidecar was written beside it
};

// Worker only. Writes a copy of `utf8_path` beside it, named by
// private_copy_name (then " (2)" …, never over anything), without the
// findings in `which` that copy_drops. `m` is the original's full read.
// Errors: invalid_arg (nothing in `which` a copy can drop), unsupported_format
// (a container this cannot edit in place), io, corrupt (a structure too damaged
// to walk), internal (the copy still held something it set out to drop: it is
// deleted). The original is never written.
[[nodiscard]] result<private_copy> save_private_copy(std::string_view utf8_path, const metadata& m,
                                                     std::span<const privacy_finding> which);

// "Saved IMG_1 (shareable).jpg without the location and serial numbers" -- the
// command bar's notice. The file name only, never a folder.
[[nodiscard]] std::string describe_private_copy(const private_copy& c);

// The pane's table, one finding per line:
//   kind \t title \t value \t source \t flags
// flags: 'r' when removable, 'c' when a copy drops it. Tabs and newlines in
// values become spaces. Both hosts parse this (Mac bridge, Windows island).
[[nodiscard]] std::string privacy_table(std::span<const privacy_finding> findings);

}  // namespace mv::meta
