// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Add-on management over the C ABI (mediaviewer_addon.h, docs/design/18 "Add-ons"),
// for the Windows chrome. The Mac host drives src/addon directly.
//
// The core never downloads anything: the chrome fetches the manifest, asks
// here whether it is signed, fetches and hashes the archive, extracts it into
// a staging folder, and asks here to verify and install. Loading re-verifies.
#include <mediaviewer/mediaviewer_addon.h>
#include <mediaviewer/mediaviewer_ai.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#include "abi/addon_bridge.h"
#include "abi/guard.h"
#include "addon/catalogue_port.h"
#include "addon/host.h"
#include "addon/index_locations.h"
#include "addon/sensitive_set.h"
#include "addon/manifest.h"
#include "addon/open_json.h"
#include "abi/addon_media.h"
#include "image/sensitive_blur.h"
#include "addon/store.h"
#include "core/json.h"
#include "image/thumb.h"
#include "image/linear.h"
#include "io/file.h"
#include "io/file_ops.h"
#include "io/file_port.h"
#include "io/paths.h"
#include "remote/key.h"
#include "remote/library.h"
#include "io/volume.h"
#include "meta/location.h"
#include "meta/meta.h"
#include "meta/cues.h"
#include "meta/meta_cache.h"

namespace mv::abi {
void scripts_store_changed() noexcept;  // script_abi.cpp (docs/design/25 PR 57)
}  // namespace mv::abi

namespace {

using mv::status;

std::atomic<bool> g_present_busy{false};
std::atomic<uint32_t> g_ai_hold_models{0};

struct loaded_entry {
  std::unique_ptr<mv::addon::loaded_addon> addon;
  mv_session_t session = nullptr;
  bool reader = false;  // through MV_AI_READER_ENTRY_SYMBOL (mv_addon_load_reader)
};

std::mutex g_mutex;

struct base_watch {
  mv::io::volume_watcher watcher;
  mv_session_t session = nullptr;
};
std::mutex g_watch_mutex;
std::unique_ptr<base_watch> g_watch;

void on_base_volume(void* user, mv::io::volume_event event, const char* root) {
  auto* w = static_cast<base_watch*>(user);
  if (event != mv::io::volume_event::arrived || !root) return;
  // Asks the OS about the volume only (a statfs-level query), never reads it.
  const auto v = mv::io::volume_of(root);
  mv_completion c{};
  c.kind = MV_COMPLETION_ADDON;
  c.status = MV_OK;
  c.generation = MV_ADDON_EVENT_VOLUME_ARRIVED;
  c.payload = v && v->removable ? 1 : 0;
  mv::abi::push_addon_completion(w->session, c);
}
std::map<std::string, loaded_entry> g_loaded;

mv::image::thumb_store& addon_thumbs() {
  static mv::image::thumb_store store;
  return store;
}

mv::result<mv::addon::store> open_store() {
  MV_TRY(std::string root, mv::io::addons_dir());
  auto key = mv::addon::pinned_public_key();
  return mv::addon::store(std::move(root), std::vector<std::uint8_t>(key.begin(), key.end()),
                          MV_ADDON_HOST_API);
}

status write_out(const std::string& text, char* out, uint32_t cap, uint32_t* needed) {
  const auto need = static_cast<uint32_t>(text.size() + 1);
  if (needed) *needed = need;
  if (!out || cap < need) return status::invalid_arg;
  std::memcpy(out, text.c_str(), need);
  return status::ok;
}

// docs/design/25: what a manifest contributes, as the chromes and the shell read it.
void write_contributions(mv::json::writer& w, const mv::addon::manifest& m) {
  w.key("description").string(m.description);
  // docs/design/25 PRs 58-59: it fills screens or slots (load it with
  // MV_SLOTS_INTERFACE to attach them).
  w.key("slots").boolean(!m.slots.empty());
  w.key("hint_on").string(m.hint_on);
  w.key("hint_text").string(m.hint_text);
  // PR 56: whether Settings has a page for it (mv_addon_settings_json).
  w.key("settings").boolean(!m.settings.empty());
  w.key("commands").begin_array();
  for (const mv::addon::manifest_command& c : m.commands) {
    w.begin_object();
    w.key("addon").string(m.id);
    w.key("id").string(c.id);
    w.key("name").string(c.name);
    w.key("windows").string(c.windows);
    w.key("mac").string(c.mac);
    w.key("modes").string(c.modes);
    w.key("payload").string(c.payload);
    w.end_object();
  }
  w.end_array();
}

const char* state_name(mv::addon::install_state s) {
  switch (s) {
    case mv::addon::install_state::ok: return "ok";
    case mv::addon::install_state::needs_update: return "needs_update";
    default: return "invalid";
  }
}

// #291: the host table's tag_facts, from meta_cache.db (a bounded read on a miss).
bool tag_facts(const std::string& path, mv_addon_tag_facts& out) {
  auto row = mv::meta::cached_or_read(mv::meta::default_meta_cache(), path);
  if (!row) return false;
  const mv::meta::search_facts& f = row->facts;
  const auto put = [](char* dst, std::size_t cap, const std::string& src) {
    std::size_t n = std::min(src.size(), cap - 1);
    while (n > 0 && n < src.size() && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) --n;
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
  };
  if (f.date_taken_key != 0) {
    out.flags |= MV_ADDON_TAG_HAS_DATE;
    out.taken_unix = f.date_taken_key;
  }
  if (f.where) {
    out.flags |= MV_ADDON_TAG_HAS_LOCATION;
    out.lat = f.where->lat;
    out.lon = f.where->lon;
    if (f.has_route) out.flags |= MV_ADDON_TAG_HAS_ROUTE;  // #606: the first fix of a telemetry route
  }
  if (f.ai_generated) out.flags |= MV_ADDON_TAG_AI_GENERATED;
  put(out.camera_utf8, sizeof(out.camera_utf8), f.camera);
  put(out.lens_utf8, sizeof(out.lens_utf8), f.lens);
  put(out.made_with_utf8, sizeof(out.made_with_utf8), f.made_with);
  put(out.fields_utf8, sizeof(out.fields_utf8), mv::meta::joined_fields(f.fields, sizeof(out.fields_utf8)));
  // #405: rating, label and exposure (the table's struct_size says they are there).
  out.rating = f.rating;
  out.iso = f.iso;
  out.aperture_x100 = f.aperture_x100;
  out.focal_mm = f.focal_mm;
  out.shutter_den = f.shutter_den;
  out.shutter_us = f.shutter_us;
  put(out.label_utf8, sizeof(out.label_utf8), f.label);
  out.duration_ms = f.duration_ms;  // a clip's length from its header (the phone's catalogue)
  // #832 (Clear-out): the size as shown, the sound track and the writing software.
  out.width = f.width;
  out.height = f.height;
  out.audio = f.audio;
  put(out.software_utf8, sizeof(out.software_utf8), f.software);
  return true;
}

// #406: a clip's chapter titles and text subtitle cues for the AI pack (meta/cues.h).
mv::expected read_cues(const std::string& path, std::int64_t start_ms, std::int64_t max_ms, std::uint32_t max_cues,
                       const std::function<bool(const mv::addon::host_services::cue&)>& visit) {
  mv::meta::cue_limits lim;
  lim.start_ms = start_ms;
  lim.max_ms = max_ms;
  lim.max_cues = max_cues;
  return mv::meta::read_cues(path, lim, [&](const mv::meta::cue& c) {
    mv::addon::host_services::cue out;
    out.kind = c.kind == mv::meta::cue_kind::chapter ? MV_ADDON_CUE_CHAPTER : MV_ADDON_CUE_SUBTITLE;
    out.start_ms = c.start_ms;
    out.end_ms = c.end_ms;
    out.text = c.text;
    return visit(out);
  });
}

// The viewer's capture date and camera for Import's layouts (mv_meta, PR 9).
bool capture_info(const std::string& path, mv_addon_capture& out) {
  auto m = mv::meta::read(path);
  if (!m) return false;
  if (m->s.date_taken_key != 0) {
    out.taken_unix = m->s.date_taken_key;
    out.has_date = 1;
  }
  const std::string& camera = m->s.camera;
  const std::size_t n = std::min(camera.size(), sizeof(out.camera_utf8) - 1);
  std::memcpy(out.camera_utf8, camera.data(), n);
  out.camera_utf8[n] = '\0';
  return true;
}

// The viewer's own JPEG-512 cache: a hit, or made now on the calling worker.
// Stills only; a clip's poster needs the player and shows as a ▶ tile.
// #833: a picture blurred now (addon/sensitive_set) gives its blurred copy, as
// the folder's tiles do: Local search's result tiles, Collections' covers and
// items, an add-on screen's grid. The Mac's twin is addons_mac.mm thumbnail().
mv::result<std::string> thumbnail(const std::string& path) {
  auto& store = addon_thumbs();
  if (!store.is_open()) {
    MV_TRY(std::string dir, mv::io::thumb_cache_dir());
    MV_TRY_VOID(store.open(dir));
  }
  MV_TRY(mv::io::file_stat st, mv::io::stat_path(path));
  const mv::image::thumb_key key{path, st.mtime_unix, st.size};
  MV_TRY(std::string tile, store.lookup(key));
  if (tile.empty()) {
    MV_TRY(auto bytes, mv::io::read_all(path));
    MV_TRY(auto jpeg, mv::image::make_thumb_jpeg(bytes));
    MV_TRY(std::string made, store.store(key, jpeg));
    tile = std::move(made);
  }
  if (!mv::addon::is_sensitive(path)) return tile;
  return mv::image::blurred_thumb_file(store, path, st.mtime_unix, st.size, -1, tile);
}

}  // namespace

// C++ linkage, as addon_bridge.h declares it: inside the extern "C" block
// below it is "a different language linkage" (MSVC C2732, clang-cl error).
namespace mv::abi {
bool present_busy() noexcept { return g_present_busy.load(std::memory_order_relaxed); }
}  // namespace mv::abi

extern "C" {

// docs/design/25 PR 58: a screen's thumbnail / thumbnail_grid tile, by path.
// [worker-thread]. A clip has no poster here (the player makes those), and is
// refused before anything is read.
MV_API mv_status MV_CALL mv_slots_thumbnail_path(const char* path_utf8, char* out, uint32_t cap,
                                                 uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_slots_thumbnail_path", [&] {
    MV_REQUIRE(path_utf8, "path required");
    std::string lower(path_utf8);
    for (char& c : lower) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    for (const char* ext : {".mp4", ".mov", ".m4v", ".mkv", ".webm", ".avi", ".ts", ".mts", ".m2ts",
                            ".mpg", ".mpeg"}) {
      const std::size_t n = std::strlen(ext);
      if (lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0) return status::unsupported_format;
    }
    auto made = thumbnail(path_utf8);
    if (!made) return made.error();
    return write_out(*made, out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_edit_still_set(const char* path_utf8, const void* edit, uint32_t size) {
  return static_cast<mv_status>(mv::abi::guard("mv_edit_still_set", [&] {
    if (!path_utf8) {
      mv::addon::media::clear_still_edit();
      return status::ok;
    }
    struct blob {
      mv::edit::geometry g;
      mv::edit::colour c;
    };
    static_assert(std::is_trivially_copyable_v<blob>);
    MV_REQUIRE(edit && size == sizeof(blob), "edit blob of this build's size required");
    blob b;
    std::memcpy(&b, edit, sizeof b);
    mv::addon::media::set_still_edit(path_utf8, b.g, b.c);
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_edit_still_mask(const char* path_utf8, const float* dabs, uint32_t count) {
  return static_cast<mv_status>(mv::abi::guard("mv_edit_still_mask", [&] {
    MV_REQUIRE(count == 0 || dabs, "dabs required");
    MV_REQUIRE(count <= 4096, "at most 4096 dabs");
    std::vector<float> v;
    if (path_utf8 && count > 0) v.assign(dabs, dabs + std::size_t{count} * 3);
    mv::addon::media::set_still_mask(path_utf8 ? path_utf8 : "", std::move(v));
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_edit_still_extend(const char* path_utf8, const float* ltrb) {
  return static_cast<mv_status>(mv::abi::guard("mv_edit_still_extend", [&] {
    std::array<float, 4> f{};
    if (path_utf8 && ltrb) std::copy_n(ltrb, 4, f.begin());
    mv::addon::media::set_still_extend(path_utf8 && ltrb ? path_utf8 : "", f);
    return status::ok;
  }));
}

namespace {
// 2026-11-07: a face's points read again upright by the pack's detector
// (media::refine_landmarks). Once, in the core, for the hosts that reach the
// fixes through these entries (Windows); the Mac host sets the same at launch.
void ensure_face_redetect() {
  static const bool once = [] {
    mv::addon::media::set_face_redetect(
        [](const std::uint8_t* rgb, std::uint32_t w, std::uint32_t h, std::uint32_t stride) {
          return mv::addon::ai_faces_json(rgb, w, h, stride, nullptr);
        });
    mv::addon::media::set_person_photos(
        [](std::uint64_t person) { return mv::addon::ai_person_faces_json(person); });
    return true;
  }();
  (void)once;
}
}  // namespace

MV_API mv_status MV_CALL mv_open_closed_eyes(const char* path_utf8, char* note_out, uint32_t cap,
                                             uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_closed_eyes", [&] {
    MV_REQUIRE(path_utf8, "path required");
    ensure_face_redetect();
    std::string candidates;
    for (const std::string& c : mv::addon::media::burst_neighbours(path_utf8)) candidates += c + "\n";
    auto pack = mv::addon::media::eyes_answer(path_utf8, candidates, {}, &mv::addon::ai_eyes_json);
    mv::result<mv::addon::media::eyes_outcome> r = mv::err(pack ? status::ok : pack.error());
    if (pack) r = mv::addon::media::open_closed_eyes(path_utf8, *pack);
    return write_out(mv::addon::media::eyes_note(pack ? status::ok : pack.error(), r), note_out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_improve_faces(const char* path_utf8, char* note_out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_improve_faces", [&] {
    MV_REQUIRE(path_utf8, "path required");
    ensure_face_redetect();
    std::string candidates;
    for (const std::string& c : mv::addon::media::burst_neighbours(path_utf8)) candidates += c + "\n";
    auto pack = mv::addon::media::eyes_answer(path_utf8, candidates, {}, &mv::addon::ai_eyes_json);
    mv::result<mv::addon::media::eyes_outcome> r = mv::err(pack ? status::ok : pack.error());
    if (pack) r = mv::addon::media::improve_faces(path_utf8, *pack);
    return write_out(mv::addon::media::faces_note(pack ? status::ok : pack.error(), r), note_out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_eyes_json(const char* path_utf8, char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_eyes_json", [&] {
    MV_REQUIRE(path_utf8, "path required");
    ensure_face_redetect();
    const std::string readable = mv::addon::media::readable_path(path_utf8, nullptr).value_or(path_utf8);
    auto pack = mv::addon::ai_eyes_json(readable, "");
    if (!pack) return pack.error();
    // Each face's points read again upright and its eyes read ("eyes"): the
    // Faces panel's "Eyes closed" badge.
    std::string answer = *pack;
    if (answer.find("\"lm\"") != std::string::npos) {
      if (auto bytes = mv::io::read_all(readable)) {
        if (auto still = mv::image::decode_linear(*bytes)) answer = mv::addon::media::with_eyes_read(answer, *still);
      }
    }
    return write_out(answer, out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_adjust_faces(const char* path_utf8, int32_t fix, const float* boxes, uint32_t count,
                                         char* note_out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_adjust_faces", [&] {
    MV_REQUIRE(path_utf8, "path required");
    ensure_face_redetect();
    MV_REQUIRE(fix >= -1 && fix <= 1, "fix: -1 do all, 0 open eyes, 1 improve");
    MV_REQUIRE(count == 0 || boxes, "boxes required");
    MV_REQUIRE(count <= 64, "at most 64 faces");
    using mv::addon::media::face_fix;
    const auto f = static_cast<face_fix>(fix);
    std::string candidates;
    for (const std::string& c : mv::addon::media::burst_neighbours(path_utf8)) candidates += c + "\n";
    auto pack = mv::addon::media::eyes_answer(
        path_utf8, candidates, boxes ? std::span<const float>(boxes, std::size_t{count} * 4) : std::span<const float>(),
        &mv::addon::ai_eyes_json);
    mv::result<mv::addon::media::eyes_outcome> r = mv::err(pack ? status::ok : pack.error());
    if (pack) {
      // The faces the canvas chose, found again in this answer; NULL: every face.
      const std::uint64_t mask =
          boxes ? mv::addon::media::faces_mask_of(*pack, std::span<const float>(boxes, std::size_t{count} * 4))
                : mv::addon::media::kAllFaces;
      r = mv::addon::media::fix_faces(path_utf8, *pack, f, mask);
    }
    return write_out(mv::addon::media::fix_note(f, pack ? status::ok : pack.error(), r), note_out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_adjust_faces_to(const char* path_utf8, int32_t fix, const float* boxes, uint32_t count,
                                            char* note_out, uint32_t cap, uint32_t* needed, char* written_out,
                                            uint32_t written_cap, uint32_t* written_needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_adjust_faces_to", [&] {
    MV_REQUIRE(path_utf8, "path required");
    ensure_face_redetect();
    MV_REQUIRE(fix >= -1 && fix <= 1, "fix: -1 do all, 0 open eyes, 1 improve");
    MV_REQUIRE(count == 0 || boxes, "boxes required");
    MV_REQUIRE(count <= 64, "at most 64 faces");
    using mv::addon::media::face_fix;
    const auto f = static_cast<face_fix>(fix);
    std::string candidates;
    for (const std::string& c : mv::addon::media::burst_neighbours(path_utf8)) candidates += c + "\n";
    auto pack = mv::addon::media::eyes_answer(
        path_utf8, candidates, boxes ? std::span<const float>(boxes, std::size_t{count} * 4) : std::span<const float>(),
        &mv::addon::ai_eyes_json);
    mv::result<mv::addon::media::eyes_outcome> r = mv::err(pack ? status::ok : pack.error());
    if (pack) {
      const std::uint64_t mask =
          boxes ? mv::addon::media::faces_mask_of(*pack, std::span<const float>(boxes, std::size_t{count} * 4))
                : mv::addon::media::kAllFaces;
      r = mv::addon::media::fix_faces(path_utf8, *pack, f, mask);
    }
    // The fix has run (and may have written a file): never "call again". A
    // buffer too short is left empty, its `needed` saying how long it was.
    const std::string note = mv::addon::media::fix_note(f, pack ? status::ok : pack.error(), r);
    if (write_out(note, note_out, cap, needed) != status::ok && note_out && cap > 0) note_out[0] = '\0';
    const std::string written = r ? r->written : std::string();
    if (write_out(written, written_out, written_cap, written_needed) != status::ok && written_out &&
        written_cap > 0) {
      written_out[0] = '\0';
    }
    return status::ok;
  }));
}

MV_API void MV_CALL mv_present_set_busy(uint32_t busy) {
  g_present_busy.store(busy != 0, std::memory_order_relaxed);
}

MV_API void MV_CALL mv_ai_hold_models(uint32_t hold) {
  g_ai_hold_models.store(hold != 0 ? 1u : 0u, std::memory_order_release);
}

MV_API mv_status MV_CALL mv_volume_watch(mv_session_t session, uint32_t enable) {
  return static_cast<mv_status>(mv::abi::guard("mv_volume_watch", [&] {
    MV_REQUIRE(session || !enable, "session is required");
    std::unique_ptr<base_watch> old;
    std::lock_guard lock(g_watch_mutex);
    if (g_watch) {
      g_watch->watcher.stop();
      if (g_watch->session) (void)mv_session_release(g_watch->session);
      old = std::move(g_watch);
    }
    if (!enable) return status::ok;
    auto w = std::make_unique<base_watch>();
    w->session = session;
    (void)mv_session_retain(session);
    if (auto started = w->watcher.start(&on_base_volume, w.get()); !started) {
      (void)mv_session_release(session);
      return started.error();
    }
    g_watch = std::move(w);
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_addon_installed_json(char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_installed_json", [&] {
    auto s = open_store();
    if (!s) return s.error();
    mv::json::writer w;
    w.begin_array();
    for (const mv::addon::installed& i : s->list()) {
      bool loaded = false;
      {
        std::lock_guard lock(g_mutex);
        loaded = g_loaded.count(i.id) != 0;
      }
      w.begin_object();
      w.key("id").string(i.id);
      w.key("name").string(i.name);
      w.key("version").string(i.version);
      w.key("dir").string(i.dir);
      w.key("size").integer(static_cast<std::int64_t>(i.size));
      w.key("state").string(state_name(i.state));
      w.key("why").string(mv::addon::rejection_name(i.why));
      w.key("loaded").boolean(loaded);
      // Milestone H: pieces name their parent ("ai-faces" is part_of "ai").
      w.key("part_of").string(i.m.part_of);
      w.key("installed_size").integer(static_cast<std::int64_t>(i.m.installed_size));
      write_contributions(w, i.m);
      w.end_object();
    }
    w.end_array();
    return write_out(w.str(), out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_slot_addons_json(char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_slot_addons_json", [&] {
    auto s = open_store();
    if (!s) return s.error();
    mv::json::writer w;
    w.begin_array();
    // Manifests only: no file is hashed (issue #402: a later window must not
    // hash the AI pack to find Places). The load verifies the one it loads.
    for (const mv::addon::store::listed& l : s->manifests()) {
      if (!mv::addon::loads_for_slots(l.m)) continue;
      bool loaded = false;
      {
        std::lock_guard lock(g_mutex);
        loaded = g_loaded.count(l.m.id) != 0;
      }
      w.begin_object();
      w.key("id").string(l.m.id);
      w.key("name").string(l.m.name);
      w.key("version").string(l.m.version);
      w.key("description").string(l.m.description);
      w.key("state").string(state_name(l.state));
      w.key("loaded").boolean(loaded);
      w.end_object();
    }
    w.end_array();
    return write_out(w.str(), out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_check_manifest(const void* manifest, uint32_t manifest_len,
                                                 const void* signature, uint32_t signature_len,
                                                 char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_check_manifest", [&] {
    MV_REQUIRE(manifest && manifest_len > 0, "manifest is empty");
    const auto key = mv::addon::pinned_public_key();
    const auto d = mv::addon::check_manifest(
        std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(manifest), manifest_len),
        std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(signature),
                                      signature ? signature_len : 0),
        key, MV_ADDON_HOST_API);
    mv::json::writer w;
    w.begin_object();
    w.key("ok").boolean(d.trusted());
    w.key("why").string(mv::addon::rejection_name(d.why));
    // Nothing unauthenticated is echoed back.
    const bool signed_ok = d.trusted() || d.why == mv::addon::rejection::needs_update ||
                           d.why == mv::addon::rejection::wrong_platform ||
                           d.why == mv::addon::rejection::unsupported_schema;
    if (signed_ok) {
      w.key("id").string(d.m.id);
      w.key("name").string(d.m.name);
      w.key("version").string(d.m.version);
      w.key("installed_size").integer(static_cast<std::int64_t>(d.m.installed_size));
      w.key("archive").begin_object();
      w.key("path").string(d.m.archive.path);
      w.key("sha256").string(d.m.archive.sha256);
      w.key("size").integer(static_cast<std::int64_t>(d.m.archive.size));
      w.end_object();
      // docs/design/25: Settings' line and the card hint come from the manifest.
      w.key("description").string(d.m.description);
      w.key("hint_on").string(d.m.hint_on);
      w.key("hint_text").string(d.m.hint_text);
    }
    w.end_object();
    return write_out(w.str(), out, cap, needed);
  }));
}

// ---- open add-ons (docs/design/25) ---------------------------------------------------

MV_API mv_status MV_CALL mv_open_addon_inspect(const char* package_utf8, char* out, uint32_t cap,
                                               uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_inspect", [&] {
    MV_REQUIRE(package_utf8 && *package_utf8, "package path is empty");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    return write_out(mv::addon::open_inspect_json(*s, package_utf8), out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_open_addon_install(const char* package_utf8,
                                               const char* approved_sha256, char* out,
                                               uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_install", [&] {
    MV_REQUIRE(package_utf8 && *package_utf8, "package path is empty");
    MV_REQUIRE(approved_sha256, "approved_sha256 is null");
    MV_REQUIRE(out && cap >= 1024, "the result buffer is too small to say what happened");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    const status written =
        write_out(mv::addon::open_install_json(*s, package_utf8, approved_sha256), out, cap, needed);
    mv::abi::scripts_store_changed();  // a script add-on starts, an update replaces the old one
    return written;
  }));
}

MV_API mv_status MV_CALL mv_open_addon_list_json(char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_list_json", [&] {
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    return write_out(mv::addon::open_list_json(*s), out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_open_addon_remove(const char* folder) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_remove", [&] {
    MV_REQUIRE(folder && *folder, "folder is empty");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    auto removed = s->remove(folder);
    if (removed) mv::abi::scripts_store_changed();  // its script stops and its commands go
    return removed ? status::ok : removed.error();
  }));
}

MV_API mv_status MV_CALL mv_open_addon_theme_json(const char* addon_id, const char* theme_id,
                                                  char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_theme_json", [&] {
    MV_REQUIRE(addon_id && theme_id, "addon_id and theme_id are required");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    auto theme = s->theme_json(addon_id, theme_id);
    if (!theme) return theme.error();
    return write_out(*theme, out, cap, needed);
  }));
}

// PR 56 (docs/design/25): settings pages and keymap packs.

MV_API mv_status MV_CALL mv_addon_settings_json(const char* addon_id, char* out, uint32_t cap,
                                                uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_settings_json", [&] {
    MV_REQUIRE(addon_id && *addon_id, "addon_id is empty");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    auto first = open_store();
    const std::string page =
        mv::addon::addon_settings_page_json(*s, first ? &*first : nullptr, addon_id);
    if (page.empty()) return status::not_found;
    return write_out(page, out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_setting_set(const char* addon_id, const char* key,
                                              const char* value_json, char* out, uint32_t cap,
                                              uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_setting_set", [&] {
    MV_REQUIRE(addon_id && key && value_json, "addon_id, key and value_json are required");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    auto first = open_store();
    return write_out(mv::addon::addon_setting_set_json(*s, first ? &*first : nullptr, addon_id,
                                                       key, value_json),
                     out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_settings_forget(const char* addon_id) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_settings_forget", [&] {
    MV_REQUIRE(addon_id && *addon_id, "addon_id is empty");
    return mv::addon::addon_settings_forget(addon_id) ? status::ok : status::io;
  }));
}

MV_API mv_status MV_CALL mv_open_addon_keymap_json(const char* addon_id, const char* pack_id,
                                                   char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_open_addon_keymap_json", [&] {
    MV_REQUIRE(addon_id && pack_id, "addon_id and pack_id are required");
    auto s = mv::addon::default_open_store();
    if (!s) return s.error();
    const std::string pack = mv::addon::open_keymap_json(*s, addon_id, pack_id);
    if (pack.empty()) return status::not_found;
    return write_out(pack, out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_sha256_file(const char* path_utf8, char out[65]) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_sha256_file", [&] {
    MV_REQUIRE(path_utf8 && out, "path and out are required");
    const std::string hex = mv::addon::sha256_file(path_utf8);
    if (hex.size() != 64) return status::io;
    std::memcpy(out, hex.c_str(), 65);
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_addon_make_staging(char* out_utf8, uint32_t cap) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_make_staging", [&] {
    auto s = open_store();
    if (!s) return s.error();
    auto dir = s->make_staging();
    if (!dir) return dir.error();
    return write_out(*dir, out_utf8, cap, nullptr);
  }));
}

MV_API mv_status MV_CALL mv_addon_install(const char* staged_dir_utf8) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_install", [&] {
    MV_REQUIRE(staged_dir_utf8, "staged_dir is required");
    auto s = open_store();
    if (!s) return s.error();
    auto installed = s->install(staged_dir_utf8);
    return installed ? status::ok : installed.error();
  }));
}

MV_API mv_status MV_CALL mv_addon_family_usage(const char* family, uint64_t* out_used,
                                               uint64_t* out_ceiling) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_family_usage", [&] {
    MV_REQUIRE(family && out_used && out_ceiling, "bad arguments");
    auto s = open_store();
    if (!s) return s.error();
    const auto room = s->family_usage(family);
    *out_used = room.used;
    *out_ceiling = room.ceiling;
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_addon_commands_json(char* out, uint32_t cap, uint32_t* needed) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_commands_json", [&] {
    mv::json::writer w;
    w.begin_array();
    {
      std::lock_guard lock(g_mutex);
      for (const auto& [id, entry] : g_loaded) {
        if (!entry.addon) continue;
        const mv::addon::manifest& m = entry.addon->info().m;
        for (const mv::addon::manifest_command& c : m.commands) {
          w.begin_object();
          w.key("addon").string(m.id);
          w.key("id").string(c.id);
          w.key("name").string(c.name);
          w.key("windows").string(c.windows);
          w.key("mac").string(c.mac);
          w.key("modes").string(c.modes);
          w.key("payload").string(c.payload);
          w.end_object();
        }
      }
    }
    w.end_array();
    return write_out(w.str(), out, cap, needed);
  }));
}

MV_API mv_status MV_CALL mv_addon_unload(const char* id) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_unload", [&] {
    MV_REQUIRE(id, "id is required");
    loaded_entry gone;
    {
      std::lock_guard lock(g_mutex);
      auto it = g_loaded.find(id);
      if (it == g_loaded.end()) return status::ok;
      gone = std::move(it->second);
      g_loaded.erase(it);
    }
    // #398: the AI pack's index stops serving other add-ons' locations_of_index
    // first; a walk in flight stops at its next row, and none is inside the
    // pack when its library goes.
    if (std::string_view(id) == "ai") {
      mv::addon::catalogue::set_provider({});  // nothing calls into the pack's phone entries from here
      mv::addon::retract_index_locations();
      mv::addon::retract_sensitive();  // #833: returns once no call is inside the pack
      mv::addon::wait_index_locations_idle();
    }
    gone.addon.reset();  // shutdown, then unload; outside the lock
    if (gone.session) (void)mv_session_release(gone.session);
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_addon_quit(void) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_quit", [&] {
    std::map<std::string, loaded_entry> all;
    {
      std::lock_guard lock(g_mutex);
      all.swap(g_loaded);  // static destruction finds nothing left to join
    }
    // #398: no index walk starts now; one in flight stops at its next row.
    // Not waited on: the pack is abandoned, never unmapped.
    mv::addon::retract_index_locations();
    mv::addon::retract_sensitive();
    // Phone access's link no longer calls the pack (host table catalogue_*).
    mv::addon::catalogue::set_provider({});
    for (auto& [id, entry] : all) {
      // The entry's session stays retained: a pack left running still posts.
      const bool ai_family = id == "ai" || id.rfind("ai-", 0) == 0;
      if (ai_family) {
        mv::addon::abandon_for_exit(std::move(entry.addon));
      } else {
        mv::addon::stop_for_exit(std::move(entry.addon));
      }
    }
    return status::ok;
  }));
}

MV_API mv_status MV_CALL mv_addon_quit_wait(uint32_t timeout_ms) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_quit_wait", [&] {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    return mv::addon::wait_stopped_for_exit(deadline) ? status::ok : status::timeout;
  }));
}

MV_API mv_status MV_CALL mv_addon_remove(const char* id, uint32_t keep_data) {
  (void)mv_addon_unload(id);
  return static_cast<mv_status>(mv::abi::guard("mv_addon_remove", [&] {
    MV_REQUIRE(id, "id is required");
    auto s = open_store();
    if (!s) return s.error();
    // keep_data 2: a reinstall (removed to install again at once): kept, and
    // nothing it set up outside the app is undone (a host keeps running).
    if (keep_data != 2) mv::addon::tell_removed(*s, id, keep_data != 0);
    if (keep_data == 0) mv::addon::forget_outside_data(*s, id);
    auto removed = s->remove(id, keep_data != 0);
    return removed ? status::ok : removed.error();
  }));
}

}  // extern "C"

namespace {

// How a process loads an add-on (docs/design/18 "One host process").
enum class load_door {
  host,    // mv_addon_load: the window that hosts the add-ons; the first load sweeps the store
  reader,  // mv_addon_load_reader: the AI pack's read-only door, in a later window
  guest,   // mv_addon_load_guest: the add-on's own entry in a later window (issue #402)
};

// mv_addon_load, mv_addon_load_reader and mv_addon_load_guest. A reader or a
// guest is a window whose process does not host the add-ons: it leaves the
// store alone (never sweeps it: the host window may be installing into it).
mv::status load_addon(mv_session_t session, const char* id, const char* interface_id,
                      const void** out_interface, char* out_chrome_utf8, uint32_t chrome_cap,
                      load_door door) {
  const bool reader = door == load_door::reader;
  MV_REQUIRE(session && id && interface_id && out_interface, "bad arguments");
  std::lock_guard lock(g_mutex);
  auto it = g_loaded.find(id);
  // A process loads an add-on one way: the host's writer or a reader.
  MV_REQUIRE(it == g_loaded.end() || it->second.reader == reader, "loaded the other way in this process");
  if (it == g_loaded.end()) {
    auto s = open_store();
    if (!s) return s.error();
    // Once per process, at the first load: a later load (after an install)
    // must not sweep .staging while the chrome is downloading into it. A
    // reader never sweeps: the host window may be installing into it.
    static bool cleaned = false;  // guarded by g_mutex
    if (!cleaned && door == load_door::host) {
      s->startup_cleanup();
      cleaned = true;
    }
    mv::addon::host_services svc;
    svc.capture = &capture_info;
    svc.tag_facts = &tag_facts;
    svc.read_cues = &read_cues;
    svc.thumbnail = &thumbnail;
    svc.should_yield = [] { return g_present_busy.load(std::memory_order_relaxed); };
    svc.post = [session](const mv_addon_event& e) {
      mv_completion c{};
      c.kind = MV_COMPLETION_ADDON;
      c.status = e.status;
      c.job_id = e.id;
      c.generation = e.kind;
      c.payload = e.payload;
      mv::abi::push_addon_completion(session, c);
    };
    // Host table v3 (docs/design/25 PR 59): a file's coordinates, from #291's
    // meta_cache.db (the folder's tag pass may have read it already; a miss is
    // one bounded read, stored for next time).
    svc.location = [](const std::string& path) -> std::optional<mv_addon_location> {
      auto row = mv::meta::cached_or_read(mv::meta::default_meta_cache(), path);
      if (!row || !row->facts.where) return std::nullopt;
      const mv::meta::geo_point* fix = &*row->facts.where;
      mv_addon_location l{};
      l.has = MV_ADDON_LOCATION_HAS;
      if (row->facts.has_route) l.has |= MV_ADDON_LOCATION_ROUTE;  // #606: route_of has the rest
      l.lat = fix->lat;
      l.lon = fix->lon;
      if (fix->altitude) {
        l.has_altitude = 1;
        l.altitude_m = *fix->altitude;
      }
      return l;
    };
    if (auto lib = mv::io::default_library_dir()) svc.default_library = *lib;
    // Host table v2 (Milestone H): pixels from the viewer's own decoders.
    svc.still_rgb = &mv::addon::media::decode_still;
    svc.open_sampler = &mv::addon::media::open_sampler;
    svc.video_frame = &mv::addon::media::video_frame;
    svc.moment_thumbnail = &mv::addon::media::moment_thumbnail;
    svc.open_audio = &mv::addon::media::open_audio;
    svc.thumbnail_jpeg = &mv::addon::media::thumbnail_jpeg;
    svc.store_thumbnail_jpeg = &mv::addon::media::store_thumbnail_jpeg;
    svc.document_text = &mv::addon::media::document_text;  // #354
    svc.open_sound = &mv::addon::media::open_sound;                  // #297
    svc.open_sound_writer = &mv::addon::media::open_sound_writer;  // #297
    svc.open_frames = &mv::addon::media::open_frames;            // #297 slice 5
    svc.open_clip_writer = &mv::addon::media::open_clip_writer;  // #297 slice 5
    svc.full_still = &mv::addon::media::full_still;    // #297 slice 3
    svc.write_still = &mv::addon::media::write_still;  // #297 slice 3
    svc.route = &mv::addon::media::route;              // #606
    svc.still_mask = &mv::addon::media::still_mask;    // slice 7: the Remove brush
    svc.still_faces = &mv::addon::ai_faces_json;       // edit-refresh S10: Restore faces
    svc.still_extend = &mv::addon::media::still_extend;  // edit-refresh S6: Extend's frame
    svc.jpeg_shrink = &mv::addon::media::jpeg_shrink;     // the phone's catalogue
    svc.jpeg_face_crop = &mv::addon::media::jpeg_face_crop;  // its People covers
    svc.face_hints = &mv::addon::media::face_hints;          // People: faces the camera marked
    svc.jpeg_sensitive_blur = &mv::image::blur_thumb_jpeg;  // #833: blurred tiles in shared packs
    svc.still_as_shot = &mv::addon::media::as_shot_still;           // Enhance's merge tools
    svc.still_scene_linear = &mv::addon::media::scene_linear_still;
    svc.tag_values = &mv::addon::media::tag_values;
    svc.write_merged = &mv::addon::media::write_merged;
    svc.thumbnail_make = &mv::addon::media::make_thumbnail_jpeg;
    if (std::string_view(id) == "ai" && door == load_door::host) {
      svc.ai_hold_models = g_ai_hold_models.exchange(0, std::memory_order_acq_rel) != 0;
    }
    // #832 S3, Clear-out: the Recycle Bin, refused where there is none, and a
    // paired server's file into its folder's trash; each one put back.
    svc.trash_item = [](const std::string& key) -> mv::result<mv::addon::host_services::trashed> {
      mv::addon::host_services::trashed out;
      if (mv::remote::is_key(key)) {
        mv::remote::library* lib = mv::remote::library::shared();
        if (!lib) return mv::err(mv::status::not_found);
        auto r = lib->remove(key);
        if (!r) return mv::err(r.error());
        out.at = *r;
        return out;
      }
      // Gone already: said so, not "could not be moved".
      if (auto st = mv::io::stat_path(key); !st && st.error() == mv::status::not_found) {
        return mv::err(mv::status::not_found);
      }
      auto r = mv::io::recycle_file(key, &out.at);
      if (!r) return mv::err(r.error());
      out.refused = *r == mv::io::recycle_outcome::refused_no_recycle_bin;
      return out;
    };
    svc.put_back_item = [](const std::string& key, const std::string& at) -> mv::result<bool> {
      if (mv::remote::is_key(key)) {
        mv::remote::library* lib = mv::remote::library::shared();
        if (!lib) return mv::err(mv::status::not_found);
        return lib->restore(key, at);
      }
      return mv::io::put_back_recycled(at, key);
    };
    // Find duplicates (PR 54): the Recycle Bin, refused where there is none.
    svc.recycle = [](const std::string& path) -> mv::result<bool> {
      auto r = mv::io::recycle_file(path);
      if (!r) return mv::err(r.error());
      return *r == mv::io::recycle_outcome::recycled;
    };
    auto loaded = mv::addon::loaded_addon::load(*s, id, std::move(svc),
                                                reader ? MV_AI_READER_ENTRY_SYMBOL : MV_ADDON_ENTRY_SYMBOL);
    if (!loaded) {
      // Why a library that verified would not load, for the person (no path).
      const std::string& why = mv::addon::shared_library::last_error();
      if (loaded.error() == mv::status::io && !why.empty()) {
        mv::abi::set_last_error(mv::abi::current_correlation_id(), why.c_str());
      }
      return loaded.error();
    }
    (void)mv_session_retain(session);
    it = g_loaded.emplace(id, loaded_entry{std::move(*loaded), session, reader}).first;
    // #398: while the AI pack is loaded (the writer or a reader: both read
    // index.db), its index's coordinates serve every add-on's
    // locations_of_index (Places' place: over the whole index).
    if (std::string_view(id) == "ai") {
      const auto* ai = static_cast<const mv_ai_api*>(it->second.addon->query(MV_AI_INTERFACE));
      mv::addon::publish_index_locations(mv::addon::ai_index_locations(ai));
      mv::addon::publish_sensitive(mv::addon::ai_sensitive(ai));  // #833: what the tiles blur
      mv::addon::publish_ai_eyes(mv::addon::ai_eyes(ai));  // edit-adjust slice 6
      mv::addon::publish_ai_faces(mv::addon::ai_faces(ai));  // edit-refresh S10: Restore faces
      mv::addon::publish_ai_person_faces(mv::addon::ai_person_faces(ai));  // Faces donors (2026-11-07)
      mv::addon::publish_ai_same_size(mv::addon::ai_same_size(ai));  // albums: a moved file
      mv::addon::publish_ai_suggestions(mv::addon::ai_suggestions(ai));  // suggested albums
      // The phone's catalogue for the Phone access add-on (host table catalogue_*,
      // docs/plans/phone-access-addon.md §2): the writer only.
      if (!reader) mv::addon::catalogue::set_provider(mv::addon::catalogue::from_ai(ai));
    }
  }
  const void* iface = it->second.addon->query(interface_id);
  if (!iface) return status::unsupported_format;
  *out_interface = iface;
  if (out_chrome_utf8 && chrome_cap > 0) {
    const auto& info = it->second.addon->info();
    const std::string chrome =
        mv::io::join_path(info.dir, mv::io::native_relative(info.m.chrome));
    if (write_out(chrome, out_chrome_utf8, chrome_cap, nullptr) != status::ok) {
      return status::invalid_arg;
    }
  }
  return status::ok;
}

}  // namespace

extern "C" {

MV_API mv_status MV_CALL mv_addon_load(mv_session_t session, const char* id,
                                       const char* interface_id, const void** out_interface,
                                       char* out_chrome_utf8, uint32_t chrome_cap) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_load", [&] {
    return load_addon(session, id, interface_id, out_interface, out_chrome_utf8, chrome_cap, load_door::host);
  }));
}

MV_API mv_status MV_CALL mv_addon_load_reader(mv_session_t session, const char* id,
                                              const char* interface_id, const void** out_interface,
                                              char* out_chrome_utf8, uint32_t chrome_cap) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_load_reader", [&] {
    return load_addon(session, id, interface_id, out_interface, out_chrome_utf8, chrome_cap, load_door::reader);
  }));
}

MV_API mv_status MV_CALL mv_addon_load_guest(mv_session_t session, const char* id,
                                             const char* interface_id, const void** out_interface,
                                             char* out_chrome_utf8, uint32_t chrome_cap) {
  return static_cast<mv_status>(mv::abi::guard("mv_addon_load_guest", [&] {
    return load_addon(session, id, interface_id, out_interface, out_chrome_utf8, chrome_cap, load_door::guest);
  }));
}

}  // extern "C"
