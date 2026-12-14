// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// mv_albums_* (mediaviewer.h 0.48; docs/plans/albums.md): this computer's albums, over
// src/album. Never writes, moves or renames a media file; the only file written is the album
// file in io::albums_dir().
#include <mediaviewer/mediaviewer.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>

#include "addon/index_locations.h"
#include "album/album.h"
#include "album/store.h"
#include "core/json.h"
#include "io/paths.h"

namespace {

using mv::status;
namespace album = mv::album;
namespace fs = std::filesystem;

constexpr std::string_view kPhotos = "photos:";
constexpr std::string_view kRemote = "remote:";

// Not abi/guard.h: the Mac host compiles this file without the rest of the ABI (abi.cpp's
// last-error table), so the guard is local. Nothing here throws by design; an allocation can.
template <typename Fn>
status safe(Fn&& fn) noexcept {
  try {
    return fn();
  } catch (const std::bad_alloc&) {
    return status::out_of_memory;
  } catch (...) {
    return status::internal;
  }
}

std::mutex g_m;
std::unique_ptr<album::store> g_store;
std::atomic<std::uint64_t> g_gen{0};

fs::path fs_path(const std::string& s) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// The store, loaded on first use. nullptr when there is no data folder.
album::store* local_store() {
  std::lock_guard lock(g_m);
  if (!g_store) {
    auto dir = mv::io::albums_dir();
    if (!dir) return nullptr;
    g_store = std::make_unique<album::store>(*dir + "/albums.json");
    (void)g_store->load();  // an unreadable file leaves it read-only; list says so
  }
  return g_store.get();
}

void bump() { g_gen.fetch_add(1, std::memory_order_acq_rel); }

// An openable path (the viewer's) as a reference: a file is measured and fingerprinted here.
std::optional<album::item_ref> ref_of(const std::string& path) {
  album::item_ref r;
  if (path.empty()) return std::nullopt;
  if (path.rfind(kPhotos, 0) == 0) {
    r.src = album::source::photos;
    r.path = path.substr(kPhotos.size());
    return r.path.empty() ? std::nullopt : std::optional(r);
  }
  if (path.rfind(kRemote, 0) == 0) {
    // remote:<server>/<root>/<rel>
    const std::string rest = path.substr(kRemote.size());
    const auto slash = rest.find('/');
    if (slash == std::string::npos) return std::nullopt;
    r.src = album::source::server;
    r.library = rest.substr(0, slash);
    r.path = rest.substr(slash + 1);
    if (!album::split_server_path(r.path) || r.path.back() == '/') return std::nullopt;
    return r;
  }
  std::error_code ec;
  const auto p = fs_path(path);
  if (!fs::is_regular_file(p, ec)) return std::nullopt;
  r.src = album::source::file;
  r.path = path;
  r.size = static_cast<std::uint64_t>(fs::file_size(p, ec));
  r.print = album::fingerprint_file(path);
  return r;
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
  const auto slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

album::resolver file_resolver() {
  album::resolver r;
  r.size_of = [](const std::string& path) -> std::optional<std::uint64_t> {
    std::error_code ec;
    const auto p = fs_path(path);
    if (!fs::is_regular_file(p, ec)) return std::nullopt;
    const auto n = fs::file_size(p, ec);
    if (ec) return std::nullopt;
    return static_cast<std::uint64_t>(n);
  };
  r.print_of = [](const std::string& path) { return album::fingerprint_file(path); };
  r.same_size = [](std::uint64_t size) {
    std::vector<album::candidate> out;
    auto text = mv::addon::ai_same_size_json(size);  // not_found without Local search: none
    if (!text) return out;
    const auto doc = mv::json::parse(*text, 8);
    const mv::json::value* files = doc ? doc->find("files") : nullptr;
    if (!files || files->k != mv::json::kind::array) return out;
    for (const auto& f : files->a) {
      const std::string* p = f.str("path");
      if (!p) continue;
      out.push_back({*p, size, f.integer("taken").value_or(0)});
    }
    return out;
  };
  return r;
}

std::vector<std::string> strings_of(const mv::json::value* v) {
  std::vector<std::string> out;
  if (!v || v->k != mv::json::kind::array) return out;
  for (const auto& s : v->a) {
    if (s.k == mv::json::kind::string) out.push_back(s.s);
  }
  return out;
}

status write_out(const std::string& text, char* out, uint32_t cap, uint32_t* needed) {
  const auto need = static_cast<uint32_t>(text.size() + 1);
  if (needed) *needed = need;
  if (!out || cap < need) return status::invalid_arg;
  std::memcpy(out, text.c_str(), need);
  return status::ok;
}

// A change was made: never ask the caller to retry it for a short buffer.
status write_done(const std::string& text, char* out, uint32_t cap, uint32_t* needed) {
  const auto need = static_cast<uint32_t>(text.size() + 1);
  if (needed) *needed = need;
  if (out && cap > 0) {
    const uint32_t n = std::min(cap - 1, need - 1);
    std::memcpy(out, text.data(), n);
    out[n] = '\0';
  }
  return status::ok;
}

// A suggestion as the chromes write it: {"kind","first","last","place","people":[..],"name",
// "items":[openable paths],"cover":index}. Items are measured here (file reads) when wanted.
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

const char* presence_name(album::presence p) {
  switch (p) {
    case album::presence::here: return "here";
    case album::presence::moved: return "moved";
    case album::presence::missing: return "missing";
    case album::presence::remote: return "remote";
  }
  return "missing";
}

status items(album::store& st, const std::string& id, char* out, uint32_t cap, uint32_t* needed) {
  // Snapshot under the lock, resolve (file reads) outside it, then repoint what moved.
  std::vector<album::entry> list;
  std::string name;
  bool found = false;
  st.read([&](const album::state& s) {
    if (const album::collection* a = album::find(s, id)) {
      found = true;
      name = a->name.v;
      for (const album::entry* e : album::ordered(*a)) list.push_back(*e);
    }
  });
  if (!found) return status::invalid_arg;
  const album::resolver r = file_resolver();
  std::vector<std::pair<std::string, std::string>> moved;  // entry, new path
  mv::json::writer w;
  w.begin_object().key("id").string(id).key("name").string(name).key("items").begin_array();
  std::int64_t missing = 0;
  for (const album::entry& e : list) {
    const album::resolved where = album::resolve(e.ref, r);
    std::string path = where.where == album::presence::remote ? openable(e.ref) : where.path;
    if (where.where == album::presence::missing) {
      ++missing;
      path = e.ref.path;  // the last known path, for the row's name and tooltip
    }
    if (where.where == album::presence::moved) moved.emplace_back(e.id, where.path);
    w.begin_object()
        .key("entry").string(e.id)
        .key("path").string(path)
        .key("name").string(display_name(e.ref.src == album::source::file ? path : e.ref.path))
        .key("state").string(presence_name(where.where))
        .end_object();
  }
  w.end_array().key("missing").integer(missing).end_object();
  if (!moved.empty()) {
    (void)st.touch([&](album::state& s) {
      auto it = s.collections.find(id);
      if (it == s.collections.end()) return false;
      for (const auto& [eid, path] : moved) {
        if (auto e = it->second.entries.find(eid); e != it->second.entries.end()) album::repoint(e->second, path);
      }
      return true;
    });
    bump();
  }
  return write_out(w.str(), out, cap, needed);
}

}  // namespace

extern "C" {

MV_API mv_status MV_CALL mv_albums_call(const char* request_json_utf8, char* out_utf8, uint32_t cap,
                                        uint32_t* needed) {
  return static_cast<mv_status>(safe([&]() -> status {
    if (!request_json_utf8) return status::invalid_arg;
    const auto req = mv::json::parse(request_json_utf8, 8);
    if (!req || req->k != mv::json::kind::object) return status::invalid_arg;
    const std::string* verb = req->str("do");
    if (!verb) return status::invalid_arg;
    album::store* st = local_store();
    if (!st) return status::io;
    const std::string id = req->str("id") ? *req->str("id") : std::string();

    if (*verb == "list") {
      std::string text;
      const bool ro = st->read_only();
      st->read([&](const album::state& s) { text = list_json(s, ro); });
      return write_out(text, out_utf8, cap, needed);
    }
    if (*verb == "items") return items(*st, id, out_utf8, cap, needed);
    if (*verb == "pending") {
      // Which of a producer's suggestions are not answered yet, with each one's stable id.
      const mv::json::value* list = req->find("suggestions");
      if (!list || list->k != mv::json::kind::array) return status::invalid_arg;
      std::vector<album::suggestion> offered;
      for (const auto& v : list->a) {
        auto sg = suggestion_of(&v, false);
        if (!sg) return status::invalid_arg;
        offered.push_back(std::move(*sg));
      }
      mv::json::writer w;
      w.begin_object().key("ids").begin_array();
      for (const auto& sg : offered) w.string(album::suggestion_id(sg));
      w.end_array().key("pending").begin_array();
      st->read([&](const album::state& s) {
        for (std::size_t i = 0; i < offered.size(); ++i) {
          if (!album::find(s, album::suggestion_id(offered[i]))) w.integer(static_cast<std::int64_t>(i));
        }
      });
      w.end_array().end_object();
      return write_out(w.str(), out_utf8, cap, needed);
    }
    if (*verb == "containing") {
      const std::string* path = req->str("path");
      if (!path) return status::invalid_arg;
      // By identity: the item's fingerprint when it is a file, so a renamed copy still answers.
      const auto ref = ref_of(*path);
      mv::json::writer w;
      w.begin_object().key("albums").begin_array();
      if (ref) {
        const std::string key = ref->identity();
        album::item_ref plain;
        plain.src = ref->src;
        plain.library = ref->library;
        plain.path = ref->path;
        const std::string by_path = plain.identity();
        st->read([&](const album::state& s) {
          for (const album::collection* a : album::live(s)) {
            for (const album::entry* e : album::ordered(*a)) {
              const std::string k = e->ref.identity();
              if (k == key || k == by_path || (e->ref.src == ref->src && e->ref.path == ref->path)) {
                w.string(a->id);
                break;
              }
            }
          }
        });
      }
      w.end_array().end_object();
      return write_out(w.str(), out_utf8, cap, needed);
    }

    // Edits. Items are measured before the lock is taken (file reads).
    std::vector<album::item_ref> refs;
    for (const std::string& p : strings_of(req->find("items"))) {
      auto r = ref_of(p);
      if (!r) return status::invalid_arg;
      refs.push_back(std::move(*r));
    }
    const std::string name = req->str("name") ? *req->str("name") : std::string();
    std::string made;
    std::vector<std::string> entries;
    mv::expected r;
    if (*verb == "create") {
      r = st->edit(now_ms(), [&](album::editor& e) {
        made = e.create(name);
        if (made.empty()) return false;
        if (!refs.empty()) entries = e.add(made, refs);
        return refs.empty() || !entries.empty();
      });
    } else if (*verb == "rename") {
      r = st->edit(now_ms(), [&](album::editor& e) { return e.rename(id, name); });
    } else if (*verb == "delete") {
      r = st->edit(now_ms(), [&](album::editor& e) { return e.remove_album(id); });
    } else if (*verb == "restore") {
      r = st->edit(now_ms(), [&](album::editor& e) { return e.restore_album(id); });
    } else if (*verb == "add") {
      if (refs.empty()) return status::invalid_arg;
      r = st->edit(now_ms(), [&](album::editor& e) {
        entries = e.add(id, refs);
        return !entries.empty();
      });
    } else if (*verb == "remove") {
      const auto ids = strings_of(req->find("entries"));
      if (ids.empty()) return status::invalid_arg;
      r = st->edit(now_ms(), [&](album::editor& e) { return e.remove(id, ids); });
    } else if (*verb == "move") {
      const std::string* entry = req->str("entry");
      const std::string* before = req->str("before");
      if (!entry) return status::invalid_arg;
      r = st->edit(now_ms(), [&](album::editor& e) { return e.move(id, *entry, before ? *before : ""); });
    } else if (*verb == "keep" || *verb == "dismiss") {
      const bool keeping = *verb == "keep";
      auto sg = suggestion_of(req->find("suggestion"), keeping);
      if (!sg) return status::invalid_arg;
      r = st->edit(now_ms(), [&](album::editor& e) {
        if (!keeping) return e.dismiss(*sg);
        made = e.keep(*sg);
        return !made.empty();
      });
    } else if (*verb == "pin") {
      const auto pinned = req->boolean("pinned");
      if (!pinned) return status::invalid_arg;
      r = st->edit(now_ms(), [&](album::editor& e) { return e.set_pinned(id, *pinned); });
    } else if (*verb == "order") {
      const std::string* before = req->str("before");
      r = st->edit(now_ms(), [&](album::editor& e) { return e.move_collection(id, before ? *before : ""); });
    } else if (*verb == "cover") {
      const std::string* entry = req->str("entry");
      r = st->edit(now_ms(), [&](album::editor& e) { return e.set_cover(id, entry ? *entry : ""); });
    } else {
      return status::invalid_arg;
    }
    if (!r) return r.error();
    bump();
    mv::json::writer w;
    w.begin_object();
    if (!made.empty()) w.key("id").string(made);
    if (!entries.empty()) {
      w.key("entries").begin_array();
      for (const auto& e : entries) w.string(e);
      w.end_array();
    }
    w.end_object();
    return write_done(w.str(), out_utf8, cap, needed);
  }));
}

MV_API uint64_t MV_CALL mv_albums_generation(void) { return g_gen.load(std::memory_order_acquire); }

}  // extern "C"
