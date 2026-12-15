// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The engine's Timeline, On this day and trips (#814, #815; docs/design/17 "Timeline"): the
// index's capture times through timeline.h, scoped as a search. Its own file so engine.cpp's
// search and indexing stay apart from it.
#include <algorithm>
#include <ctime>

#include "addons/ai/engine.h"
#include "addons/ai/photos_source.h"
#include "addons/ai/timeline.h"
#include "core/json.h"

namespace mv::ai {

namespace {

std::uint32_t timeline_kinds(std::uint32_t kinds) {
  kinds &= MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS;
  return kinds ? kinds : (MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS);
}

// The caller's clock bounds a capture time from the future (timeline::capture_day adds a day
// for zones ahead of UTC).
std::int64_t now_seconds() { return static_cast<std::int64_t>(std::time(nullptr)); }

}  // namespace

result<std::vector<engine::dated_item>> engine::dated_in_scope(const std::string& scope_dir, std::uint32_t scope,
                                                               std::uint32_t kinds, bool paths) {
  if (!db_) return err(status::not_found);
  MV_TRY(std::vector<index_db::dated> rows, db_->dated_assets());
  const auto allowed = scope_assets(scope_dir, scope, timeline_kinds(kinds));
  const std::int64_t now = now_seconds();
  std::vector<dated_item> out;
  out.reserve(std::min(rows.size(), allowed->size()));
  std::vector<std::size_t> photos_undated;  // Photos items whose tags are not read yet
  {
    std::lock_guard lock(assets_m_);
    for (const index_db::dated& r : rows) {
      if (!allowed->count(r.id)) continue;
      dated_item d;
      d.id = r.id;
      d.day = timeline::capture_day(r.taken_at, now);
      if (d.day) d.wall = *r.taken_at;
      // A rating stands a picture for its day; a photo before a clip; a rejected one last.
      d.preference = (r.rating > 0 ? r.rating * 2 : r.rating < 0 ? -10 : 0) + (r.kind == 1 ? 1 : 0);
      d.lat = r.lat;
      d.lon = r.lon;
      if (paths || !r.taken_at) {
        if (auto it = assets_.find(r.id); it != assets_.end()) {
          if (paths) d.path = it->second.path;
          if (!r.taken_at && is_photos_key(it->second.path)) {
            photos_undated.push_back(out.size());
            if (!paths) d.path = it->second.path;
          }
        }
      }
      out.push_back(std::move(d));
    }
  }
  if (!photos_undated.empty()) {
    // The capture time Photos recorded, from the last enumeration, until the tag backfill
    // reads the item's own (newest_first's rule): never the index's mtime.
    std::lock_guard lock(photos_tags_m_);
    for (std::size_t i : photos_undated) {
      dated_item& d = out[i];
      if (auto p = photos_tags_.find(d.path); p != photos_tags_.end() && p->second.created != 0) {
        d.day = timeline::capture_day(p->second.created, now);
        if (d.day) d.wall = p->second.created;
      }
      if (!paths) d.path.clear();
    }
  }
  return out;
}

result<std::string> engine::timeline_json(const std::string& scope_dir, std::uint32_t scope, std::uint32_t kinds) {
  MV_TRY(std::vector<dated_item> items, dated_in_scope(scope_dir, scope, kinds, false));
  std::vector<timeline::item> in;
  in.reserve(items.size());
  for (const dated_item& d : items) in.push_back(timeline::item{d.id, d.day, d.wall, d.preference});
  const timeline::buckets b = timeline::bucket_days(in);
  json::writer w;
  w.begin_object();
  w.key("total").integer(b.total);
  w.key("undated").begin_object();
  w.key("count").integer(b.undated.count);
  w.key("cover").integer(b.undated.cover);
  w.end_object();
  w.key("days").begin_array();
  for (const timeline::bucket& d : b.days) {
    w.begin_array().integer(d.key).integer(d.count).integer(d.cover).end_array();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

result<std::string> engine::timeline_items_json(const std::string& ranges, const std::string& scope_dir,
                                                std::uint32_t scope, std::uint32_t kinds) {
  const auto want = timeline::parse_ranges(ranges);
  if (!want) return err(status::invalid_arg);
  MV_TRY(std::vector<dated_item> items, dated_in_scope(scope_dir, scope, kinds, true));
  std::vector<const dated_item*> keep;
  for (const dated_item& d : items) {
    if (want->contains(d.day)) keep.push_back(&d);
  }
  // Newest first by capture time; the undated after, newest indexed first.
  std::stable_sort(keep.begin(), keep.end(), [](const dated_item* a, const dated_item* b) {
    if (a->day.has_value() != b->day.has_value()) return a->day.has_value();
    if (a->day && a->wall != b->wall) return a->wall > b->wall;
    return a->id > b->id;
  });
  json::writer w;
  w.begin_object();
  w.key("paths").begin_array();
  for (const dated_item* d : keep) w.string(d->path);
  w.end_array();
  w.key("ids").begin_array();
  for (const dated_item* d : keep) w.integer(d->id);
  w.end_array();
  // Each item's capture day (yyyymmdd; 0 No date): the gallery groups All photos by it.
  w.key("days").begin_array();
  for (const dated_item* d : keep) w.integer(d->day.value_or(0));
  w.end_array();
  w.end_object();
  return w.take();
}

result<engine::moments> engine::find_moments(std::int32_t today, const std::string& scope_dir, std::uint32_t scope,
                                             std::uint32_t kinds, bool paths) {
  MV_TRY(std::vector<dated_item> items, dated_in_scope(scope_dir, scope, kinds, paths));
  std::vector<timeline::item> in;
  std::vector<timeline::located> where;
  in.reserve(items.size());
  for (const dated_item& d : items) {
    in.push_back(timeline::item{d.id, d.day, d.wall, d.preference});
    if (d.day && d.lat && d.lon) where.push_back(timeline::located{*d.day, *d.lat, *d.lon});
  }
  const timeline::buckets b = timeline::bucket_days(in);
  const timeline::trips_result tr = timeline::find_trips(where);

  // Names: up to 24 of each trip's located items, evenly, asked of Places in one batch. No
  // Places (not installed, too old): every name is "" and the chrome writes the dates.
  constexpr std::size_t kLabelsPerTrip = 24;
  std::vector<std::vector<std::size_t>> asked(tr.trips.size());
  std::vector<mv_addon_route_point> points;
  for (std::size_t t = 0; t < tr.trips.size(); ++t) {
    std::vector<const timeline::located*> in_trip;
    for (const timeline::located& l : where) {
      if (l.day >= tr.trips[t].first && l.day <= tr.trips[t].last) in_trip.push_back(&l);
    }
    const std::size_t step = std::max<std::size_t>(1, in_trip.size() / kLabelsPerTrip);
    for (std::size_t i = 0; i < in_trip.size() && asked[t].size() < kLabelsPerTrip; i += step) {
      asked[t].push_back(points.size());
      points.push_back(mv_addon_route_point{in_trip[i]->lat, in_trip[i]->lon});
    }
  }
  std::vector<std::string> labels;
  bool places = false;
  if (!points.empty()) {
    if (auto got = host_.place_labels(points); got && got->size() == points.size()) {
      labels = std::move(*got);
      places = true;
    }
  } else {
    places = host_.place_labels({}).has_value();
  }

  std::vector<std::string> names;
  for (std::size_t t = 0; t < tr.trips.size(); ++t) {
    std::vector<std::string> mine;
    if (places) {
      for (std::size_t i : asked[t]) mine.push_back(labels[i]);
    }
    names.push_back(timeline::trip_name(mine));
  }
  // The suggested collections albums takes (timeline::suggest): one id on every device.
  moments m;
  m.all = timeline::suggest(b.days, today, tr.trips, names);
  m.places = places;
  m.items = std::move(items);
  return m;
}

result<std::string> engine::moments_json(std::int32_t today, const std::string& scope_dir, std::uint32_t scope,
                                         std::uint32_t kinds) {
  if (!timeline::valid(today)) return err(status::invalid_arg);
  MV_TRY(moments found, find_moments(today, scope_dir, scope, kinds, false));
  const std::vector<timeline::suggested>& all = found.all;
  const bool places = found.places;

  json::writer w;
  w.begin_object();
  w.key("today").integer(today);
  w.key("places").boolean(places);
  w.key("on_this_day").begin_array();
  for (const timeline::suggested& m : all) {
    if (m.kind != timeline::collection_kind::on_this_day) continue;
    w.begin_object().key("id").string(m.id).key("kind").string(timeline::kind_name(m.kind));
    w.key("day").integer(m.first).key("count").integer(m.count).key("cover").integer(m.cover).end_object();
  }
  w.end_array();
  w.key("trips").begin_array();
  for (const timeline::suggested& m : all) {
    if (m.kind != timeline::collection_kind::trip) continue;
    w.begin_object();
    w.key("id").string(m.id);
    w.key("kind").string(timeline::kind_name(m.kind));
    w.key("first").integer(m.first);
    w.key("last").integer(m.last);
    w.key("days").integer(timeline::days_between(m.first, m.last) + 1);
    w.key("count").integer(m.count);
    w.key("cover").integer(m.cover);
    w.key("name").string(m.name);
    if (m.place) {
      w.key("lat").number(m.place->lat).key("lon").number(m.place->lon);
      w.key("place").string(timeline::place_cell(*m.place));  // what the id keys on
    }
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

result<std::string> engine::asset_thumb(std::int64_t asset) const {
  std::string path;
  {
    std::lock_guard lock(assets_m_);
    auto it = assets_.find(asset);
    if (it == assets_.end()) return err(status::not_found);
    path = it->second.path;
  }
  // A clip's tile is its poster: the viewer's own thumbnail (pts -1).
  return tile_of(path, -1);
}

}  // namespace mv::ai

namespace mv::ai {

// Trips and On this day as suggested albums (docs/plans/albums.md §8, the timeline's ids): over
// the whole index, today by this machine's calendar, each with its items in capture order.
std::vector<suggest::suggestion> engine::moment_suggestions() {
  std::vector<suggest::suggestion> out;
  const std::time_t t = std::time(nullptr);
  std::tm local{};
#if defined(_WIN32)
  if (localtime_s(&local, &t) != 0) return out;
#else
  if (!localtime_r(&t, &local)) return out;
#endif
  const std::int32_t today = (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
  if (!timeline::valid(today)) return out;
  auto found = find_moments(today, std::string(), 0, 0, true);
  if (!found) return out;
  for (const timeline::suggested& m : found->all) {
    std::vector<const dated_item*> in;
    for (const dated_item& d : found->items) {
      if (d.day && *d.day >= m.first && *d.day <= m.last && !d.path.empty()) in.push_back(&d);
    }
    if (in.empty()) continue;
    std::stable_sort(in.begin(), in.end(), [](const dated_item* a, const dated_item* b) { return a->wall < b->wall; });
    suggest::suggestion s;
    s.kind = std::string(timeline::kind_name(m.kind));
    s.first = m.first;
    s.last = m.last;
    if (m.place) s.place = timeline::place_cell(*m.place);
    s.shown_first = m.first;
    s.shown_last = m.last;
    if (m.kind == timeline::collection_kind::trip) {
      s.name = m.name.empty() ? suggest::day_range_text(m.first, m.last) : m.name;
      s.reason = "A trip away from home, " + suggest::day_range_text(m.first, m.last);
    } else {
      const int years = today / 10000 - m.first / 10000;
      s.name = "On this day, " + std::to_string(m.first / 10000);
      s.reason = years == 1 ? std::string("A year ago today") : std::to_string(years) + " years ago today";
    }
    for (std::size_t i = 0; i < in.size(); ++i) {
      if (in[i]->id == m.cover) s.cover = i;
      s.items.push_back(in[i]->path);
    }
    out.push_back(std::move(s));
  }
  return out;
}

}  // namespace mv::ai
