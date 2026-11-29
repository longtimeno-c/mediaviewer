// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A generation file's compressed copy (docs/plans/mobile.md §5): `<name>.z` beside `<name>`, the
// whole file as one zlib stream, named in the manifest's row for it as "packed" with its own size
// and hash. A phone that knows it brings the copy and inflates it; one that does not brings the
// file itself, as before. catalog.db, the largest file and the one a new photo changes, comes
// down to about 40 %. Portable (D9), zlib only. Worker threads: whole files are read and written.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "core/result.h"

namespace mv::ai::catalog {

inline constexpr const char* kPackedSuffix = ".z";
// Smaller files are sent as they are: the copy would save less than a round trip costs.
inline constexpr std::uint64_t kPackedMinBytes = 64 * 1024;

// Writes `to` (UTF-8), the zlib stream of `from`, when it is at most nine tenths of `from`.
// false: not worth it, and nothing is left at `to`. status::io: a file could not be read or written.
[[nodiscard]] result<bool> pack_file(const std::string& from, const std::string& to);

// Inflates `from` into `to` (UTF-8, created or replaced). `size` is what the manifest says the
// file is: a stream that gives more, less, or is not one stream is status::corrupt, and anything
// beyond `size` is never written. status::cancelled when `stop` is set; status::io for the disk.
// `to` is left as far as it got on any error: the caller removes it.
[[nodiscard]] expected unpack_file(const std::string& from, const std::string& to, std::uint64_t size,
                                   const std::atomic<bool>* stop = nullptr);

}  // namespace mv::ai::catalog
