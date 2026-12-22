// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 S6 (docs/plans/sensitive-shell-previews.md, option A): what the
// Explorer and Quick Look thumbnail handlers check to blur a flagged picture.
//
// Neither handler can ask the AI pack, so while Settings -> Local search ->
// Sensitive content is on, the app writes `sensitive.keys` for them: salted
// keys and nothing else (no names, no paths, no scores). The salt is 32
// random bytes per install, in `sensitive.salt` beside it. Without the salt a
// key says nothing; with it, a key confirms only a file the reader already
// has. With the setting off the keys file is deleted.
//
// A key is BLAKE3-256 (io/content_hash.h) over the salt and one of:
//   * content: the size, the first 64 KiB and the last 64 KiB. Windows, where
//     the handler has only a stream. A file rewritten in place gets a new key.
//   * file: the volume, the file's number, its mtime (ns) and its size. The
//     Mac, where the extension has the path.
//
// A handler that finds no file, a damaged one, or one made with another salt
// thumbnails as before. Nothing here logs (rule 6).
//
// Portable (D9): the file port and the content hash only.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"
#include "io/file_port.h"

namespace mv::io::sensitive_keys {

inline constexpr char kKeysName[] = "sensitive.keys";
inline constexpr char kSaltName[] = "sensitive.salt";
inline constexpr std::size_t kEdgeBytes = 64u * 1024u;  // read from each end for a content key
// More than any library's flagged pictures; a file claiming more is damaged.
inline constexpr std::uint32_t kMaxKeys = 4u * 1024u * 1024u;

using salt = std::array<std::uint8_t, 32>;
using key = std::array<std::uint8_t, 32>;

enum class kind : std::uint8_t { content = 1, file = 2 };

// The kind this platform's handler can compute (Explorer: content; Quick Look: file).
#if defined(_WIN32)
inline constexpr kind kNative = kind::content;
#else
inline constexpr kind kNative = kind::file;
#endif

// `head` is the file's first min(kEdgeBytes, size) bytes, `tail` its last
// min(kEdgeBytes, size) (the same bytes again for a small file).
[[nodiscard]] key content_key(const salt& s, std::uint64_t size, std::span<const std::uint8_t> head,
                              std::span<const std::uint8_t> tail);
[[nodiscard]] key file_key(const salt& s, const file_id& id, std::int64_t mtime_ns, std::uint64_t size);

// The key of the file at `path`: content reads both ends; file stats it (a
// link is not followed). status::not_found / io when it cannot.
[[nodiscard]] result<key> key_of_file(const salt& s, std::string_view path, kind k);

// The salt in `dir`; status::not_found when there is none.
[[nodiscard]] result<salt> load_salt(std::string_view dir);
// The salt in `dir`, made (32 random bytes) when there is none. Makes `dir`.
[[nodiscard]] result<salt> load_or_make_salt(std::string_view dir);

// Replaces the keys file in `dir` in one step (sorted, duplicates dropped).
[[nodiscard]] expected write_keys(std::string_view dir, const salt& s, kind k, std::vector<key> keys);
// Deletes the keys file in `dir` (none there is fine). The salt stays.
[[nodiscard]] expected remove_keys(std::string_view dir);

// What a handler reads.
class key_set {
 public:
  // status::not_found: no keys file (the setting is off) or no salt;
  // status::corrupt: damaged, or made with a salt that is not the one beside it.
  [[nodiscard]] static result<key_set> load(std::string_view dir);

  [[nodiscard]] kind which() const noexcept { return kind_; }
  [[nodiscard]] const salt& salt_bytes() const noexcept { return salt_; }
  [[nodiscard]] bool empty() const noexcept { return keys_.empty(); }
  [[nodiscard]] bool contains(const key& k) const noexcept;

 private:
  kind kind_ = kNative;
  salt salt_{};
  std::vector<key> keys_;  // sorted
};

}  // namespace mv::io::sensitive_keys
