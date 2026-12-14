// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/driftwire/serve_albums.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/json.h"
#include "io/replace.h"

namespace mv::driftwire::serve {
namespace {

std::filesystem::path fs_path(const std::string& utf8) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string join(const std::string& dir, const char* name) {
  if (dir.empty()) return name;
  const char last = dir.back();
  return dir + (last == '/' || last == '\\' ? "" : "/") + name;
}

}  // namespace

album_book::album_book(std::string dir) : dir_(std::move(dir)), store_(join(dir_, kAlbumsFile)) {
  (void)store_.load();  // an unreadable file: read_only, never overwritten
  load_revs();
}

void album_book::load_revs() {
  std::lock_guard lock(m_);
  std::ifstream in(fs_path(join(dir_, kAlbumsRevFile)), std::ios::binary);
  if (!in) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto doc = json::parse(ss.str(), 4);
  if (!doc) return;
  rev_ = doc->integer("rev").value_or(0);
  if (const json::value* of = doc->find("of"); of && of->k == json::kind::object) {
    for (const auto& [id, v] : of->o) {
      if (v.k == json::kind::number && v.is_integer) of_[id] = v.i;
    }
  }
}

bool album_book::save_revs() const {
  json::writer w;
  w.begin_object().key("rev").integer(rev_).key("of").begin_object();
  for (const auto& [id, r] : of_) w.key(id).integer(r);
  w.end_object().end_object();
  const std::string text = w.take();
  const std::string file = join(dir_, kAlbumsRevFile);
  const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  std::error_code ec;
  if (std::filesystem::exists(fs_path(file), ec)) return static_cast<bool>(io::replace_atomic(file, bytes));
  return static_cast<bool>(io::write_new_atomic(file, bytes));
}

std::int64_t album_book::rev() const {
  std::lock_guard lock(m_);
  return rev_;
}

album::state album_book::visible(const album::state& s, const album_view& view, std::int64_t since) const {
  album::state out;
  for (const auto& [id, c] : s.collections) {
    const auto r = of_.find(id);
    // A collection the revisions do not know (a file from before them): always sent.
    if (since > 0 && r != of_.end() && r->second <= since) continue;
    if (view.only) {
      if (!view.only->count(id) || c.deleted.v || c.answer() != album::decision::kept) continue;
      album::collection g = c;
      std::erase_if(g.entries, [](const auto& e) { return !e.second.present.v; });
      g.folder = {std::string(), g.folder.at};  // a server folder link is the owner's business
      out.collections.emplace(id, std::move(g));
      continue;
    }
    out.collections.emplace(id, c);
  }
  return out;
}

result<album_book::answer> album_book::sync(std::int64_t since, std::string_view put, const album_view& view,
                                            std::int64_t now_ms) {
  if (!put.empty()) {
    if (!view.edit || store_.read_only()) return err(status::permission_denied);
    if (put.size() > kMaxAlbumsPut) return err(status::invalid_arg);
    auto in = album::decode(put);
    if (!in) return err(status::invalid_arg);
    // Only this library's items (§2, O2): an album here never reaches a file on someone's Mac.
    for (const auto& [id, c] : in->collections) {
      for (const auto& [eid, e] : c.entries) {
        if (e.ref.src != album::source::server) return err(status::invalid_arg);
      }
    }
    auto merged = store_.merge_in(*in);
    if (!merged) return err(merged.error());
    if (!merged->changed.empty()) {
      std::lock_guard lock(m_);
      ++rev_;
      for (const auto& id : merged->changed) of_[id] = rev_;
      if (!save_revs()) return err(status::io);
    }
  }
  // Deleted albums are erased 30 days after their last edit (§4), here as on every copy.
  (void)store_.touch([&](album::state& s) {
    const auto gone = album::compact(s, now_ms);
    return gone > 0;
  });
  answer a;
  album::state seen;
  {
    std::lock_guard lock(m_);
    a.rev = rev_;
    store_.read([&](const album::state& s) { seen = visible(s, view, since); });
  }
  a.body = album::encode(seen);
  return a;
}

bool album_book::allows_file(const std::set<std::string>& only, std::string_view root, std::string_view rel) const {
  const std::string want = album::server_path(root, rel);
  bool found = false;
  store_.read([&](const album::state& s) {
    for (const auto& id : only) {
      const album::collection* c = album::find(s, id);
      if (!c || c->deleted.v || c->answer() != album::decision::kept) continue;
      for (const auto& [eid, e] : c->entries) {
        if (e.present.v && e.ref.src == album::source::server && e.ref.path == want) {
          found = true;
          return;
        }
      }
    }
  });
  return found;
}

server::options::album_hooks album_hooks_for(std::shared_ptr<album_book> book) {
  server::options::album_hooks h;
  h.sync = [book](std::int64_t since, std::string_view put, bool may_edit,
                  const std::optional<std::set<std::string>>& only) -> result<std::pair<std::int64_t, std::string>> {
    album_view v;
    v.edit = may_edit;
    v.only = only;
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    auto a = book->sync(since, put, v, now_ms);
    if (!a) return err(a.error());
    return std::make_pair(a->rev, std::move(a->body));
  };
  h.allows = [book](const std::set<std::string>& only, std::string_view root, std::string_view rel) {
    return book->allows_file(only, root, rel);
  };
  return h;
}

}  // namespace mv::driftwire::serve
