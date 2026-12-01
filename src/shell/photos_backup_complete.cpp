// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/photos_backup_complete.h"

#include <cstdint>
#include <cstdio>
#include <ctime>

#include "meta/meta.h"
#include "meta/write.h"

namespace mv::shell::backup {

namespace {

// "YYYY-MM-DD HH:MM:SS" in local time: an EXIF date has no zone, and a camera
// writes the time on its own clock, which is the one Photos shows.
std::string local_stamp(std::int64_t unix_seconds) {
  const std::time_t t = static_cast<std::time_t>(unix_seconds);
  std::tm tmv{};
#if defined(_WIN32)
  if (localtime_s(&tmv, &t) != 0) return {};
#else
  if (!localtime_r(&t, &tmv)) return {};
#endif
  char out[32] = {};
  if (std::strftime(out, sizeof(out), "%Y-%m-%d %H:%M:%S", &tmv) == 0) return {};
  return out;
}

}  // namespace

result<completed> complete_from_library(const std::string& path_utf8, const asset_file& file) {
  const bool has_place = file.has_location;
  const bool has_date = file.created_unix > 0;
  if (!has_place && !has_date) return completed{};
  // Only into the file itself, a plain JPEG changed in place: never a sidecar of our own beside
  // the copy (owner, 2026-12-01: "we shouldn't be writing our own .xmp"). A HEIC, a PNG or a
  // clip keeps the tags it came with, and its file time says when it was taken.
  const auto target = meta::write_target_for(path_utf8);
  if (!target || target.value() != meta::write_target::in_file) return completed{};
  auto read = meta::read(path_utf8);
  if (!read) return err(read.error());
  const meta::summary& s = read->s;

  meta::write_fields fields;
  if (has_place && !s.where) {
    meta::geo_point p;
    p.lat = file.lat;
    p.lon = file.lon;
    if (file.has_altitude) p.altitude = file.altitude;
    fields.location = meta::change<meta::geo_point>::to(p);
  }
  if (has_date && s.date_taken.empty()) {
    if (std::string stamp = local_stamp(file.created_unix); !stamp.empty()) {
      fields.date_taken = meta::change<std::string>::to(std::move(stamp));
    }
  }
  if (fields.empty()) return completed{};
  // No revert snapshot: a backup copy is ours, and what is written is only
  // what the library already says about it.
  auto wrote = meta::write(path_utf8, fields);
  if (!wrote) return err(wrote.error());
  completed out;
  out.bytes_changed = wrote->target == meta::write_target::in_file;
  return out;
}

}  // namespace mv::shell::backup
