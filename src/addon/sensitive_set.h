// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 sensitive content: which pictures the app blurs, for the core.
//
// The AI pack decides (its scores, the Sensitivity setting, a person's
// marks) and keeps the set in memory; the core never links the pack. So, as
// for the index's locations (index_locations.h), the host publishes the
// pack's mv.ai.1 each_sensitive / sensitive_generation rows here when the
// pack attaches and retracts them before it goes. The core asks
// is_sensitive(path) for a folder's tiles, covers, slideshow and the viewer
// gate; the answer is a copy refreshed only when the pack's generation moves.
//
// Revealing ("Show" on a tile or in the viewer) is for one item until the app
// quits (owner call 2026-12-14): kept here, process-wide, never written.
// "This isn't sensitive" is a mark the pack remembers, not a reveal.
//
// Nothing here reaches a log, a crash report or telemetry: no paths, no
// counts (docs/design/17 rule 6; #833 "nothing that shows over a shoulder").
//
// Portable (D9).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <mediaviewer/mediaviewer_ai.h>

namespace mv::addon {

struct sensitive_source {
  // Every path to blur, sorted; false from `visit` stops. Returns false when
  // the pack could not answer (the set stays as it was).
  std::function<bool(const std::function<bool(const char*)>& visit, std::uint64_t* generation)> each;
  std::function<std::uint64_t()> generation;
  explicit operator bool() const noexcept { return each && generation; }
};

// The pack's rows as a source; empty when the table predates them.
[[nodiscard]] sensitive_source ai_sensitive(const mv_ai_api* api);

// Replaces the source (none: nothing is blurred). Returns once no call is
// inside the old one, which takes no longer than one copy of the set.
void publish_sensitive(sensitive_source source);
void retract_sensitive() noexcept;

// [any-thread] Whether `path` (a folder item's primary, or an index key such
// as photos:...) is blurred now: in the set and not revealed this run.
[[nodiscard]] bool is_sensitive(std::string_view path);
// In the set, revealed or not (a revealed tile still skips covers and the
// slideshow's automatic advance).
[[nodiscard]] bool in_sensitive_set(std::string_view path);
// The setting is on (the pack is attached and says so): the app offers
// "Blur this one" and the like only then.
[[nodiscard]] bool sensitive_enabled();
// Moves when the set or a reveal changed: a folder's tiles re-read then.
[[nodiscard]] std::uint64_t sensitive_generation();

// #833 S6: the whole set for the thumbnail handlers' keys
// (addon/sensitive_keys_writer.h). none: no pack, or its set not read yet
// (leave the keys as they are); off: the setting is off (delete them); on:
// `out` is the set, revealed items included (Show is for this app only).
enum class sensitive_state : std::uint8_t { none, off, on };
[[nodiscard]] sensitive_state sensitive_snapshot(std::vector<std::string>& out);

// "Show": `path` shows until the app quits. "Hide again" undoes it.
void reveal_sensitive(std::string_view path, bool revealed = true);
[[nodiscard]] bool is_revealed(std::string_view path);

// For tests: drops the set, the reveals and the source.
void reset_sensitive_for_tests() noexcept;

}  // namespace mv::addon
