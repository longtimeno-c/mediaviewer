// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 15 (docs/design/09 "Windows integration", docs/design/10 PR 15): the portable half of
// the Explorer thumbnail handler. Bytes in, BGRA pixels out, with the limits
// docs/design/09 asks of anything a shell process runs: a hard cap on what it reads,
// a deadline after which it answers "no thumbnail", and nothing shared with
// the app (no cache, no decoder instance, no state between requests).
//
// shellext/ is a host, like shell/: Explorer's. It sits beside shell/ at the
// top of the graph and reaches the core only through image/ and codec/, and
// for a clip's poster (thumb_poster.h, issue #610) through player/poster.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "core/job_system.h"
#include "core/result.h"

namespace mv::shellext {

// A request for a file larger than this is refused unread: a 1 GB "photo" in
// a camera dump is a damaged file, and a surrogate that runs out of memory
// takes every other thumbnail in flight with it. Quick Look uses the same cap.
inline constexpr std::uint64_t kMaxSourceBytes = 512ull * 1024u * 1024u;
// Explorer asks for up to 256 px (Extra large icons) at 100 %, 2.5x that at
// 250 %. Anything larger is clamped, never refused.
inline constexpr std::uint32_t kMaxThumbEdge = 1024;
// After this the handler answers "no thumbnail" and cancels the decode.
inline constexpr std::chrono::milliseconds kDeadline{4000};
// Decode threads allowed at once, abandoned ones included. A decoder that
// ignores cancellation keeps its thread and its copy of the bytes; past this
// many, a new request waits for a slot within its deadline, and is refused
// unstarted (status::busy) if none frees, rather than piling up another 512 MB
// in a surrogate other handlers share. Explorer asks for several at once, and
// keeps a refusal, so refusing on the spot left tiles iconless for good.
// Stills and clip posters (thumb_poster.h) take slots from this one cap.
inline constexpr std::uint32_t kMaxInFlight = 4;

// How much of a file's head classify() needs. A host reads this much first,
// then either the whole still or, for a clip, nothing more up front.
inline constexpr std::size_t kProbeBytes = 4096;

// Which path a file takes: a still (the D5 still set, by magic bytes; read
// whole under kMaxSourceBytes) or a clip (anything else; posterised through a
// seekable reader, thumb_poster.h). By content, never by extension or ProgId.
enum class source_kind : std::uint8_t { still, clip };
[[nodiscard]] source_kind classify(std::span<const std::uint8_t> head) noexcept;

// Top-down BGRA, what a 32-bpp DIB section holds. Premultiplied when
// `has_alpha` (WTSAT_ARGB); opaque otherwise (WTSAT_RGB).
struct bgra_thumb {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool has_alpha = false;
  std::vector<std::uint8_t> bgra;
};

// The long edge is at most `cx` (clamped to [16, kMaxThumbEdge]); never
// enlarged. Same pixel path as the app's own thumbnails (make_thumb_rgba).
[[nodiscard]] result<bgra_thumb> render_thumbnail(std::span<const std::uint8_t> bytes,
                                                  std::uint32_t cx,
                                                  const job_context* ctx = nullptr);

// render_thumbnail on its own thread, waited for at most `deadline` all told
// (a wait for a slot included). Late: status::cancelled, and the decode is
// told to stop; the thread owns its copy of the bytes and ends on its own. No
// slot of the kMaxInFlight cap free within the deadline: status::busy, and no
// thread was started. Any exception (out of memory in a
// decoder) is status::out_of_memory / internal, never a throw into COM.
[[nodiscard]] result<bgra_thumb> render_thumbnail_by(std::vector<std::uint8_t> bytes,
                                                     std::uint32_t cx,
                                                     std::chrono::milliseconds deadline = kDeadline);

// #833 S6 (docs/plans/sensitive-shell-previews.md): a thumbnail of a picture the
// app's keys flag (io/sensitive_keys.h), blurred in place with the app's own
// blur (image/sensitive_blur.h), so Explorer and Finder show what the app's
// tiles show. Premultiplied or not, each channel is blurred alike.
void blur_sensitive(bgra_thumb& t) noexcept;

// Decode threads still running, including those whose caller gave up. The
// Explorer DLL reports "cannot unload" while this is non-zero: an abandoned
// thread is still executing the DLL's code.
[[nodiscard]] std::uint32_t decodes_in_flight() noexcept;

}  // namespace mv::shellext
