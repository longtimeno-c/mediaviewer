// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging for both chromes (docs/design/06 "Geotagging from a
// GPX track"). One process-wide session, JSON in and JSON out, so the Windows
// chrome (mv_geotag_*, mediaviewer.h) and the Mac chrome (mv_chrome_geotag_*,
// main_mac.mm) drive the same code:
//
//   preview      read the track and every file's capture time, match, ask the
//                Places add-on for a label per matched point; nothing is written
//   offset_from  "Set from this photo": the camera clock offset that puts one
//                file where the person says it was taken
//   write        the preview's plan, through the checked writer, one step
//   undo         takes the last write back (byte for byte where it was the
//                file's first write this session; else its old position)
//
// Every call blocks and reads or writes files: call it on a worker, never the
// UI thread (rule 1). Calls are serialised; `cancel` and `progress` may be
// called from any thread while one runs. Facts and the track are cached by
// (path, size, mtime), so a preview after changing the offset or the zone
// re-reads nothing. Nothing here logs a path (rule 6).
//
// Request (preview and write; JSON object):
//   gpx        the .gpx path (UTF-8)
//   files      the photos and clips, UTF-8 paths
//   offset_s   camera clock offset in seconds (true time = camera + offset); 0
//   offset     the same as typed ("+1:02:03", "-45s", "2h"; gpx::parse_offset),
//              which wins over offset_s when it is not blank
//   zone_min   minutes east of UTC for stamps that state no zone; absent or
//              null: this computer's zone at the track's start
//   max_gap_s  the furthest a file may be from a fix; 300
//   overwrite  replace positions files already have; false
// offset_from adds `file` (one path) and `point` (typed coordinates, read as
// the Location editor reads them; empty: the file's own position).
// The answers are documented in docs/design/06; each has "error" ("" = none).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/result.h"

namespace mv::abi::geotag {

[[nodiscard]] std::string preview(std::string_view request_json);
[[nodiscard]] std::string offset_from(std::string_view request_json);
[[nodiscard]] std::string write(std::string_view request_json);
[[nodiscard]] std::string undo();
// The last write can be taken back (until the next write, or the process ends). Any thread.
[[nodiscard]] bool can_undo();

// Stops a preview's reading or a write between files. Any thread.
void cancel();
// Files handled so far by the running call, of how many. Any thread.
void progress(std::uint32_t& done, std::uint32_t& total);

// The labels of points, in order ("" = none), or an error when no add-on
// answers `place:`. Default: the Places add-on through the slot registry.
using labels_fn = std::function<result<std::vector<std::string>>(const std::vector<std::pair<double, double>>&)>;
void set_labels_for_tests(labels_fn fn);  // empty restores the default
void reset_for_tests();                   // drop every cache and the undo step

}  // namespace mv::abi::geotag
