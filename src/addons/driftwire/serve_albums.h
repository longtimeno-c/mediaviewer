// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Albums on `driftwire serve` (docs/plans/albums.md §3–§5, issue #819 slice 2): the library's
// albums, kept by the service in its data folder beside serve.json (`albums.json`, mv::album's
// file, and `albums.rev`), merged from every editing device and handed to each session as its
// grant may see them. The `albums` stream op (serve_wire.h) is the only way in.
//
// Revisions: the service numbers its changes. Each collection remembers the revision that last
// changed it, so a device asking "since N" gets every collection changed after N, whatever its
// stamps say (an edit made offline weeks ago and pushed today is still new to everyone else).
//
// Guests (§5): a grant with `albums` sees only those albums, kept and not deleted, their present
// entries only, and may read just those entries' files (allows_file); it never edits. A grant with
// `roots` and no `albums` sees none. Any other limited device sees every album, read-only.
// Portable (D9). Thread-safe.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "album/store.h"
#include "core/result.h"
#include "wire/serve.h"

namespace mv::driftwire::serve {

inline constexpr const char* kAlbumsFile = "albums.json";
inline constexpr const char* kAlbumsRevFile = "albums.rev";
// A put is at most this much JSON (a request is kMaxRequestBytes): a device sends a larger
// change in pieces, each a part of its collections and entries (a merge of a part is sound).
inline constexpr std::size_t kMaxAlbumsPut = 7000;

// What a session may see of the albums.
struct album_view {
  bool edit = false;  // the owner's session or an unlimited device
  // Only these albums (a grant's `albums`); nullopt: all. An empty set: none.
  std::optional<std::set<std::string>> only;
};

class album_book {
 public:
  // `dir`: the service's data folder. The file is read now; one that cannot be read leaves the
  // albums read-only (never overwritten) and every put is refused.
  explicit album_book(std::string dir);

  struct answer {
    std::int64_t rev = 0;   // the service's revision now
    std::string body;       // {"format":1,"collections":[...]}: changed since `since`, as `view` sees them
  };
  // Merges `put` (an mv::album file's "collections" JSON, "" for none) when `view.edit`, then
  // answers with what changed after `since` (0: everything). status::permission_denied: a put
  // from a session that may not edit, or a book that cannot be written; invalid_arg: a put that
  // is not an album state, or holds an item that is not this library's (§2, O2).
  [[nodiscard]] result<answer> sync(std::int64_t since, std::string_view put, const album_view& view,
                                    std::int64_t now_ms);

  // Whether `<root>/<rel>` is a present entry of an album `only` lists (a guest's read).
  [[nodiscard]] bool allows_file(const std::set<std::string>& only, std::string_view root,
                                 std::string_view rel) const;

  [[nodiscard]] std::int64_t rev() const;

 private:
  void load_revs();
  [[nodiscard]] bool save_revs() const;
  [[nodiscard]] album::state visible(const album::state& s, const album_view& view, std::int64_t since) const;

  std::string dir_;
  album::store store_;
  mutable std::mutex m_;
  std::int64_t rev_ = 0;                    // under m_
  std::map<std::string, std::int64_t> of_;  // under m_: collection id -> the revision that changed it
};

// The service's hooks over a book kept alive by them (server::options::albums).
[[nodiscard]] server::options::album_hooks album_hooks_for(std::shared_ptr<album_book> book);

}  // namespace mv::driftwire::serve
