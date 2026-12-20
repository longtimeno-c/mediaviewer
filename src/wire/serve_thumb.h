// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The server's half of `thumb` (issue #835, serve_wire.h "thumb"): a bounded cache of small
// JPEGs and the workers that make them. The picture itself is made by the host's `maker`
// (the app's clip helper, out of process, as `convert` is: a decoder that crashes ends one
// helper run, never the service); here is only what to make, in what order, and where it is
// kept.
//
// The newest ask runs first (the tiles on a desktop's screen now), at most `workers` at once
// across every session; asking again for a key already waiting moves it to the front and
// shares its one making. The cache is a folder named by a hash of the source (its folder id,
// relative path, size, mtime, the edge and kFormat), so an edited file is made again and the
// names say nothing of the library; a file the maker could not read is remembered there as
// such, so it is not tried on every ask. Oldest-used files go past `max_bytes`. Nothing is
// ever written beside an original.
//
// Callbacks run on a worker thread (or the caller's, on a hit), never under a lock of this
// service's. Portable (D9).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "wire/serve_wire.h"

namespace mv::driftwire::serve::thumbs {

inline constexpr std::uint64_t kDefaultCacheBytes = 1ull << 30;
inline constexpr int kWorkers = 2;
// Asks waiting at once, at most: past it the oldest is answered `busy` (its tile left the
// screen long ago; the desktop asks again if it comes back).
inline constexpr std::size_t kMaxQueued = 512;
// Bumped when the made JPEG changes (size, quality, matte): old entries become misses.
inline constexpr int kFormat = 1;

struct source {
  std::string path;     // absolute, for the maker; checked beneath its folder by the caller
  std::string root_id;  // with rel, size and mtime: the cache key
  std::string rel;
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
};

// What a maker returns: a JPEG written to `out`, a file it cannot make one of, or a failure
// (a helper that crashed or hung: not remembered, tried again on the next ask).
enum class made : std::uint8_t { ok, not_a_picture, failed };
using maker = std::function<made(const std::string& src, std::uint32_t edge, const std::string& out)>;

enum class outcome : std::uint8_t { ok, not_a_picture, failed, busy, off };

struct stats {
  std::uint64_t made = 0, hits = 0, failed = 0, not_pictures = 0;
  std::uint64_t cached_bytes = 0;
};

class service {
 public:
  struct options {
    std::string cache_dir;  // made if missing (owner-only)
    std::uint64_t max_bytes = kDefaultCacheBytes;
    maker make;
    int workers = kWorkers;
  };
  // nullptr without a maker, or when the cache folder cannot be made.
  [[nodiscard]] static std::unique_ptr<service> start(options o);
  // Stops the workers after the jobs running now; every waiting callback gets outcome::off.
  ~service();
  service(const service&) = delete;
  service& operator=(const service&) = delete;

  // `file`: the JPEG, there at least until the cache next passes its bound.
  using done_cb = std::function<void(outcome, const std::string& file)>;
  // From the cache at once (on this thread), else queued. `edge` is clamped to
  // kMinThumbEdge .. kMaxThumbEdge.
  void thumb(const source& s, std::uint32_t edge, done_cb done);
  // Empties the cache; asks waiting are answered outcome::off.
  void purge();
  [[nodiscard]] stats now() const;

 private:
  service() = default;
  struct state;
  std::shared_ptr<state> st_;
};

// The cache file's name for a source at an edge: 32 lowercase hex digits.
[[nodiscard]] std::string cache_key(const source& s, std::uint32_t edge);

}  // namespace mv::driftwire::serve::thumbs
