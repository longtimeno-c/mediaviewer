// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #813: GPX geotagging for both chromes (geotag_session.h).
#include "abi/geotag_session.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "addon/slots.h"
#include "core/json.h"
#include "io/file.h"
#include "io/file_port.h"
#include "io/pairing.h"
#include "io/paths.h"
#include "meta/geotag.h"
#include "meta/gpx.h"
#include "meta/meta.h"

namespace mv::abi::geotag {
namespace {

namespace gpx = meta::gpx;
using json_writer = json::writer;

constexpr std::uint64_t kMaxGpxBytes = 512ull * 1024 * 1024;
constexpr std::size_t kMaxFiles = 100000;

// The file's stamp and its sidecar's: a position written to a sidecar (the Location row, another
// app) leaves a RAW's or a clip's own stamp alone, and must not be missed.
using stamp = meta::geotag::file_mark;

std::optional<stamp> stamp_of(const std::string& path) {
  auto st = io::stat_path(path);
  if (!st || st->is_directory) return std::nullopt;
  return meta::geotag::mark_of(path);
}

// What a host that files records and edits by (path, size, mtime) needs to follow a write.
void write_changed(json::writer& w, const std::vector<meta::geotag::moved>& files) {
  w.key("changed").begin_array();
  for (const auto& f : files) {
    w.begin_object().key("path").string(f.path);
    w.key("old_size").integer(static_cast<std::int64_t>(f.before.size)).key("old_mtime").integer(f.before.mtime_unix);
    w.key("size").integer(static_cast<std::int64_t>(f.after.size)).key("mtime").integer(f.after.mtime_unix);
    w.end_object();
  }
  w.end_array();
}

struct cached_track {
  std::string path;
  stamp at;
  gpx::track t;
};

struct cached_facts {
  stamp at;
  gpx::file_facts f;
};

std::mutex g_call;  // one call at a time
std::atomic<bool> g_cancel{false};
std::atomic<std::uint32_t> g_done{0}, g_total{0};

std::mutex g_cache_m;  // the two caches below (the readers run on several threads)
std::optional<cached_track> g_track;
std::unordered_map<std::string, cached_facts> g_facts;

std::vector<meta::geotag::undo_step> g_undo;
std::string g_undo_dir;
std::atomic<bool> g_can_undo{false};

std::mutex g_labels_m;
labels_fn g_labels;

struct request {
  std::string gpx_path;
  std::vector<std::string> files;
  gpx::settings s;
  bool zone_given = false;
  std::string file;   // offset_from
  std::string point;  // offset_from
};

const char* why(status s) {
  switch (s) {
    case status::invalid_arg: return "The file cannot hold that change";
    case status::io: return "Could not read or replace the file";
    case status::corrupt: return "The file's metadata is damaged";
    case status::unsupported_format: return "Not a file this can write to";
    case status::permission_denied: return "No permission to change the file";
    case status::not_found: return "The file is gone";
    case status::busy: return "Another app has the file open";
    case status::internal: return "The written file did not check out; the original is intact";
    default: return "The write failed";
  }
}

std::string error_answer(std::string_view text) {
  json_writer w;
  w.begin_object().key("error").string(text).end_object();
  return w.take();
}

std::optional<request> parse_request(std::string_view text, std::string& error) {
  const auto v = json::parse(text);
  if (!v || v->k != json::kind::object) {
    error = "Bad request";
    return std::nullopt;
  }
  request r;
  if (const std::string* g = v->str("gpx")) r.gpx_path = *g;
  if (const json::value* fs = v->find("files"); fs && fs->k == json::kind::array) {
    for (const json::value& f : fs->a) {
      if (f.k != json::kind::string || f.s.empty()) continue;
      // Photos and clips: an audio file or a document has no place to be.
      const std::string_view name = io::file_name_of(f.s);
      if (io::is_audio_name(name) || io::is_document_name(name)) continue;
      r.files.push_back(f.s);
      if (r.files.size() >= kMaxFiles) break;
    }
  }
  if (const auto o = v->integer("offset_s")) r.s.offset_s = std::clamp<std::int64_t>(*o, -400LL * 86400, 400LL * 86400);
  // The offset as typed ("+1:02:03", "-45s", "2h"): read here so both chromes read it alike.
  if (const std::string* typed = v->str("offset"); typed && typed->find_first_not_of(" \t") != std::string::npos) {
    const auto o = gpx::parse_offset(*typed);
    if (!o) {
      error = "The clock offset does not read: use +1:02:03, -45s or 2h";
      return std::nullopt;
    }
    r.s.offset_s = *o;
  }
  if (const auto z = v->integer("zone_min")) {
    r.s.assumed_zone = static_cast<int>(std::clamp<std::int64_t>(*z, -18 * 60, 18 * 60));
    r.zone_given = true;
  }
  if (const auto g = v->integer("max_gap_s")) r.s.max_gap_s = std::clamp<std::int64_t>(*g, 0, 7 * 86400);
  if (const auto o = v->boolean("overwrite")) r.s.overwrite = *o;
  if (const std::string* f = v->str("file")) r.file = *f;
  if (const std::string* p = v->str("point")) r.point = *p;
  return r;
}

// This computer's zone at `t`, minutes east: its local clock read as if UTC,
// less t (meta's own helpers, so no platform call here).
int local_zone_at(std::int64_t t) {
  const std::string local = meta::format_local_time(t == 0 ? 1 : t);
  const auto key = meta::parse_date_key(local);
  if (!key) return 0;
  const std::int64_t diff = *key - (t == 0 ? 1 : t);
  return static_cast<int>(std::llround(static_cast<double>(diff) / 60.0));
}

// The track, from the cache when the file has not changed. "" or a reason.
std::string load_track(const std::string& path, const gpx::track*& out) {
  out = nullptr;
  if (path.empty()) return "Choose a GPX track log";
  const auto at = stamp_of(path);
  if (!at) return "The track log cannot be read";
  {
    std::lock_guard lock(g_cache_m);
    if (g_track && g_track->path == path && g_track->at == *at) {
      out = &g_track->t;
      return {};
    }
  }
  if (at->size > kMaxGpxBytes) return "The track log is too large";
  auto bytes = io::read_all(path);
  if (!bytes) return "The track log cannot be read";
  auto t = gpx::parse(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
  if (!t) {
    return t.error() == status::unsupported_format ? "That is not a GPX file" : "The track log has too many points";
  }
  std::lock_guard lock(g_cache_m);
  g_track = cached_track{path, *at, std::move(*t)};
  out = &g_track->t;
  return {};
}

// Every file's facts, in order: cached ones as they are, the rest read on a few
// threads. False when cancelled.
bool load_facts(const std::vector<std::string>& files, std::vector<gpx::file_facts>& out) {
  out.assign(files.size(), {});
  g_total = static_cast<std::uint32_t>(files.size());
  g_done = 0;
  std::atomic<std::size_t> next{0};
  const auto work = [&] {
    for (;;) {
      if (g_cancel) return;
      const std::size_t i = next.fetch_add(1);
      if (i >= files.size()) return;
      const std::string& path = files[i];
      const auto at = stamp_of(path);
      bool hit = false;
      if (at) {
        std::lock_guard lock(g_cache_m);
        if (auto it = g_facts.find(path); it != g_facts.end() && it->second.at == *at) {
          out[i] = it->second.f;
          hit = true;
        }
      }
      if (!hit) {
        out[i] = meta::geotag::read_facts(path);
        if (at && out[i].readable) {
          std::lock_guard lock(g_cache_m);
          g_facts[path] = cached_facts{*at, out[i]};
        }
      }
      ++g_done;
    }
  };
  const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
  const unsigned n = std::min<unsigned>(std::min(4u, hw), static_cast<unsigned>(std::max<std::size_t>(1, files.size() / 4)));
  std::vector<std::thread> pool;
  for (unsigned k = 1; k < n; ++k) pool.emplace_back(work);
  work();
  for (auto& t : pool) t.join();
  return !g_cancel;
}

void forget_facts(const std::vector<std::string>& paths) {
  std::lock_guard lock(g_cache_m);
  for (const auto& p : paths) g_facts.erase(p);
}

result<std::vector<std::string>> labels_for(const std::vector<std::pair<double, double>>& points) {
  labels_fn fn;
  {
    std::lock_guard lock(g_labels_m);
    fn = g_labels;
  }
  if (fn) return fn(points);
  std::vector<std::string> out;
  if (const expected got = addon::default_slots().provider_labels("place:", points, out); !got) {
    return err(got.error());
  }
  return out;
}

const char* how_name(gpx::how h) {
  switch (h) {
    case gpx::how::exact: return "exact";
    case gpx::how::interpolated: return "interpolated";
    case gpx::how::nearest: return "nearest";
  }
  return "exact";
}

const char* source_name(gpx::zone_source z) {
  switch (z) {
    case gpx::zone_source::file: return "file";
    case gpx::zone_source::clip: return "clip";
    case gpx::zone_source::assumed: return "assumed";
  }
  return "assumed";
}

void write_point(json_writer& w, const meta::geo_point& p) {
  w.key("lat").raw(gpx::format_fixed(p.lat, 7));
  w.key("lon").raw(gpx::format_fixed(p.lon, 7));
  if (p.altitude) w.key("ele").raw(gpx::format_fixed(*p.altitude, 1));
}

// Everything a preview and a write share: the track, the facts, the plan.
struct prepared {
  request r;
  const gpx::track* t = nullptr;
  std::vector<gpx::file_facts> facts;
  std::vector<gpx::planned> plan;
};

std::string prepare(std::string_view text, prepared& p) {
  std::string error;
  auto r = parse_request(text, error);
  if (!r) return error;
  p.r = std::move(*r);
  if (std::string e = load_track(p.r.gpx_path, p.t); !e.empty()) return e;
  if (!p.r.zone_given) {
    p.r.s.assumed_zone = local_zone_at(p.t->points.empty() ? 0 : p.t->points.front().t_ms / 1000);
  }
  if (!load_facts(p.r.files, p.facts)) return "Cancelled";
  p.plan = gpx::plan(*p.t, p.facts, p.r.s);
  return {};
}

void begin_call() {
  g_cancel = false;
  g_done = 0;
  g_total = 0;
}

}  // namespace

std::string preview(std::string_view request_json) {
  std::lock_guard call(g_call);
  begin_call();
  prepared p;
  if (std::string e = prepare(request_json, p); !e.empty()) return error_answer(e);
  const gpx::track& t = *p.t;
  const gpx::tally n = gpx::count(p.plan);

  // One label per file that will be written, asked for in one batch.
  std::vector<std::pair<double, double>> points;
  std::vector<std::size_t> point_of(p.plan.size(), SIZE_MAX);
  for (std::size_t i = 0; i < p.plan.size(); ++i) {
    if (!gpx::writes(p.plan[i].v)) continue;
    point_of[i] = points.size();
    points.emplace_back(p.plan[i].m.at.lat, p.plan[i].m.at.lon);
  }
  std::vector<std::string> labels;
  bool places = false;
  if (!points.empty()) {
    if (auto got = labels_for(points); got && got->size() == points.size()) {
      labels = std::move(*got);
      places = true;
    }
  }

  json_writer w;
  w.begin_object().key("error").string("");
  w.key("track").begin_object();
  w.key("points").integer(static_cast<std::int64_t>(t.points.size()));
  w.key("tracks").integer(t.tracks).key("segments").integer(t.segments).key("skipped").integer(t.skipped);
  w.key("waypoints").boolean(t.from_waypoints);
  if (!t.points.empty()) {
    const std::int64_t a = t.points.front().t_ms / 1000, b = t.points.back().t_ms / 1000;
    const std::int64_t z = static_cast<std::int64_t>(p.r.s.assumed_zone) * 60;
    w.key("start_s").integer(a).key("end_s").integer(b);
    w.key("start_utc").string(gpx::format_clock(a)).key("end_utc").string(gpx::format_clock(b));
    w.key("start_local").string(gpx::format_clock(a + z)).key("end_local").string(gpx::format_clock(b + z));
  }
  w.end_object();
  w.key("zone_min").integer(p.r.s.assumed_zone).key("zone").string(gpx::format_zone(p.r.s.assumed_zone));
  w.key("zone_default").boolean(!p.r.zone_given);
  w.key("offset_s").integer(p.r.s.offset_s).key("offset").string(gpx::format_offset(p.r.s.offset_s));
  w.key("max_gap_s").integer(p.r.s.max_gap_s).key("overwrite").boolean(p.r.s.overwrite);
  w.key("total").integer(static_cast<std::int64_t>(p.plan.size()));
  w.key("matched").integer(static_cast<std::int64_t>(n.matched));
  w.key("replace").integer(static_cast<std::int64_t>(n.replace));
  w.key("located").integer(static_cast<std::int64_t>(n.located));
  w.key("unmatched").integer(static_cast<std::int64_t>(n.unmatched));
  w.key("no_time").integer(static_cast<std::int64_t>(n.no_time));
  w.key("unreadable").integer(static_cast<std::int64_t>(n.unreadable));
  std::size_t zf = 0, zc = 0, za = 0;
  for (const auto& x : p.plan) {
    if (x.v == gpx::verdict::unreadable || x.v == gpx::verdict::no_time) continue;
    (x.when.source == gpx::zone_source::file ? zf : x.when.source == gpx::zone_source::clip ? zc : za)++;
  }
  w.key("zones").begin_object().key("file").integer(static_cast<std::int64_t>(zf));
  w.key("clip").integer(static_cast<std::int64_t>(zc)).key("assumed").integer(static_cast<std::int64_t>(za)).end_object();
  w.key("places").boolean(places);

  // Groups: the files to be written, by place, in time order of each place's first file.
  struct group {
    std::string place;
    std::size_t count = 0;
    std::int64_t from = 0, to = 0;
  };
  std::vector<group> groups;
  std::map<std::string, std::size_t> group_of;
  std::vector<std::size_t> order;
  for (std::size_t i = 0; i < p.plan.size(); ++i) {
    if (point_of[i] != SIZE_MAX) order.push_back(i);
  }
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) { return p.plan[a].true_utc_s < p.plan[b].true_utc_s; });
  for (const std::size_t i : order) {
    const std::string label = places ? labels[point_of[i]] : std::string();
    auto [it, fresh] = group_of.try_emplace(label, groups.size());
    if (fresh) groups.push_back({label, 0, p.plan[i].true_utc_s, p.plan[i].true_utc_s});
    group& g = groups[it->second];
    ++g.count;
    g.from = std::min(g.from, p.plan[i].true_utc_s);
    g.to = std::max(g.to, p.plan[i].true_utc_s);
  }
  const std::int64_t z = static_cast<std::int64_t>(p.r.s.assumed_zone) * 60;
  w.key("groups").begin_array();
  for (const group& g : groups) {
    w.begin_object().key("place").string(g.place).key("count").integer(static_cast<std::int64_t>(g.count));
    w.key("from").string(gpx::format_clock(g.from + z)).key("to").string(gpx::format_clock(g.to + z)).end_object();
  }
  w.end_array();

  w.key("files").begin_array();
  for (std::size_t i = 0; i < p.plan.size(); ++i) {
    const gpx::planned& x = p.plan[i];
    const gpx::file_facts& f = p.facts[i];
    w.begin_object().key("path").string(f.path).key("name").string(io::file_name_of(f.path));
    w.key("state").string(gpx::verdict_name(x.v)).key("clip").boolean(f.is_clip);
    if (f.wall_key) {
      w.key("when").string(gpx::format_clock(*f.wall_key));
      w.key("zone").string(gpx::format_zone(x.when.zone)).key("zone_from").string(source_name(x.when.source));
      w.key("utc").string(gpx::format_clock(x.true_utc_s));
    }
    if (x.m.why == gpx::miss::none && f.wall_key) {
      w.key("at").begin_object();
      write_point(w, x.m.at);
      w.end_object();
      w.key("how").string(how_name(x.m.by)).key("gap_s").integer(x.m.gap_ms / 1000);
    } else if (f.wall_key) {
      w.key("gap_s").integer(x.m.gap_ms / 1000);
    }
    if (f.where) {
      w.key("had").begin_object();
      write_point(w, *f.where);
      w.end_object();
    }
    if (point_of[i] != SIZE_MAX && places) w.key("place").string(labels[point_of[i]]);
    w.end_object();
  }
  w.end_array();
  w.key("can_undo").boolean(!g_undo.empty());
  w.end_object();
  return w.take();
}

std::string offset_from(std::string_view request_json) {
  std::lock_guard call(g_call);
  begin_call();
  std::string error;
  auto r = parse_request(request_json, error);
  if (!r) return error_answer(error);
  const gpx::track* t = nullptr;
  if (std::string e = load_track(r->gpx_path, t); !e.empty()) return error_answer(e);
  if (t->points.empty()) return error_answer("The track log has no timed points");
  if (r->file.empty()) return error_answer("Choose a photo");
  const gpx::file_facts f = meta::geotag::read_facts(r->file);
  if (!f.readable) return error_answer("That photo cannot be read");
  if (!r->zone_given) r->s.assumed_zone = local_zone_at(t->points.front().t_ms / 1000);
  const auto when = gpx::to_utc(f, r->s.assumed_zone);
  if (!when) return error_answer("That photo has no capture time");
  meta::geo_point where;
  const std::string typed(r->point);
  if (typed.find_first_not_of(" \t\r\n") == std::string::npos) {
    if (!f.where) return error_answer("Say where this photo was taken");
    where = *f.where;
  } else {
    const meta::location_input in = meta::parse_location(typed);
    if (in.k != meta::location_input::kind::point) {
      return error_answer(in.k == meta::location_input::kind::invalid ? in.error : "Say where this photo was taken");
    }
    where = in.point;
  }
  const auto e = gpx::offset_from(*t, when->utc_s * 1000, where.lat, where.lon);
  if (!e) return error_answer("The track log has no timed points");
  json_writer w;
  w.begin_object().key("error").string("");
  w.key("offset_s").integer(e->offset_s).key("offset").string(gpx::format_offset(e->offset_s));
  w.key("distance_m").integer(static_cast<std::int64_t>(std::llround(e->distance_m)));
  w.key("track_utc").string(gpx::format_clock(e->track_ms / 1000));
  w.key("photo_utc").string(gpx::format_clock(when->utc_s));
  w.key("zone").string(gpx::format_zone(when->zone)).key("zone_from").string(source_name(when->source));
  w.key("name").string(io::file_name_of(r->file));
  w.end_object();
  return w.take();
}

std::string write(std::string_view request_json) {
  std::lock_guard call(g_call);
  begin_call();
  prepared p;
  if (std::string e = prepare(request_json, p); !e.empty()) return error_answer(e);
  auto dir = io::metadata_snapshot_dir();
  // No way back, no write (meta_writer's rule).
  if (!dir) return error_answer("The undo store cannot be opened, so nothing was written");
  std::size_t to_write = 0;
  for (const auto& x : p.plan) to_write += gpx::writes(x.v) ? 1 : 0;
  g_total = static_cast<std::uint32_t>(to_write);
  g_done = 0;
  // Progress per file: wrap the plan so write_plan's loop is visible.
  meta::geotag::write_report rep;
  for (std::size_t i = 0; i < p.plan.size(); ++i) {
    if (g_cancel) break;
    if (!gpx::writes(p.plan[i].v)) continue;
    const std::vector<gpx::file_facts> one_f{p.facts[i]};
    const std::vector<gpx::planned> one_p{p.plan[i]};
    auto r = meta::geotag::write_plan(one_f, one_p, *dir, &g_cancel);
    for (auto& s : r.written) rep.written.push_back(std::move(s));
    for (auto& f : r.failed) rep.failed.push_back(std::move(f));
    ++g_done;
  }
  std::vector<std::string> paths;
  std::vector<meta::geotag::moved> changed;
  for (const auto& s : rep.written) {
    paths.push_back(s.path);
    changed.push_back({s.path, s.before, s.after});
  }
  forget_facts(paths);
  if (!rep.written.empty()) {
    g_undo = rep.written;
    g_undo_dir = *dir;
    g_can_undo = true;
  }
  json_writer w;
  w.begin_object().key("error").string(g_cancel && rep.written.size() < to_write ? "Stopped" : "");
  w.key("written").integer(static_cast<std::int64_t>(rep.written.size()));
  w.key("failed").begin_array();
  for (const auto& f : rep.failed) {
    w.begin_object().key("path").string(f.path).key("name").string(io::file_name_of(f.path));
    w.key("why").string(why(f.why)).end_object();
  }
  w.end_array();
  write_changed(w, changed);
  w.key("can_undo").boolean(!g_undo.empty());
  w.end_object();
  return w.take();
}

std::string undo() {
  std::lock_guard call(g_call);
  begin_call();
  if (g_undo.empty()) return error_answer("There is nothing to undo");
  g_total = static_cast<std::uint32_t>(g_undo.size());
  const meta::geotag::undo_report rep = meta::geotag::undo(g_undo, g_undo_dir);
  g_done = g_total.load();
  std::vector<std::string> paths;
  for (const auto& s : g_undo) paths.push_back(s.path);
  forget_facts(paths);
  g_undo.clear();
  g_can_undo = false;
  json_writer w;
  w.begin_object().key("error").string("");
  w.key("undone").integer(static_cast<std::int64_t>(rep.undone));
  w.key("failed").begin_array();
  for (const auto& f : rep.failed) {
    w.begin_object().key("path").string(f.path).key("name").string(io::file_name_of(f.path));
    w.key("why").string(f.why == status::io ? "Changed since by another app; use Revert in the Metadata pane"
                                             : why(f.why));
    w.end_object();
  }
  w.end_array();
  write_changed(w, rep.files);
  w.key("can_undo").boolean(false);
  w.end_object();
  return w.take();
}

bool can_undo() { return g_can_undo.load(); }

void cancel() { g_cancel = true; }

void progress(std::uint32_t& done, std::uint32_t& total) {
  done = g_done.load();
  total = g_total.load();
}

void set_labels_for_tests(labels_fn fn) {
  std::lock_guard lock(g_labels_m);
  g_labels = std::move(fn);
}

void reset_for_tests() {
  std::lock_guard call(g_call);
  std::lock_guard lock(g_cache_m);
  g_track.reset();
  g_facts.clear();
  g_undo.clear();
  g_undo_dir.clear();
  g_can_undo = false;
}

}  // namespace mv::abi::geotag
