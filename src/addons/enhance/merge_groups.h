// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's merge tools (docs/design/29 "Merge"): which photos belong
// together, from what their EXIF says, so the Enhance tab's Merge card can
// offer "Merge these 5 as HDR" without the person marking anything.
//
//   HDR bracket   one camera and lens, the same focal length and framing,
//                 taken within seconds, exposures that differ (exposure bias,
//                 or shutter x aperture x ISO) while focus stays put; the
//                 camera's own "auto bracket" exposure mode is the strongest
//                 sign. A run of brackets splits where an exposure repeats.
//   Focus stack   the same, but the exposure stays and the focus distance
//                 steps one way.
//   Panorama      the same exposure and focus, taken within half a minute,
//                 and (checked on the pictures, not here) each next frame
//                 overlaps the last but is not the same view: `overlap`.
//
// Portable and pure (no I/O): the engine reads each neighbour's facts through
// the host's tag_values row and hands them here. Issue #602's similar-shot
// groups are another session's; this does not depend on them.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mv::enhance::merge {

enum class kind : std::uint8_t { hdr = 0, panorama = 1, focus = 2 };
[[nodiscard]] const char* kind_name(kind k) noexcept;   // "hdr" | "panorama" | "focus"
[[nodiscard]] std::optional<kind> kind_from(std::string_view s) noexcept;
// Whether this build merges `k` (none without OpenCV).
[[nodiscard]] bool built(kind k) noexcept;

// What one photo's tags say, as merge cares. Absent numbers are NaN / 0 / "".
struct shot {
  std::string path;
  std::int64_t taken_ms = 0;   // capture time with sub-seconds, local wall clock read as UTC; 0 unknown
  double exposure_s = 0;       // exposure time in seconds; 0 unknown
  double aperture = 0;         // f-number; 0 unknown
  double iso = 0;              // 0 unknown
  double bias_ev = 0;          // exposure compensation the camera applied
  bool has_bias = false;
  bool auto_bracket = false;   // EXIF ExposureMode 2
  bool manual = false;         // EXIF ExposureMode 1: every step was the person's
  double focal_mm = 0;         // 0 unknown
  double focus_m = 0;          // focus distance in metres; 0 unknown, +inf infinity
  std::string camera;          // model
  std::string lens;
  std::uint32_t width = 0, height = 0;  // as shown (upright); 0 unknown
  std::string burst;           // a camera's burst / sequence id when it writes one; "" none
};

// The scene exposure of a shot in stops, larger = more light let in
// (log2(t * ISO / N^2)); nullopt when shutter, aperture or ISO is unknown.
[[nodiscard]] std::optional<double> exposure_ev(const shot& s) noexcept;
// The stop a shot was set to relative to its siblings: the exposure value
// when known, else the bias (both in stops).
[[nodiscard]] std::optional<double> relative_ev(const shot& s) noexcept;

// Two shots could be frames of one merge: same camera, lens, focal length
// (2 %), framing (orientation and size).
[[nodiscard]] bool same_setup(const shot& a, const shot& b) noexcept;

struct group {
  kind k = kind::hdr;
  std::size_t first = 0;  // indexes into the shots, in capture order
  std::size_t count = 0;
  // How sure the tags are: the camera's own bracket mode or burst id (1),
  // exposures / focus that step as a bracket does (0.7), only the timing
  // and an overlap a caller measured (0.5).
  double confidence = 0;
};

// Limits (owner's "quality first" leaves these generous; a run is the
// person's to start).
inline constexpr std::size_t kMinFrames = 2;
inline constexpr std::size_t kMaxHdrFrames = 9;
inline constexpr std::size_t kMaxFocusFrames = 200;
inline constexpr std::size_t kMaxPanoFrames = 60;
// Gaps between neighbours: a bracket or an in-camera focus bracket is a
// burst; a hand-held panorama is a walk of the camera.
inline constexpr std::int64_t kBracketGapMs = 2500;
inline constexpr std::int64_t kFocusGapMs = 4000;
inline constexpr std::int64_t kPanoGapMs = 30000;
// An exposure step that makes a bracket, and what still counts as "the same".
inline constexpr double kBracketStepEv = 0.6;
inline constexpr double kSameEv = 0.34;

// Shots sorted by capture time (then path) — the order every group indexes.
void sort_by_time(std::vector<shot>& shots);

// The HDR brackets and focus stacks in `shots` (sorted by sort_by_time).
// Each shot is in at most one group; runs shorter than kMinFrames are not
// groups.
// Exposures that only drifted with the light (automatic exposure, one bias)
// are not a bracket.
[[nodiscard]] std::vector<group> exposure_and_focus_groups(std::span<const shot> shots);

// Panorama candidates: runs of shots with the same setup, exposure and focus
// within kPanoGapMs, not already in `taken` (exposure_and_focus_groups'
// output). The caller confirms each neighbour pair overlaps (overlap_ok)
// and splits the run where one does not.
[[nodiscard]] std::vector<group> panorama_runs(std::span<const shot> shots, std::span<const group> taken);

// What a measured pair says: the share of frame A covered by frame B after
// alignment, and the shift between them as a share of the frame's width /
// height. A panorama's neighbours overlap (15-90 %) and move; a burst of the
// same view (>= 90 % overlap, < 8 % shift) is not a panorama.
struct pair_overlap {
  double covered = 0;  // 0..1
  double shift = 0;    // 0..1+
  bool matched = false;
};
[[nodiscard]] bool overlap_ok(const pair_overlap& p) noexcept;

// Splits a panorama run where neighbour i, i+1 did not overlap
// (`ok[i]` false); pieces shorter than kMinFrames go.
[[nodiscard]] std::vector<group> split_run(const group& run, std::span<const bool> ok);

// The kind a set the person marked most likely is (they can still choose):
// exposures spread -> HDR; focus distances spread with exposure flat ->
// focus stack; otherwise a panorama.
[[nodiscard]] kind guess_kind(std::span<const shot> shots) noexcept;

// The group holding `index`, if any.
[[nodiscard]] std::optional<group> group_of(std::span<const group> groups, std::size_t index) noexcept;

// The Merge card's line about a set (shots in capture order): "A bracket of
// 5 photos over 4 stops", "8 photos focused from 0.3 m to 1.2 m", "6
// overlapping photos taken over 20 seconds"; marked sets say "5 marked
// photos" first.
[[nodiscard]] std::string describe(kind k, std::span<const shot> shots, bool marked);

// ---- reading tags ------------------------------------------------------------------
// The EXIF / maker-note / XMP keys the engine asks the host for (tag_values),
// and the shot they make. Values are Exiv2's raw forms ("1/250", "-2/1",
// "2026:05:01 14:03:22", "123").
[[nodiscard]] std::span<const char* const> wanted_keys() noexcept;
struct tag_pair {
  std::string key;
  std::string value;
};
[[nodiscard]] shot shot_from_tags(std::string path, std::span<const tag_pair> tags);
// "1/250" -> 0.004, "-2/3" -> -0.667, "28" -> 28, "4294967295/1" (Canon's
// "infinity") is +inf; nullopt for anything else.
[[nodiscard]] std::optional<double> rational(std::string_view raw) noexcept;
// "2026:05:01 14:03:22" + "345" -> ms since 1970 read as UTC.
[[nodiscard]] std::int64_t taken_ms_of(std::string_view stamp, std::string_view subsec) noexcept;

// Two paths that are one shot's RAW + JPEG pair ("IMG_1.CR3", "IMG_1.JPG"):
// merge keeps one of each pair, the RAW (quality first).
[[nodiscard]] bool is_raw_name(std::string_view path) noexcept;
[[nodiscard]] std::vector<std::string> one_per_shot(std::span<const std::string> paths);

}  // namespace mv::enhance::merge
