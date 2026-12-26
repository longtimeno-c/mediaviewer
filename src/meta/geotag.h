// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging, the worker half (docs/design/06 "Geotagging from a
// GPX track"). What one file says about when it was taken and where it already
// is; the write of a plan through the checked writer (write.h
// write_fields::location: a plain JPEG in place, anything else in its XMP
// sidecar); and the one-step undo of that write.
//
// Capture time is read with the existing accessor (meta::read's
// summary::date_taken_key, the stamp's wall clock read as if UTC), never
// re-derived here; the zone the file states beside it is read from the same
// record's rows. Worker threads only (rule 1). Nothing here logs a path (rule 6).
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/status.h"
#include "meta/gpx.h"
#include "meta/meta.h"

namespace mv::meta::geotag {

// The facts gpx::plan needs, from one meta::read. `readable` is false when the
// file cannot be read at all.
[[nodiscard]] gpx::file_facts read_facts(std::string_view utf8_path);

// The zone a record states for its capture stamp, minutes east of UTC: EXIF
// OffsetTimeOriginal, else OffsetTimeDigitized, else OffsetTime; else a zone
// written on an XMP date (exif:DateTimeOriginal, photoshop:DateCreated,
// xmp:CreateDate); for a clip, the zone on the container date the stamp came
// from ("...Z" is UTC). nullopt when none says. Pure, for tests.
[[nodiscard]] std::optional<int> stated_zone(const metadata& m);

// A file and the sidecar its metadata may be in, as they were at one moment. Equal: neither was
// written since. `size` and `mtime_unix` are 0 for a file that cannot be read.
struct file_mark {
  std::uint64_t size = 0;
  std::int64_t mtime_unix = 0;
  std::int64_t mtime_ns = 0;
  std::uint64_t side_size = 0;  // the sidecar's; 0 without one
  std::int64_t side_mtime_ns = 0;
  friend bool operator==(const file_mark&, const file_mark&) = default;
};
[[nodiscard]] file_mark mark_of(std::string_view utf8_path);

// A file a write or an undo touched, before and after, for a host that files things by stamp.
struct moved {
  std::string path;
  file_mark before, after;
};

// How one file's write can be taken back.
struct undo_step {
  std::string path;
  // True: this write was the file's first this session, so its snapshot holds
  // the file as it was just before; `revert` puts it back byte for byte.
  bool by_revert = false;
  // Else the position it had (nullopt: none), written back -- or removed.
  // Also the way back when something else was written since (a rating, a caption): reverting
  // would take that away with the position.
  std::optional<geo_point> previous;
  file_mark before, after;  // around this write
};

struct failure {
  std::string path;
  status why = status::io;
};

struct write_report {
  std::vector<undo_step> written;  // in plan order
  std::vector<failure> failed;
};

// Writes `p[i].m.at` to `files[i]` for every planned file whose verdict writes
// (matched, or replace when overwrite was asked for). `snapshot_dir` is the
// host's revert store (io::metadata_snapshot_dir()); a file whose snapshot
// cannot be taken is not written (write.h). `cancelled`, polled between files,
// stops the batch; what was written stays written and is in the report.
// Altitude is written when the track gave one.
[[nodiscard]] write_report write_plan(const std::vector<gpx::file_facts>& files, const std::vector<gpx::planned>& p,
                                      std::string_view snapshot_dir, const std::atomic<bool>* cancelled = nullptr);

struct undo_report {
  std::size_t undone = 0;
  std::vector<failure> failed;
  std::vector<moved> files;  // every step's file, undone or not
};

// Takes a write_plan back, last file first.
[[nodiscard]] undo_report undo(const std::vector<undo_step>& steps, std::string_view snapshot_dir);

}  // namespace mv::meta::geotag
