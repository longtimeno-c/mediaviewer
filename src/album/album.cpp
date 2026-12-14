// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "album/album.h"

#include <algorithm>
#include <cctype>
#include <set>

#include "core/json.h"

namespace mv::album {

// ---- clock -------------------------------------------------------------------------------

stamp clock::tick(std::int64_t now_ms) {
  stamp s;
  s.dev = dev_;
  if (now_ms > last_.ms) {
    s.ms = now_ms;
    s.n = 0;
  } else {
    s.ms = last_.ms;
    s.n = last_.n + 1;
  }
  last_ = s;
  return s;
}

void clock::observe(const stamp& s) noexcept {
  if (s.ms > last_.ms || (s.ms == last_.ms && s.n > last_.n)) {
    last_.ms = s.ms;
    last_.n = s.n;
    last_.dev = dev_;
  }
}

// ---- refs --------------------------------------------------------------------------------

std::string item_ref::identity() const {
  if (!print.empty()) return "p:" + print;
  std::string out = "r:";
  out += std::to_string(static_cast<int>(src));
  out += ':';
  out += library;
  out += ':';
  out += path;
  return out;
}

std::string server_path(std::string_view root_id, std::string_view relative) {
  std::string out(root_id);
  out += '/';
  while (!relative.empty() && relative.front() == '/') relative.remove_prefix(1);
  out += relative;
  return out;
}

std::optional<std::pair<std::string, std::string>> split_server_path(std::string_view path) {
  const auto slash = path.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 >= path.size()) return std::nullopt;
  return std::pair{std::string(path.substr(0, slash)), std::string(path.substr(slash + 1))};
}

// ---- order keys ----------------------------------------------------------------------------

namespace {

constexpr std::string_view kDigits = "0123456789abcdefghijklmnopqrstuvwxyz";
constexpr int kBase = 36;

int digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'z') return c - 'a' + 10;
  return -1;
}

}  // namespace

std::string between(std::string_view a, std::string_view b) {
  // Keys compare as strings; a key never ends in '0' (so there is always room below it).
  // Walk digit by digit: a's digit (0 past its end), b's digit (base past its end when b is
  // unbounded or ended).
  std::string out;
  bool b_bounded = !b.empty();
  if (!b_bounded && !a.empty()) {
    // Appending (the common case): the shortest prefix of `a` whose last digit can go up one, so
    // a thousand appends stay a few digits long instead of halving towards 'z'.
    for (std::size_t i = 0; i <= a.size(); ++i) {
      const int d = i < a.size() ? digit(a[i]) : 0;
      if (d < 0) break;
      if (d + 1 < kBase) {
        std::string k(a.substr(0, i));
        k.push_back(kDigits[static_cast<std::size_t>(d + 1)]);
        return k;
      }
    }
  }
  for (std::size_t i = 0;; ++i) {
    const int da = i < a.size() ? digit(a[i]) : 0;
    const int db = b_bounded ? (i < b.size() ? digit(b[i]) : 0) : kBase;
    if (da < 0 || db < 0) return out + "i";  // not a key: anything sorts
    if (db - da > 1) {
      out.push_back(kDigits[static_cast<std::size_t>((da + db) / 2)]);
      return out;
    }
    out.push_back(kDigits[static_cast<std::size_t>(da)]);
    if (db - da == 1) {
      // Room only past this digit: below b from here on means unbounded above.
      b_bounded = false;
    }
    if (i > 64) return out + "i";
  }
}

// ---- reading -------------------------------------------------------------------------------

namespace {

bool order_less(const entry* x, const entry* y) {
  if (x->pos.v != y->pos.v) return x->pos.v < y->pos.v;
  return x->id < y->id;
}

std::string folded(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

}  // namespace

std::vector<const entry*> ordered(const album& a) {
  std::vector<const entry*> all;
  all.reserve(a.entries.size());
  for (const auto& [id, e] : a.entries) {
    if (e.present.v) all.push_back(&e);
  }
  std::sort(all.begin(), all.end(), order_less);
  std::set<std::string> seen;
  std::vector<const entry*> out;
  out.reserve(all.size());
  for (const entry* e : all) {
    if (seen.insert(e->ref.identity()).second) out.push_back(e);
  }
  return out;
}

namespace {

std::vector<const album*> by_name(const state& s, bool want_deleted) {
  std::vector<const album*> out;
  for (const auto& [id, a] : s.albums) {
    if (a.deleted.v == want_deleted) out.push_back(&a);
  }
  std::sort(out.begin(), out.end(), [](const album* x, const album* y) {
    const std::string fx = folded(x->name.v), fy = folded(y->name.v);
    if (fx != fy) return fx < fy;
    return x->id < y->id;
  });
  return out;
}

}  // namespace

std::vector<const album*> live(const state& s) { return by_name(s, false); }
std::vector<const album*> deleted(const state& s) { return by_name(s, true); }

const entry* cover_of(const album& a) {
  const auto it = a.entries.find(a.cover.v);
  if (it != a.entries.end() && it->second.present.v) return &it->second;
  const auto list = ordered(a);
  return list.empty() ? nullptr : list.front();
}

const album* find(const state& s, std::string_view id) {
  const auto it = s.albums.find(std::string(id));
  return it == s.albums.end() ? nullptr : &it->second;
}

// ---- edits -------------------------------------------------------------------------------

namespace {

bool name_ok(std::string_view name) {
  if (name.empty() || name.size() > kMaxNameBytes) return false;
  if (!json::detail::valid_utf8(name)) return false;
  return std::any_of(name.begin(), name.end(), [](char c) { return !std::isspace(static_cast<unsigned char>(c)); });
}

album* find_mut(state& s, std::string_view id) {
  const auto it = s.albums.find(std::string(id));
  return it == s.albums.end() ? nullptr : &it->second;
}

std::string last_pos(const album& a) {
  std::string last;
  for (const auto& [id, e] : a.entries) {
    if (e.present.v && e.pos.v > last) last = e.pos.v;
  }
  return last;
}

}  // namespace

std::string editor::create(std::string_view name) {
  if (!name_ok(name) || s.albums.size() >= kMaxAlbums || !random_hex) return {};
  album a;
  a.id = random_hex(32);
  if (a.id.empty() || s.albums.count(a.id)) return {};
  a.created = c.tick(now_ms);
  a.name = {std::string(name), a.created};
  a.cover = {std::string(), a.created};
  a.deleted = {false, a.created};
  const std::string id = a.id;
  s.albums.emplace(id, std::move(a));
  return id;
}

bool editor::rename(std::string_view id, std::string_view name) {
  album* a = find_mut(s, id);
  if (!a || !name_ok(name)) return false;
  a->name = {std::string(name), c.tick(now_ms)};
  return true;
}

bool editor::remove_album(std::string_view id) {
  album* a = find_mut(s, id);
  if (!a) return false;
  a->deleted = {true, c.tick(now_ms)};
  return true;
}

bool editor::restore_album(std::string_view id) {
  album* a = find_mut(s, id);
  if (!a) return false;
  a->deleted = {false, c.tick(now_ms)};
  return true;
}

std::vector<std::string> editor::add(std::string_view id, const std::vector<item_ref>& items) {
  album* a = find_mut(s, id);
  if (!a || !random_hex) return {};
  // Every entry by identity, present ones first, so a re-add finds the one on show.
  std::map<std::string, entry*> present, removed;
  for (auto& [eid, e] : a->entries) {
    (e.present.v ? present : removed).emplace(e.ref.identity(), &e);
  }
  std::string tail = last_pos(*a);
  std::vector<std::string> out;
  out.reserve(items.size());
  for (const item_ref& ref : items) {
    if (ref.path.empty() && ref.print.empty()) return {};
    const std::string key = ref.identity();
    if (auto it = present.find(key); it != present.end()) {
      out.push_back(it->second->id);
      continue;
    }
    const stamp st = c.tick(now_ms);
    tail = between(tail, "");
    if (auto it = removed.find(key); it != removed.end()) {
      entry* e = it->second;
      e->present = {true, st};
      e->pos = {tail, st};
      fill_ref(*e, ref);
      present.emplace(key, e);
      removed.erase(it);
      out.push_back(e->id);
      continue;
    }
    if (a->entries.size() >= kMaxEntries) return {};
    entry e;
    e.id = random_hex(16);
    if (e.id.empty() || a->entries.count(e.id)) return {};
    e.ref = ref;
    e.added = st;
    e.present = {true, st};
    e.pos = {tail, st};
    const std::string eid = e.id;
    auto [pos, ok] = a->entries.emplace(eid, std::move(e));
    present.emplace(key, &pos->second);
    out.push_back(eid);
  }
  return out;
}

bool editor::remove(std::string_view id, const std::vector<std::string>& ids) {
  album* a = find_mut(s, id);
  if (!a) return false;
  for (const std::string& eid : ids) {
    if (!a->entries.count(eid)) return false;
  }
  for (const std::string& eid : ids) {
    entry& e = a->entries.at(eid);
    if (e.present.v) e.present = {false, c.tick(now_ms)};
  }
  return true;
}

bool editor::move(std::string_view id, std::string_view eid, std::string_view before) {
  album* a = find_mut(s, id);
  if (!a) return false;
  const auto it = a->entries.find(std::string(eid));
  if (it == a->entries.end() || !it->second.present.v) return false;
  const auto list = ordered(*a);
  std::string lo, hi;
  if (before.empty()) {
    for (const entry* e : list) {
      if (e != &it->second && e->pos.v > lo) lo = e->pos.v;
    }
  } else {
    const auto at = std::find_if(list.begin(), list.end(), [&](const entry* e) { return e->id == before; });
    if (at == list.end()) return false;
    if (*at == &it->second) return true;
    hi = (*at)->pos.v;
    // The nearest one before it that is not the moving entry.
    for (auto p = at; p != list.begin();) {
      --p;
      if (*p != &it->second) {
        lo = (*p)->pos.v;
        break;
      }
    }
    if (lo == hi) {
      // Equal keys (two devices appended at once): there is no room between them, so go just
      // below `hi` instead; ties order by id, which may land us after it. Rare and harmless.
      lo.clear();
    }
  }
  it->second.pos = {between(lo, hi), c.tick(now_ms)};
  return true;
}

bool editor::set_cover(std::string_view id, std::string_view eid) {
  album* a = find_mut(s, id);
  if (!a) return false;
  if (!eid.empty()) {
    const auto it = a->entries.find(std::string(eid));
    if (it == a->entries.end() || !it->second.present.v) return false;
  }
  a->cover = {std::string(eid), c.tick(now_ms)};
  return true;
}

bool fill_ref(entry& e, const item_ref& known) {
  bool changed = false;
  if (e.ref.print.empty() && !known.print.empty()) {
    e.ref.print = known.print;
    changed = true;
  }
  if (e.ref.size == 0 && known.size != 0) {
    e.ref.size = known.size;
    changed = true;
  }
  if (e.ref.taken_at == 0 && known.taken_at != 0) {
    e.ref.taken_at = known.taken_at;
    changed = true;
  }
  return changed;
}

void repoint(entry& e, std::string_view path) { e.ref.path = std::string(path); }

std::size_t compact(state& s, std::int64_t now_ms, std::int64_t keep_ms) {
  std::size_t gone = 0;
  for (auto it = s.albums.begin(); it != s.albums.end();) {
    album& a = it->second;
    if (a.deleted.v && now_ms - a.deleted.at.ms > keep_ms) {
      bool edited = false;
      for (const auto& [eid, e] : a.entries) edited |= e.present.at > a.deleted.at || e.pos.at > a.deleted.at;
      if (!edited && a.name.at <= a.deleted.at) {
        it = s.albums.erase(it);
        ++gone;
        continue;
      }
    }
    for (auto et = a.entries.begin(); et != a.entries.end();) {
      const entry& e = et->second;
      if (!e.present.v && now_ms - e.present.at.ms > keep_ms && e.pos.at <= e.present.at &&
          a.cover.v != e.id) {
        et = a.entries.erase(et);
        ++gone;
      } else {
        ++et;
      }
    }
    ++it;
  }
  return gone;
}

// ---- merging -----------------------------------------------------------------------------

merge_report merge(state& into, const state& from) {
  merge_report rep;
  for (const auto& [id, theirs] : from.albums) {
    auto it = into.albums.find(id);
    if (it == into.albums.end()) {
      if (into.albums.size() >= kMaxAlbums) continue;
      into.albums.emplace(id, theirs);
      rep.changed.push_back(id);
      continue;
    }
    album& ours = it->second;
    bool changed = false;
    if (theirs.created < ours.created && !theirs.created.zero()) {
      ours.created = theirs.created;
      changed = true;
    }
    changed |= ours.name.merge(theirs.name);
    changed |= ours.cover.merge(theirs.cover);
    changed |= ours.deleted.merge(theirs.deleted);
    for (const auto& [eid, te] : theirs.entries) {
      auto et = ours.entries.find(eid);
      if (et == ours.entries.end()) {
        if (ours.entries.size() >= kMaxEntries) continue;
        ours.entries.emplace(eid, te);
        changed = true;
        continue;
      }
      entry& oe = et->second;
      changed |= oe.present.merge(te.present);
      changed |= oe.pos.merge(te.pos);
      changed |= fill_ref(oe, te.ref);
    }
    if (changed) rep.changed.push_back(id);
  }
  return rep;
}

namespace {

void newer(stamp& best, const stamp& s) {
  if (s > best) best = s;
}

stamp newest_in(const album& a) {
  stamp best = a.created;
  newer(best, a.name.at);
  newer(best, a.cover.at);
  newer(best, a.deleted.at);
  for (const auto& [eid, e] : a.entries) {
    newer(best, e.added);
    newer(best, e.present.at);
    newer(best, e.pos.at);
  }
  return best;
}

}  // namespace

stamp newest(const state& s) {
  stamp best;
  for (const auto& [id, a] : s.albums) newer(best, newest_in(a));
  return best;
}

state changed_since(const state& s, const stamp& since) {
  state out;
  for (const auto& [id, a] : s.albums) {
    if (newest_in(a) > since) out.albums.emplace(id, a);
  }
  return out;
}

// ---- the file format ---------------------------------------------------------------------

namespace {

void write_stamp(json::writer& w, const stamp& s) {
  w.begin_array().integer(s.ms).integer(s.n).string(s.dev).end_array();
}

bool read_stamp(const json::value* v, stamp& out) {
  if (!v || v->k != json::kind::array || v->a.size() != 3) return false;
  const auto& a = v->a;
  if (a[0].k != json::kind::number || !a[0].is_integer || a[1].k != json::kind::number || !a[1].is_integer ||
      a[2].k != json::kind::string || a[1].i < 0 || a[1].i > 0xFFFFFFFFll) {
    return false;
  }
  out.ms = a[0].i;
  out.n = static_cast<std::uint32_t>(a[1].i);
  out.dev = a[2].s;
  return true;
}

template <typename T>
void write_reg(json::writer& w, std::string_view key, const reg<T>& r) {
  w.key(key).begin_array();
  if constexpr (std::is_same_v<T, bool>) {
    w.boolean(r.v);
  } else {
    w.string(r.v);
  }
  write_stamp(w, r.at);
  w.end_array();
}

template <typename T>
bool read_reg(const json::value& o, std::string_view key, reg<T>& r) {
  const json::value* v = o.find(key);
  if (!v || v->k != json::kind::array || v->a.size() != 2) return false;
  if constexpr (std::is_same_v<T, bool>) {
    if (v->a[0].k != json::kind::boolean) return false;
    r.v = v->a[0].b;
  } else {
    if (v->a[0].k != json::kind::string) return false;
    r.v = v->a[0].s;
  }
  return read_stamp(&v->a[1], r.at);
}

bool hex_id(std::string_view s, std::size_t n) {
  return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

}  // namespace

std::string encode(const state& s) {
  json::writer w;
  w.begin_object().key("format").integer(kFormat).key("albums").begin_array();
  for (const auto& [id, a] : s.albums) {
    w.begin_object().key("id").string(a.id).key("created");
    write_stamp(w, a.created);
    write_reg(w, "name", a.name);
    write_reg(w, "cover", a.cover);
    write_reg(w, "deleted", a.deleted);
    w.key("entries").begin_array();
    for (const auto& [eid, e] : a.entries) {
      w.begin_object().key("id").string(e.id);
      w.key("src").integer(static_cast<int>(e.ref.src));
      if (!e.ref.library.empty()) w.key("lib").string(e.ref.library);
      w.key("path").string(e.ref.path);
      if (e.ref.size) w.key("size").integer(static_cast<std::int64_t>(e.ref.size));
      if (e.ref.taken_at) w.key("taken").integer(e.ref.taken_at);
      if (!e.ref.print.empty()) w.key("print").string(e.ref.print);
      w.key("added");
      write_stamp(w, e.added);
      write_reg(w, "present", e.present);
      write_reg(w, "pos", e.pos);
      w.end_object();
    }
    w.end_array().end_object();
  }
  w.end_array().end_object();
  return w.take();
}

std::optional<state> decode(std::string_view text) {
  const auto doc = json::parse(text, 8);
  if (!doc || doc->k != json::kind::object) return std::nullopt;
  if (doc->integer("format") != kFormat) return std::nullopt;
  const json::value* list = doc->find("albums");
  if (!list || list->k != json::kind::array || list->a.size() > kMaxAlbums) return std::nullopt;
  state out;
  for (const json::value& av : list->a) {
    if (av.k != json::kind::object) return std::nullopt;
    album a;
    const std::string* id = av.str("id");
    if (!id || !hex_id(*id, 32) || out.albums.count(*id)) return std::nullopt;
    a.id = *id;
    if (!read_stamp(av.find("created"), a.created) || !read_reg(av, "name", a.name) ||
        !read_reg(av, "cover", a.cover) || !read_reg(av, "deleted", a.deleted)) {
      return std::nullopt;
    }
    if (a.name.v.size() > kMaxNameBytes) return std::nullopt;
    const json::value* ents = av.find("entries");
    if (!ents || ents->k != json::kind::array || ents->a.size() > kMaxEntries) return std::nullopt;
    for (const json::value& ev : ents->a) {
      if (ev.k != json::kind::object) return std::nullopt;
      entry e;
      const std::string* eid = ev.str("id");
      const std::string* path = ev.str("path");
      const auto src = ev.integer("src");
      if (!eid || !hex_id(*eid, 16) || !path || !src || *src < 0 || *src > 2 || a.entries.count(*eid)) {
        return std::nullopt;
      }
      e.id = *eid;
      e.ref.src = static_cast<source>(*src);
      e.ref.path = *path;
      if (const std::string* lib = ev.str("lib")) e.ref.library = *lib;
      if (const auto size = ev.integer("size"); size && *size > 0) e.ref.size = static_cast<std::uint64_t>(*size);
      if (const auto taken = ev.integer("taken")) e.ref.taken_at = *taken;
      if (const std::string* print = ev.str("print")) {
        if (!hex_id(*print, 64)) return std::nullopt;
        e.ref.print = *print;
      }
      if (!read_stamp(ev.find("added"), e.added) || !read_reg(ev, "present", e.present) ||
          !read_reg(ev, "pos", e.pos)) {
        return std::nullopt;
      }
      a.entries.emplace(e.id, std::move(e));
    }
    out.albums.emplace(a.id, std::move(a));
  }
  return out;
}

// ---- finding the file again ----------------------------------------------------------------

resolved resolve(const item_ref& ref, const resolver& r) {
  if (ref.src != source::file) return {presence::remote, {}};
  if (r.size_of) {
    if (const auto size = r.size_of(ref.path)) {
      const bool same_size = ref.size == 0 || *size == ref.size;
      if (same_size && (ref.print.empty() || !r.print_of || r.print_of(ref.path) == ref.print)) {
        return {presence::here, ref.path};
      }
    }
  }
  // Moved or renamed: only a fingerprint can say it is the same file.
  if (ref.print.empty() || ref.size == 0 || !r.same_size || !r.print_of) return {presence::missing, {}};
  auto cands = r.same_size(ref.size);
  // Same capture time first: usually the only one.
  std::stable_partition(cands.begin(), cands.end(),
                        [&](const candidate& c) { return ref.taken_at != 0 && c.taken_at == ref.taken_at; });
  std::size_t hashed = 0;
  for (const candidate& c : cands) {
    if (c.path == ref.path) continue;
    if (++hashed > 64) break;  // a size shared by thousands of files: give up, never stall
    if (r.print_of(c.path) == ref.print) return {presence::moved, c.path};
  }
  return {presence::missing, {}};
}

}  // namespace mv::album
