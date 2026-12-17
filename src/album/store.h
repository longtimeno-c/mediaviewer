// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Albums on disk (docs/plans/albums.md §2): one file per space (this computer's albums, or a paired
// server's cache), written whole through an atomic replace after every edit, and the fingerprint
// that lets an album find a file again after a rename or a move. Worker threads only: these read
// and write files. Portable (D9).
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "album/album.h"
#include "core/result.h"

namespace mv::album {

// BLAKE3 over the size (8 bytes, little-endian), the first 64 KiB and the last 64 KiB: 64 hex,
// "" when the file cannot be read. Reads at most 128 KiB, never the whole file.
inline constexpr std::size_t kPrintSpan = 64 * 1024;
[[nodiscard]] std::string fingerprint_file(const std::string& utf8_path);
// The same over bytes already in memory (tests, and a caller that has the head and tail).
[[nodiscard]] std::string fingerprint_bytes(std::uint64_t size, std::span<const std::uint8_t> head,
                                            std::span<const std::uint8_t> tail);

// 2N lowercase hex digits from the OS's random source.
[[nodiscard]] std::string random_hex(std::size_t digits);

// One space's file: {"format":1,"device":"<16 hex>","sent":[ms,n,dev],"albums":[...]}. `device`
// names this install in stamps (made on first save); `sent` is the newest stamp a server has taken
// (a server cache only), so only what changed after it is pushed.
class store {
 public:
  explicit store(std::string file_utf8);

  // Reads the file. A missing file is an empty space (ok). An unreadable or other-format one is
  // status::corrupt and is never overwritten: the space stays read-only until it is moved aside.
  [[nodiscard]] expected load();
  [[nodiscard]] bool read_only() const;

  // Runs `fn` with an editor over the state under the lock, then saves when it returned true.
  // status::permission_denied when read-only; status::io when the save failed (the edit is then
  // undone in memory, so memory and disk agree).
  [[nodiscard]] expected edit(std::int64_t now_ms, const std::function<bool(editor&)>& fn);
  // Merges another copy in (a server's answer) and saves when it changed anything.
  [[nodiscard]] result<merge_report> merge_in(const state& other);
  // Runs `fn` over the state under the lock (reading only).
  void read(const std::function<void(const state&)>& fn) const;
  // Runs `fn` over the state and saves when it returns true, with no stamp (fill_ref, repoint,
  // compact: facts, not edits).
  [[nodiscard]] expected touch(const std::function<bool(state&)>& fn);

  [[nodiscard]] stamp sent() const;
  [[nodiscard]] expected set_sent(const stamp& s);
  // Bumped on every change in memory, so a chrome can refresh only when it must.
  [[nodiscard]] std::uint64_t generation() const;
  [[nodiscard]] const std::string& file() const noexcept { return file_; }

 private:
  [[nodiscard]] expected save_locked();
  std::string file_;
  mutable std::mutex m_;
  state s_;
  clock clock_{""};
  stamp sent_;
  std::uint64_t gen_ = 0;
  bool read_only_ = false;
};

}  // namespace mv::album
