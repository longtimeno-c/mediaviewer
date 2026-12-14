// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// mv_mobile_albums_* (mv_mobile_albums.h; docs/plans/albums.md §7): the phone's collections over
// src/album, with the desktop's verbs and JSON (src/abi/album_abi.cpp). Never writes, moves or
// renames a media file; the only file written is the store the caller names. Portable (D9).
#include "mobile/mv_mobile_albums.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "album/album.h"
#include "album/store.h"
#include "core/json.h"

namespace {

namespace album = mv::album;
using mv::status;

constexpr std::string_view kPhotos = "photos:";
constexpr std::string_view kRemote = "remote:";

std::mutex g_m;
std::map<std::string, std::shared_ptr<album::store>> g_stores;  // under g_m; by file
std::atomic<std::uint64_t> g_gen{0};

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// The store for `file`, loaded on first use. An unreadable or other-format file leaves it
// read-only (store::load), which every edit then says.
// Shared, so a Forget on another thread never pulls it from under a call in progress.
std::shared_ptr<album::store> store_for(const std::string& file) {
  std::lock_guard lock(g_m);
  auto& slot = g_stores[file];
  if (!slot) {
    slot = std::make_shared<album::store>(file);
    (void)slot->load();
  }
  return slot;
}

bool hex16(std::string_view s) {
  if (s.size() != 16) return false;
  for (const char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// An item name (the viewer's) as a reference. The phone measures nothing: a server's publisher
// fills in sizes, capture times and fingerprints (album::fill_ref, docs/plans/albums.md §3.4).
std::optional<album::item_ref> ref_of(std::string_view name) {
  album::item_ref r;
  if (name.substr(0, kPhotos.size()) == kPhotos) {
    r.src = album::source::photos;
    r.path = std::string(name.substr(kPhotos.size()));
    if (r.path.empty()) return std::nullopt;
    return r;
  }
  if (name.substr(0, kRemote.size()) == kRemote) {
    // remote:<server>/<root>/<rel>
    const std::string_view rest = name.substr(kRemote.size());
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos || !hex16(rest.substr(0, slash))) return std::nullopt;
    r.src = album::source::server;
    r.library = std::string(rest.substr(0, slash));
    r.path = std::string(rest.substr(slash + 1));
    const auto parts = album::split_server_path(r.path);
    if (!parts || !hex16(parts->first) || r.path.back() == '/') return std::nullopt;
    for (std::size_t at = 0; at <= parts->second.size();) {
      const auto next = std::min(parts->second.find('/', at), parts->second.size());
      const std::string_view seg = std::string_view(parts->second).substr(at, next - at);
      if (seg.empty() || seg == "." || seg == "..") return std::nullopt;
      at = next + 1;
    }
    return r;
  }
  return std::nullopt;  // a file on the phone: none to refer to
}

std::string openable(const album::item_ref& r) {
  switch (r.src) {
    case album::source::photos: return std::string(kPhotos) + r.path;
    case album::source::server: return std::string(kRemote) + r.library + "/" + r.path;
    case album::source::file: break;
  }
  return r.path;
}

std::string display_name(const std::string& path) {
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<std::string> strings_of(const mv::json::value* v) {
  std::vector<std::string> out;
  if (!v || v->k != mv::json::kind::array) return out;
  for (const auto& s : v->a) {
    if (s.k == mv::json::kind::string) out.push_back(s.s);
  }
  return out;
}

// A suggestion as a producer writes it (the desktop's shape). Items only when keeping.
std::optional<album::suggestion> suggestion_of(const mv::json::value* v, bool with_items) {
  if (!v || v->k != mv::json::kind::object) return std::nullopt;
  const std::string* k = v->str("kind");
  const auto kd = k ? album::kind_of(*k) : std::nullopt;
  if (!kd || *kd == album::kind::album) return std::nullopt;
  album::suggestion s;
  s.kind = *kd;
  s.first = static_cast<album::day_key>(v->integer("first").value_or(0));
  s.last = static_cast<album::day_key>(v->integer("last").value_or(0));
  if (const std::string* p = v->str("place")) s.place = *p;
  s.people = strings_of(v->find("people"));
  if (const std::string* n = v->str("name")) s.name = *n;
  if (with_items) {
    for (const std::string& p : strings_of(v->find("items"))) {
      auto r = ref_of(p);
      if (!r) return std::nullopt;
      s.items.push_back(std::move(*r));
    }
    s.cover = static_cast<std::size_t>(std::max<std::int64_t>(0, v->integer("cover").value_or(0)));
  }
  return s;
}

std::string list_json(const album::state& s, bool read_only) {
  mv::json::writer w;
  w.begin_object().key("albums").begin_array();
  for (const album::collection* a : album::live(s)) {
    const album::entry* c = album::cover_of(*a);
    w.begin_object()
        .key("id").string(a->id)
        .key("name").string(a->name.v)
        .key("count").integer(static_cast<std::int64_t>(album::ordered(*a).size()))
        .key("cover").string(c ? openable(c->ref) : std::string())
        .key("cover_entry").string(c ? c->id : std::string())
        .key("kind").string(album::kind_name(a->kind))
        .key("origin").string(a->origin == album::origin::app ? "app" : "owner")
        .key("first").integer(a->first)
        .key("last").integer(a->last)
        .key("place").string(a->place)
        .key("pinned").boolean(a->pinned.v)
        .end_object();
  }
  w.end_array().key("deleted").begin_array();
  for (const album::collection* a : album::deleted(s)) {
    w.begin_object()
        .key("id").string(a->id)
        .key("name").string(a->name.v)
        .key("count").integer(static_cast<std::int64_t>(album::ordered(*a).size()))
        .end_object();
  }
  w.end_array().key("read_only").boolean(read_only).end_object();
  return w.take();
}

int32_t code_of(status s) {
  switch (s) {
    case status::ok: return MV_ALBUMS_OK;
    case status::invalid_arg: return MV_ALBUMS_INVALID;
    case status::permission_denied: return MV_ALBUMS_READ_ONLY;
    case status::io: return MV_ALBUMS_IO;
    default: return MV_ALBUMS_INTERNAL;
  }
}

int32_t answer(std::string text, char** out) {
  char* copy = static_cast<char*>(std::malloc(text.size() + 1));
  if (!copy) return MV_ALBUMS_INTERNAL;
  std::memcpy(copy, text.c_str(), text.size() + 1);
  *out = copy;
  return MV_ALBUMS_OK;
}

int32_t call(album::store& st, const mv::json::value& req, char** out) {
  const std::string* verb = req.str("do");
  if (!verb) return MV_ALBUMS_INVALID;
  const std::string id = req.str("id") ? *req.str("id") : std::string();

  if (*verb == "list") {
    std::string text;
    const bool ro = st.read_only();
    st.read([&](const album::state& s) { text = list_json(s, ro); });
    return answer(std::move(text), out);
  }
  if (*verb == "items") {
    bool found = false;
    mv::json::writer w;
    st.read([&](const album::state& s) {
      const album::collection* a = album::find(s, id);
      if (!a) return;
      found = true;
      const album::entry* c = album::cover_of(*a);
      w.begin_object().key("id").string(a->id).key("name").string(a->name.v);
      w.key("cover").string(c ? c->id : std::string()).key("items").begin_array();
      for (const album::entry* e : album::ordered(*a)) {
        // The phone has no files of its own: every item is checked against its catalogue there.
        w.begin_object()
            .key("entry").string(e->id)
            .key("path").string(openable(e->ref))
            .key("name").string(display_name(e->ref.path))
            .key("state").string("remote")
            .end_object();
      }
      w.end_array().key("missing").integer(0).end_object();
    });
    if (!found) return MV_ALBUMS_INVALID;
    return answer(w.take(), out);
  }
  if (*verb == "containing") {
    const std::string* path = req.str("path");
    const auto ref = path ? ref_of(*path) : std::nullopt;
    if (!ref) return MV_ALBUMS_INVALID;
    mv::json::writer w;
    w.begin_object().key("albums").begin_array();
    st.read([&](const album::state& s) {
      for (const album::collection* a : album::live(s)) {
        for (const album::entry* e : album::ordered(*a)) {
          if (e->ref.src == ref->src && e->ref.library == ref->library && e->ref.path == ref->path) {
            w.string(a->id);
            break;
          }
        }
      }
    });
    w.end_array().end_object();
    return answer(w.take(), out);
  }
  if (*verb == "pending") {
    const mv::json::value* list = req.find("suggestions");
    if (!list || list->k != mv::json::kind::array) return MV_ALBUMS_INVALID;
    std::vector<album::suggestion> offered;
    for (const auto& v : list->a) {
      auto sg = suggestion_of(&v, false);
      if (!sg) return MV_ALBUMS_INVALID;
      offered.push_back(std::move(*sg));
    }
    mv::json::writer w;
    w.begin_object().key("ids").begin_array();
    for (const auto& sg : offered) w.string(album::suggestion_id(sg));
    w.end_array().key("pending").begin_array();
    st.read([&](const album::state& s) {
      for (std::size_t i = 0; i < offered.size(); ++i) {
        if (!album::find(s, album::suggestion_id(offered[i]))) w.integer(static_cast<std::int64_t>(i));
      }
    });
    w.end_array().end_object();
    return answer(w.take(), out);
  }

  // Edits.
  std::vector<album::item_ref> refs;
  for (const std::string& p : strings_of(req.find("items"))) {
    auto r = ref_of(p);
    if (!r) return MV_ALBUMS_INVALID;
    refs.push_back(std::move(*r));
  }
  const std::string name = req.str("name") ? *req.str("name") : std::string();
  std::string made;
  std::vector<std::string> entries;
  mv::expected r;
  if (*verb == "create") {
    r = st.edit(now_ms(), [&](album::editor& e) {
      made = e.create(name);
      if (made.empty()) return false;
      if (!refs.empty()) entries = e.add(made, refs);
      return refs.empty() || !entries.empty();
    });
  } else if (*verb == "rename") {
    r = st.edit(now_ms(), [&](album::editor& e) { return e.rename(id, name); });
  } else if (*verb == "delete") {
    r = st.edit(now_ms(), [&](album::editor& e) { return e.remove_album(id); });
  } else if (*verb == "restore") {
    r = st.edit(now_ms(), [&](album::editor& e) { return e.restore_album(id); });
  } else if (*verb == "add") {
    if (refs.empty()) return MV_ALBUMS_INVALID;
    r = st.edit(now_ms(), [&](album::editor& e) {
      entries = e.add(id, refs);
      return !entries.empty();
    });
  } else if (*verb == "remove") {
    const auto ids = strings_of(req.find("entries"));
    if (ids.empty()) return MV_ALBUMS_INVALID;
    r = st.edit(now_ms(), [&](album::editor& e) { return e.remove(id, ids); });
  } else if (*verb == "move") {
    const std::string* entry = req.str("entry");
    const std::string* before = req.str("before");
    if (!entry) return MV_ALBUMS_INVALID;
    r = st.edit(now_ms(), [&](album::editor& e) { return e.move(id, *entry, before ? *before : ""); });
  } else if (*verb == "cover") {
    const std::string* entry = req.str("entry");
    r = st.edit(now_ms(), [&](album::editor& e) { return e.set_cover(id, entry ? *entry : ""); });
  } else if (*verb == "pin") {
    const auto pinned = req.boolean("pinned");
    if (!pinned) return MV_ALBUMS_INVALID;
    r = st.edit(now_ms(), [&](album::editor& e) { return e.set_pinned(id, *pinned); });
  } else if (*verb == "order") {
    const std::string* before = req.str("before");
    r = st.edit(now_ms(), [&](album::editor& e) { return e.move_collection(id, before ? *before : ""); });
  } else if (*verb == "keep" || *verb == "dismiss") {
    const bool keeping = *verb == "keep";
    auto sg = suggestion_of(req.find("suggestion"), keeping);
    if (!sg) return MV_ALBUMS_INVALID;
    r = st.edit(now_ms(), [&](album::editor& e) {
      if (!keeping) return e.dismiss(*sg);
      made = e.keep(*sg);
      return !made.empty();
    });
  } else {
    return MV_ALBUMS_INVALID;
  }
  if (!r) return code_of(r.error());
  g_gen.fetch_add(1, std::memory_order_acq_rel);
  mv::json::writer w;
  w.begin_object();
  if (!made.empty()) w.key("id").string(made);
  if (!entries.empty()) {
    w.key("entries").begin_array();
    for (const auto& e : entries) w.string(e);
    w.end_array();
  }
  w.end_object();
  return answer(w.take(), out);
}

}  // namespace

extern "C" {

int32_t mv_mobile_albums_call(const char* store_file, const char* request_json, char** out_json) {
  if (!out_json) return MV_ALBUMS_INVALID;
  *out_json = nullptr;
  if (!store_file || !*store_file || !request_json) return MV_ALBUMS_INVALID;
  try {
    const auto req = mv::json::parse(request_json, 8);
    if (!req || req->k != mv::json::kind::object) return MV_ALBUMS_INVALID;
    const auto st = store_for(store_file);
    return call(*st, *req, out_json);
  } catch (...) {
    return MV_ALBUMS_INTERNAL;
  }
}

void mv_mobile_albums_free(char* json) { std::free(json); }

uint64_t mv_mobile_albums_generation(void) { return g_gen.load(std::memory_order_acquire); }

int32_t mv_mobile_albums_forget(const char* store_file) {
  if (!store_file || !*store_file) return MV_ALBUMS_INVALID;
  try {
    std::lock_guard lock(g_m);
    g_stores.erase(store_file);
    std::error_code ec;
    const std::string file(store_file);
    std::filesystem::remove(std::filesystem::path(std::u8string(file.begin(), file.end())), ec);
    g_gen.fetch_add(1, std::memory_order_acq_rel);
    return ec ? MV_ALBUMS_IO : MV_ALBUMS_OK;
  } catch (...) {
    return MV_ALBUMS_INTERNAL;
  }
}

}  // extern "C"
