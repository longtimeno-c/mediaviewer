// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging, the worker half (geotag.h).
#include "meta/geotag.h"

#include <algorithm>
#include <utility>

#include "io/file_port.h"
#include "meta/write.h"

namespace mv::meta::geotag {
namespace {

const property* row(const metadata& m, std::string_view raw_tag) {
  for (const property& p : m.properties) {
    if (p.raw_tag == raw_tag) return &p;
  }
  return nullptr;
}

const property* named(const metadata& m, std::string_view group, std::string_view name) {
  for (const property& p : m.properties) {
    if (p.group == group && p.name == name) return &p;
  }
  return nullptr;
}

std::optional<int> zone_of_row(const property* p) {
  if (!p) return std::nullopt;
  if (auto z = gpx::zone_of(p->raw)) return z;
  return gpx::zone_of(p->value);
}

}  // namespace

std::optional<int> stated_zone(const metadata& m) {
  if (m.is_clip) {
    // The container date the stamp came from, in read_clip's order (clip.cpp): the zone
    // must be the one on the tag the wall clock was read from.
    for (const char* key : {"com.apple.quicktime.creationdate", "creation_time", "date"}) {
      const property* p = named(m, "Container", key);
      if (!p) continue;
      const std::string& v = p->raw.empty() ? p->value : p->raw;
      if (!parse_date_key(v)) continue;
      return gpx::zone_of(v);
    }
    return std::nullopt;
  }
  for (const char* key : {"Exif.Photo.OffsetTimeOriginal", "Exif.Photo.OffsetTimeDigitized", "Exif.Photo.OffsetTime"}) {
    if (auto z = zone_of_row(row(m, key))) return z;
  }
  for (const char* key : {"Xmp.exif.DateTimeOriginal", "Xmp.photoshop.DateCreated", "Xmp.xmp.CreateDate"}) {
    if (auto z = zone_of_row(row(m, key))) return z;
  }
  return std::nullopt;
}

file_mark mark_of(std::string_view utf8_path) {
  file_mark m;
  if (const auto st = io::stat_path(utf8_path); st && !st->is_directory) {
    m.size = st->size;
    m.mtime_unix = st->mtime_unix;
    m.mtime_ns = st->mtime_ns;
  }
  if (const auto st = io::stat_path(sidecar_path_for(utf8_path)); st && !st->is_directory) {
    m.side_size = st->size;
    m.side_mtime_ns = st->mtime_ns;
  }
  return m;
}

gpx::file_facts read_facts(std::string_view utf8_path) {
  gpx::file_facts f;
  f.path = std::string(utf8_path);
  auto r = read(utf8_path);
  if (!r) {
    f.readable = false;
    return f;
  }
  const metadata& m = *r;
  f.is_clip = m.is_clip;
  if (m.s.date_taken_key != 0) f.wall_key = m.s.date_taken_key;
  f.file_zone = stated_zone(m);
  f.where = m.s.where;
  return f;
}

write_report write_plan(const std::vector<gpx::file_facts>& files, const std::vector<gpx::planned>& p,
                        std::string_view snapshot_dir, const std::atomic<bool>* cancelled) {
  write_report out;
  const std::size_t n = std::min(files.size(), p.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (cancelled && *cancelled) break;
    if (!gpx::writes(p[i].v)) continue;
    const std::string& path = files[i].path;
    undo_step step;
    step.path = path;
    step.by_revert = !snapshotted_this_session(path, snapshot_dir);
    step.previous = files[i].where;
    write_fields f;
    f.location = change<geo_point>::to(p[i].m.at);
    step.before = mark_of(path);
    auto r = write(path, f, snapshot_dir);
    if (!r) {
      out.failed.push_back({path, r.error()});
      continue;
    }
    step.after = mark_of(path);
    out.written.push_back(std::move(step));
  }
  return out;
}

undo_report undo(const std::vector<undo_step>& steps, std::string_view snapshot_dir) {
  undo_report out;
  for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
    const undo_step& s = *it;
    bool ok = false;
    status why = status::io;
    const file_mark before = mark_of(s.path);
    if (s.by_revert && before == s.after) {
      auto r = revert(s.path, snapshot_dir);
      ok = static_cast<bool>(r);
      if (!ok) why = r.error();
    } else {
      write_fields f;
      f.location = s.previous ? change<geo_point>::to(*s.previous) : change<geo_point>::remove();
      auto r = write(s.path, f, snapshot_dir);
      ok = static_cast<bool>(r);
      if (!ok) why = r.error();
    }
    if (ok) {
      ++out.undone;
    } else {
      out.failed.push_back({s.path, why});
    }
    out.files.push_back({s.path, before, mark_of(s.path)});
  }
  return out;
}

}  // namespace mv::meta::geotag
