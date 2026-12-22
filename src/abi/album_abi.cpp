// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// mv_albums_* (mediaviewer.h 0.49; docs/plans/albums.md): this computer's albums, over
// src/album. Never writes, moves or renames a media file; the only file written is the album
// file in io::albums_dir().
#include <mediaviewer/mediaviewer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <thread>
#include <memory>
#include <mutex>
#include <set>

#include "addon/index_locations.h"
#include "addon/sensitive_set.h"
#include "album/album.h"
#include "album/store.h"
#include "core/json.h"
#include "io/media_extensions.h"
#include "io/paths.h"
#include "io/replace.h"
#include "remote/library.h"

namespace {

using mv::status;
namespace album = mv::album;
namespace fs = std::filesystem;

constexpr std::string_view kPhotos = "photos:";
constexpr std::string_view kRemote = "remote:";
// An edit's answer names its entries only up to this many (a folder's thousands would not fit).
constexpr std::size_t kAnswerEntries = 64;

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

// ---- a paired server's albums (docs/plans/albums.md §2, §3) ---------------------------------
// One store per server, `albums-<server id>.json` beside this computer's, merged with the
// server's own through the `albums` op on a worker: an edit is pushed at once, and the copy is
// pulled again when listed after kPullEveryMs. The revision the copy has is `albums-<id>.rev`.
constexpr std::int64_t kPullEveryMs = 120 * 1000;
// One put's JSON, at most (escaped into a request of kMaxRequestBytes: quotes double at worst).
constexpr std::size_t kPutPiece = 3500;

struct server_albums {
  std::string id;
  std::shared_ptr<album::store> st;
  std::atomic<bool> busy{false};
  std::atomic<std::int64_t> pulled_ms{0};
  std::atomic<std::int64_t> rev{0};
  std::atomic<int> word{0};  // 0 not yet, 1 synced, 2 unreachable, 3 no albums there, 4 read-only here
};
std::map<std::string, std::shared_ptr<server_albums>> g_servers;  // under g_m

std::string rev_file(const std::string& store_file) { return store_file.substr(0, store_file.size() - 5) + ".rev"; }

std::int64_t read_rev(const std::string& file) {
  std::ifstream in(fs_path(file));
  std::int64_t v = 0;
  in >> v;
  return in ? v : 0;
}

void write_rev(const std::string& file, std::int64_t v) {
  const std::string text = std::to_string(v);
  const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  std::error_code ec;
  if (fs::exists(fs_path(file), ec)) (void)mv::io::replace_atomic(file, bytes);
  else (void)mv::io::write_new_atomic(file, bytes);
}

// The paired servers' stores, made for each server the library lists. Empty without one.
std::vector<std::shared_ptr<server_albums>> server_stores() {
  std::vector<std::shared_ptr<server_albums>> out;
  mv::remote::library* lib = mv::remote::library::shared();
  if (!lib) return out;
  const auto dir = mv::io::albums_dir();
  if (!dir) return out;
  const auto servers = lib->servers();
  std::lock_guard lock(g_m);
  for (const auto& info : servers) {
    auto& sa = g_servers[info.id];
    if (!sa) {
      sa = std::make_shared<server_albums>();
      sa->id = info.id;
      sa->st = std::make_shared<album::store>(dir.value() + "/albums-" + info.id + ".json");
      (void)sa->st->load();
      sa->rev = read_rev(rev_file(sa->st->file()));
    }
    out.push_back(sa);
  }
  return out;
}

std::shared_ptr<server_albums> server_store(const std::string& id) {
  for (auto& sa : server_stores()) {
    if (sa->id == id) return sa;
  }
  return nullptr;
}

// Pushes what this copy has not sent and pulls what changed there. [worker-thread]
void sync_now(const std::shared_ptr<server_albums>& sa) {
  mv::remote::library* lib = mv::remote::library::shared();
  if (!lib) return;
  album::state delta;
  album::stamp upto;
  const album::stamp sent = sa->st->sent();  // not under read(): the store's lock is not re-entrant
  sa->st->read([&](const album::state& s) {
    delta = album::changed_since(s, sent);
    upto = album::newest(s);
  });
  std::int64_t rev = sa->rev.load();
  bool pushed = true;
  for (const std::string& piece : album::put_pieces(delta, kPutPiece)) {
    auto a = lib->albums(sa->id, rev, piece);
    if (!a) {
      pushed = false;
      sa->word = a.error() == status::unsupported_format ? 3 : a.error() == status::permission_denied ? 4 : 2;
      if (a.error() != status::permission_denied) return;
      break;  // a device that may not edit: its edits stay here, and it still pulls
    }
  }
  auto a = lib->albums(sa->id, rev, "");
  if (!a) {
    sa->word = a.error() == status::unsupported_format ? 3 : 2;
    return;
  }
  if (auto in = album::decode(a->state)) (void)sa->st->merge_in(*in);
  if (pushed) (void)sa->st->set_sent(upto);
  sa->rev = a->rev;
  write_rev(rev_file(sa->st->file()), a->rev);
  sa->pulled_ms = now_ms();
  if (sa->word != 4) sa->word = 1;
  bump();
}

// Starts a sync on its own thread unless one is running. The thread holds the store it uses.
void sync_soon(const std::shared_ptr<server_albums>& sa) {
  if (sa->busy.exchange(true)) return;
  std::thread([sa] {
    try {
      sync_now(sa);
    } catch (...) {
      sa->word = 2;
    }
    sa->busy = false;
  }).detach();
}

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

std::string utf8_of(const fs::path& p) {
  const std::u8string u = p.u8string();
  return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

// A folder's media files as the viewer lists them (io/media_extensions.h), in name order,
// subfolders' after their parent's when asked; hidden files and folders skipped. nullopt when
// `dir` is not a folder on this computer. Reads the folder: [worker-thread].
std::optional<std::vector<std::string>> folder_files(const std::string& dir, bool subfolders) {
  std::error_code ec;
  const fs::path root = fs_path(dir);
  if (dir.empty() || dir.rfind(kRemote, 0) == 0 || dir.rfind(kPhotos, 0) == 0 || !fs::is_directory(root, ec)) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  std::vector<fs::path> todo{root};
  while (!todo.empty() && out.size() < album::kMaxEntries) {
    const fs::path at = todo.front();
    todo.erase(todo.begin());
    std::vector<fs::path> files, dirs;
    for (fs::directory_iterator it(at, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      const std::string name = utf8_of(it->path().filename());
      if (name.empty() || name[0] == '.') continue;
      std::error_code e2;
      if (it->is_directory(e2)) {
        if (subfolders && !it->is_symlink(e2)) dirs.push_back(it->path());
      } else if (mv::io::is_listed_extension(mv::io::extension_of(name))) {
        files.push_back(it->path());
      }
    }
    auto by_name = [](const fs::path& x, const fs::path& y) {
      std::string a = utf8_of(x.filename()), b = utf8_of(y.filename());
      for (auto* t : {&a, &b}) {
        for (char& ch : *t) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      }
      return a != b ? a < b : x < y;
    };
    std::sort(files.begin(), files.end(), by_name);
    std::sort(dirs.begin(), dirs.end(), by_name);
    for (const auto& f : files) {
      if (out.size() >= album::kMaxEntries) break;
      out.push_back(utf8_of(f));
    }
    todo.insert(todo.begin(), dirs.begin(), dirs.end());  // depth first: a subfolder after its parent
  }
  return out;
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

void list_into(mv::json::writer& w, const album::state& s, const std::string& server) {
  // #833: a picture blurred for sensitive content is a cover only when the owner chose it or
  // the album has nothing else, as a folder's covers leave it out (the tile blurs it then).
  const auto sensitive = [](const std::string& path) { return mv::addon::in_sensitive_set(path); };
  for (const album::collection* a : album::live(s)) {
    const album::entry* c =
        album::cover_of(*a, [&](const album::item_ref& r) { return sensitive(openable(r)); });
    std::int64_t count = static_cast<std::int64_t>(album::ordered(*a).size());
    std::string cover = c ? openable(c->ref) : std::string();
    if (a->follows_folder()) {
      // Live: what is in the folder now (the stored entries are only a fallback).
      if (auto files = folder_files(a->folder.v, a->subfolders.v)) {
        count = static_cast<std::int64_t>(files->size());
        const auto shown = std::find_if_not(files->begin(), files->end(), sensitive);
        cover = files->empty() ? std::string() : shown != files->end() ? *shown : files->front();
      }
    }
    w.begin_object()
        .key("id").string(a->id)
        .key("name").string(a->name.v)
        .key("count").integer(count)
        .key("cover").string(cover)
        .key("folder").string(a->folder.v)
        .key("subfolders").boolean(a->subfolders.v)
        .key("kind").string(album::kind_name(a->kind))
        .key("origin").string(a->origin == album::origin::app ? "app" : "owner")
        .key("first").integer(a->first)
        .key("last").integer(a->last)
        .key("place").string(a->place)
        .key("pinned").boolean(a->pinned.v)
        .key("server").string(server)
        .end_object();
  }
}

void deleted_into(mv::json::writer& w, const album::state& s, const std::string& server) {
  for (const album::collection* a : album::deleted(s)) {
    w.begin_object()
        .key("id").string(a->id)
        .key("name").string(a->name.v)
        .key("count").integer(static_cast<std::int64_t>(album::ordered(*a).size()))
        .key("server").string(server)
        .end_object();
  }
}

const char* word_name(int w) {
  switch (w) {
    case 1: return "synced";
    case 2: return "unreachable";
    case 3: return "unsupported";
    case 4: return "read_only";
    default: return "syncing";
  }
}

// This computer's albums, then each paired server's (each row says which: "server", "" here).
std::string list_json(album::store& local, const std::vector<std::shared_ptr<server_albums>>& servers) {
  mv::json::writer w;
  w.begin_object().key("albums").begin_array();
  local.read([&](const album::state& s) { list_into(w, s, ""); });
  for (const auto& sa : servers) sa->st->read([&](const album::state& s) { list_into(w, s, sa->id); });
  w.end_array().key("deleted").begin_array();
  local.read([&](const album::state& s) { deleted_into(w, s, ""); });
  for (const auto& sa : servers) sa->st->read([&](const album::state& s) { deleted_into(w, s, sa->id); });
  w.end_array().key("read_only").boolean(local.read_only());
  w.key("servers").begin_array();
  for (const auto& sa : servers) {
    w.begin_object().key("id").string(sa->id).key("state").string(word_name(sa->word.load())).end_object();
  }
  w.end_array().end_object();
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
  std::string name, folder;
  bool found = false, subfolders = false;
  st.read([&](const album::state& s) {
    if (const album::collection* a = album::find(s, id)) {
      found = true;
      name = a->name.v;
      folder = a->folder.v;
      subfolders = a->subfolders.v;
      for (const album::entry* e : album::ordered(*a)) list.push_back(*e);
    }
  });
  if (!found) return status::invalid_arg;
  if (!folder.empty()) {
    if (auto files = folder_files(folder, subfolders)) {
      mv::json::writer w;
      w.begin_object().key("id").string(id).key("name").string(name).key("folder").string(folder);
      w.key("items").begin_array();
      for (const auto& f : *files) {
        w.begin_object().key("entry").string("").key("path").string(f).key("name").string(display_name(f));
        w.key("state").string("here").end_object();
      }
      w.end_array().key("missing").integer(0).end_object();
      return write_out(w.str(), out, cap, needed);
    }
    // The folder is gone (unplugged drive, renamed): show what was kept, and say so below.
  }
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
  w.end_array().key("missing").integer(missing);
  if (!folder.empty()) w.key("folder").string(folder).key("folder_missing").boolean(true);
  w.end_object();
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
  if (needed) *needed = 0;  // a refusal says nothing to grow: a caller never asks an edit again
  return static_cast<mv_status>(safe([&]() -> status {
    if (!request_json_utf8) return status::invalid_arg;
    const auto req = mv::json::parse(request_json_utf8, 8);
    if (!req || req->k != mv::json::kind::object) return status::invalid_arg;
    const std::string* verb = req->str("do");
    if (!verb) return status::invalid_arg;
    album::store* local = local_store();
    if (!local) return status::io;
    album::store* st = local;
    const std::string id = req->str("id") ? *req->str("id") : std::string();
    // A server's album (§3): its id is in that server's store, or a create names the server.
    std::shared_ptr<server_albums> on;
    {
      bool here = id.empty();
      if (!here) local->read([&](const album::state& s) { here = album::find(s, id) != nullptr; });
      if (const std::string* srv = req->str("server"); srv && !srv->empty() && *verb == "create") {
        on = server_store(*srv);
        if (!on) return status::invalid_arg;
      } else if (!here) {
        for (auto& sa : server_stores()) {
          bool has = false;
          sa->st->read([&](const album::state& s) { has = album::find(s, id) != nullptr; });
          if (has) {
            on = sa;
            break;
          }
        }
      }
      if (on) st = on->st.get();
    }

    if (*verb == "list") {
      auto servers = server_stores();
      for (auto& sa : servers) {
        if (now_ms() - sa->pulled_ms.load() > kPullEveryMs) sync_soon(sa);
      }
      return write_out(list_json(*local, servers), out_utf8, cap, needed);
    }
    if (*verb == "sync") {
      for (auto& sa : server_stores()) sync_soon(sa);
      return write_done("{}", out_utf8, cap, needed);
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
    if (*verb == "suggestions") {
      // The suggestions Local search offers now, less the answered ones, each with its stable id.
      // Each object goes back unchanged (or edited: name, items, cover) to keep or dismiss.
      auto text = mv::addon::ai_suggestions_json();
      if (!text) {
        return write_out("{\"state\":\"unavailable\",\"suggestions\":[]}", out_utf8, cap, needed);
      }
      const auto doc = mv::json::parse(*text, 8);
      const mv::json::value* list = doc ? doc->find("suggestions") : nullptr;
      const std::string* state = doc ? doc->str("state") : nullptr;
      mv::json::writer w;
      w.begin_object().key("state").string(state ? *state : std::string("ready"));
      w.key("suggestions").begin_array();
      if (list && list->k == mv::json::kind::array) {
        st->read([&](const album::state& s) {
          for (const auto& v : list->a) {
            auto sg = suggestion_of(&v, false);
            if (!sg) continue;
            const std::string sid = album::suggestion_id(*sg);
            if (album::find(s, sid)) continue;  // kept or dismissed: never offered again
            const std::vector<std::string> paths = strings_of(v.find("items"));
            const auto ci = static_cast<std::size_t>(std::max<std::int64_t>(0, v.integer("cover").value_or(0)));
            w.begin_object()
                .key("id").string(sid)
                .key("kind").string(std::string(album::kind_name(sg->kind)))
                .key("first").integer(sg->first)
                .key("last").integer(sg->last)
                .key("place").string(sg->place);
            w.key("people").begin_array();
            for (const auto& p : sg->people) w.string(p);
            w.end_array();
            w.key("name").string(sg->name);
            const std::string* reason = v.str("reason");
            w.key("reason").string(reason ? *reason : std::string());
            w.key("items").begin_array();
            for (const auto& p : paths) w.string(p);
            w.end_array();
            w.key("count").integer(static_cast<std::int64_t>(paths.size()));
            w.key("cover").integer(static_cast<std::int64_t>(ci < paths.size() ? ci : 0));
            w.key("cover_path").string(ci < paths.size() ? paths[ci] : std::string());
            w.end_object();
          }
        });
      }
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
    if (on) {
      // A server album holds only that server's items (O2), and is never a folder link.
      for (const auto& rf : refs) {
        if (rf.src != album::source::server || rf.library != on->id) return status::invalid_arg;
      }
      if (*verb == "from_folder" || *verb == "follow" || *verb == "keep" || *verb == "dismiss") {
        return status::invalid_arg;
      }
    }
    const std::string name = req->str("name") ? *req->str("name") : std::string();
    std::string made;
    std::vector<std::string> entries;
    mv::expected r;
    if (*verb == "from_folder" || *verb == "follow") {
      // A folder as an album (owner, 2026-12-14): a snapshot of its files now, or kept in step.
      const std::string* dir = req->str("path");
      const bool sub = req->boolean("subfolders").value_or(false);
      const bool follow = req->boolean("follow").value_or(*verb == "follow");
      std::string folder = dir ? *dir : std::string();
      if (*verb == "follow" && !follow) {
        // Stop following: snapshot what the folder holds now into the entries.
        st->read([&](const album::state& s) {
          if (const album::collection* a = album::find(s, id)) {
            folder = a->folder.v;
          }
        });
      }
      auto files = folder_files(folder, *verb == "follow" && !follow ? [&] {
        bool b = false;
        st->read([&](const album::state& s) {
          if (const album::collection* a = album::find(s, id)) b = a->subfolders.v;
        });
        return b;
      }() : sub);
      if (follow && !files) return status::invalid_arg;  // following needs a folder here
      std::vector<album::item_ref> snap;
      if (!follow && files) {
        for (const auto& f : *files) {
          if (auto ref = ref_of(f)) snap.push_back(std::move(*ref));
        }
      }
      std::string title = name;
      if (title.empty() && !folder.empty()) {
        title = display_name(utf8_of(fs_path(folder).lexically_normal()));
        if (title.empty()) title = display_name(utf8_of(fs_path(folder).lexically_normal().parent_path()));
      }
      if (*verb == "from_folder") {
        if (!files) return status::invalid_arg;
        r = st->edit(now_ms(), [&](album::editor& e) {
          made = e.create(title);
          if (made.empty()) return false;
          if (follow) return e.follow_folder(made, folder, sub);
          if (!snap.empty()) entries = e.add(made, snap);
          return snap.empty() || !entries.empty();
        });
      } else {
        r = st->edit(now_ms(), [&](album::editor& e) {
          if (follow) return e.follow_folder(id, folder, sub);
          // Unlink first (add refuses while linked), then keep the folder's files as they are now.
          if (!e.follow_folder(id, "", false)) return false;
          return snap.empty() || !e.add(id, snap).empty();
        });
      }
    } else if (*verb == "create") {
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
    if (on) sync_soon(on);  // pushed at once; queued here while the server is away
    mv::json::writer w;
    w.begin_object();
    if (!made.empty()) w.key("id").string(made);
    if (!entries.empty()) {
      // Short, so a caller's buffer never cuts it: the count, and the entry ids only for a few.
      w.key("count").integer(static_cast<std::int64_t>(entries.size()));
      if (entries.size() <= kAnswerEntries) {
        w.key("entries").begin_array();
        for (const auto& e : entries) w.string(e);
        w.end_array();
      }
    }
    w.end_object();
    return write_done(w.str(), out_utf8, cap, needed);
  }));
}

MV_API uint64_t MV_CALL mv_albums_generation(void) { return g_gen.load(std::memory_order_acquire); }

}  // extern "C"
