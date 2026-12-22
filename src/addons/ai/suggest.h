// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Suggested albums from the index (docs/plans/albums.md §8, issue #819 slice 3): events, a person
// or a group over time, a place visited again and again, and a month's highlights. Pure: the
// engine gathers one `photo` per indexed still or clip (dates, place, faces, scores read from
// the index's vectors) and this groups them. Nothing here reads a file, the network or a model;
// trips and On this day are the timeline's (docs/plans/timeline.md), not made here.
//
// Every suggestion's identity (kind, first, last, place, people) is chosen so it does not move
// when the library grows: a person's or a place's carries no dates, an event's is its day and
// its first hour, highlights' a calendar month. That identity is hashed by mv::album::
// suggestion_id, so a dismissed suggestion is never offered again (album.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mv::ai::suggest {

struct photo {
  std::string path;       // openable
  std::int64_t when = 0;  // capture time, unix seconds read as the camera's wall clock (UTC)
  bool video = false;
  std::optional<double> lat, lon;
  std::string place;               // Places' name ("" without Places or no fix)
  std::vector<std::string> people;  // named people on it (faces.db names; "" never)
  std::uint32_t faces = 0;          // faces found on it, named or not
  float sharp = 0.5f;               // 0..1, higher sharper (0.5: unknown)
  bool junk = false;                // a screenshot, a receipt or a document
  bool near_dup = false;            // a near-duplicate of a better shot kept (see mark_near_duplicates)
  int rating = 0;                   // 0..5
  // #833: in the pictures Local search blurs now (Sensitive content on). Never a suggestion's
  // cover while it has another item, and never a Highlight.
  bool sensitive = false;
};

struct options {
  std::int64_t now = 0;  // unix seconds, wall clock
  // §8 thresholds (named so the tests and the plan agree).
  std::size_t event_min = 25;
  std::int64_t event_gap_s = 90 * 60;      // a pause this long ends an event
  std::int64_t event_span_s = 6 * 3600;    // an event fits in this
  double event_near_share = 0.6;           // of its located photos within 1 km
  std::size_t person_min = 30;
  std::int64_t person_span_s = 90 * 86400;
  std::size_t group_min = 15;
  std::size_t place_min = 20;
  std::size_t place_visits = 4;
  std::int64_t place_visit_gap_s = 7 * 86400;
  double home_share = 0.4;                 // a place on this share of located days is home: none
  std::size_t highlights_min = 8;          // candidates needed
  std::size_t highlights_max = 24;
  std::size_t per_kind_max = 12;           // most offered of one kind
};

struct suggestion {
  std::string kind;  // album.h kind_name: event, person, place, highlights
  std::int32_t first = 0, last = 0;  // yyyymmdd, part of the identity (0: none)
  std::string place;                 // part of the identity
  std::vector<std::string> people;   // part of the identity
  std::string name;                  // shown; not part of the identity
  std::string reason;                // one short line: why it is offered
  std::vector<std::string> items;    // paths, in capture order
  std::size_t cover = 0;             // index into items
  std::int32_t shown_first = 0, shown_last = 0;  // the items' days (for the chrome)
};

// yyyymmdd of a wall-clock unix second.
[[nodiscard]] std::int32_t day_of(std::int64_t when);
// "3 May 2026", "3–7 May 2026", "30 Apr – 2 May 2026", "May 2026".
[[nodiscard]] std::string day_range_text(std::int32_t first, std::int32_t last);
[[nodiscard]] std::string month_text(std::int32_t day);

// A photo's cover score: §8, sharpness × (1 + 0.5 × faces, at most two counted), a rating lifting it.
[[nodiscard]] float cover_score(const photo& p);

// Marks the weaker of two shots within `window_s` whose vectors' cosine is at least `at` (§8:
// 0.95 within 10 s). `vec` gives a photo's unit vector, empty when it has none.
void mark_near_duplicates(std::vector<photo>& photos,
                          const std::vector<std::vector<float>>& vec, float at = 0.95f,
                          std::int64_t window_s = 10);

// Everything the library suggests now, by kind: events, then groups and people, places, and
// highlights. Deterministic for the same input.
[[nodiscard]] std::vector<suggestion> suggest_all(std::vector<photo> photos, const options& o);

// {"state":"ready","suggestions":[...]} in the shape mv_ai_api.album_suggestions_json documents.
[[nodiscard]] std::string to_json(const std::vector<suggestion>& s, bool ready);

// The timeline's trips and On this day (timeline::suggest, #814) as suggested albums: its ids'
// fields as they are (kind "trip" / "on-this-day", days, place cell), the items of those days in
// capture order, the cover the timeline chose. One with no items here is left out.
struct moment {
  std::string kind;                 // "trip", "on-this-day"
  std::int32_t first = 0, last = 0;
  std::string place;                // a trip's place cell ("38,-10"), else ""
  std::string name;                 // a trip's place name; "" names it by its dates
  std::int64_t cover = 0;           // an item id
};
struct moment_item {
  std::int64_t id = 0;
  std::int32_t day = 0;             // 0: no day
  std::int64_t wall = 0;
  std::string path;
};
[[nodiscard]] std::vector<suggestion> from_moments(const std::vector<moment>& moments,
                                                   const std::vector<moment_item>& items, std::int32_t today);

}  // namespace mv::ai::suggest
