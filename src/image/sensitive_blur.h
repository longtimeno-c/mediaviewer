// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 sensitive content: the blurred stand-in for a picture's thumbnail.
//
// Strong enough that nothing of the picture can be made out (shapes and
// colour only: the long edge goes down to kSensitiveBlurCells cells, then back
// up through three box passes), cheap enough for the job system at tile
// rate (~1 ms for a 512-px tile). One function for every place a blurred tile
// is made: the desktop folder tiles, the phone's packs and the Explorer /
// Quick Look handlers, so they all look the same.
//
// Portable (D9); pixels only, no I/O.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "core/result.h"
#include "image/thumb.h"

namespace mv::image {

inline constexpr std::uint32_t kSensitiveBlurCells = 10;

// Blurs `t` in place (any size; alpha kept). A 0-size image is left alone.
void blur_sensitive(thumb_pixels& t) noexcept;

// A thumbnail JPEG (the cache's own, jpg512.4) blurred and encoded again with
// the same spec. status::corrupt when `jpeg` does not decode.
[[nodiscard]] result<std::vector<std::uint8_t>> blur_thumb_jpeg(std::span<const std::uint8_t> jpeg);

// The blurred copy of a tile `thumb_file` already in `store` (the path the
// store gave for {path, mtime, size}, or a moment row's), looked up or made
// and stored under its own key. The one place both the Windows folder (abi)
// and the Mac folder model make them. Job thread only (reads a file).
[[nodiscard]] result<std::string> blurred_thumb_file(thumb_store& store, const std::string& path,
                                                     std::int64_t mtime_unix, std::uint64_t size,
                                                     std::int64_t moment_ms, const std::string& thumb_file);

}  // namespace mv::image
