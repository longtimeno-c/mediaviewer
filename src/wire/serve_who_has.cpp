// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve_who_has.h"

#include <filesystem>
#include <fstream>

#include "core/json.h"
#include "io/file_port.h"
#include "wire/serve_backup.h"

namespace mv::driftwire::serve::backup {

namespace {

std::filesystem::path fs_path(const std::string& s) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string key_of(const asset_ref& r) { return r.asset + '\n' + r.name; }

io::file_id id_of(const root_config& root, const std::string& rel) {
  auto id = io::identify(io::join_path(root.path, io::native_relative(rel)));
  return id ? *id : io::file_id{};
}

std::string hex(const who_has::device_key& k) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (const std::uint8_t b : k) {
    out.push_back(digits[b >> 4]);
    out.push_back(digits[b & 15]);
  }
  return out;
}

bool unhex(std::string_view s, who_has::device_key& out) {
  if (s.size() != 64) return false;
  const auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < 32; ++i) {
    const int hi = nib(s[2 * i]), lo = nib(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<std::uint8_t>(hi << 4 | lo);
  }
  return true;
}

std::string register_path(const root_config& root) {
  return io::join_path(io::join_path(root.path, kBackupMetaFolder), kDeliveredFile);
}

bool sane_ref(const asset_ref& r) {
  return !r.asset.empty() && r.asset.size() <= kMaxAssetBytes && !r.name.empty() && r.name.size() <= kMaxWriteName &&
         r.asset.find('\n') == std::string::npos && r.name.find('\n') == std::string::npos;
}

}  // namespace

std::chrono::steady_clock::time_point who_has::clock() const {
  return now ? now() : std::chrono::steady_clock::now();
}

bool who_has::set_time(const std::string& path, std::int64_t taken) const {
  if (stamp) return stamp(path, taken);
  return static_cast<bool>(io::set_file_times(path, taken));
}

who_has::folder& who_has::load(const root_config& root) {
  folder& f = folders_[root.id + '\n' + root.path];
  if (f.loaded) return f;
  f.loaded = true;
  std::ifstream in(fs_path(register_path(root)), std::ios::binary);
  std::string line;
  // A line that does not read (a write cut short by a power cut) is left out; the rest stand.
  while (std::getline(in, line)) {
    const auto doc = json::parse(line, 2);
    if (!doc) continue;
    const std::string* t = doc->str("t");
    if (!t) continue;
    if (*t == "d") {
      const std::string *a = doc->str("a"), *n = doc->str("n"), *r = doc->str("r"), *h = doc->str("h"),
                        *b = doc->str("b"), *k = doc->str("k");
      const auto s = doc->integer("s");
      if (!a || !n || !r || !h || !k || !s || *s < 0 || !driftwire::safe_relative(*r)) continue;
      entry e;
      e.rel = *r;
      e.hash = *h;
      e.by = b ? *b : std::string();
      e.size = static_cast<std::uint64_t>(*s);
      e.mtime_ns = 0;  // the file's identity is not kept: hashed at the first question
      if (!unhex(*k, e.device)) continue;
      f.done[*a + '\n' + *n] = std::move(e);
    } else if (*t == "u") {
      const std::string* r = doc->str("r");
      const auto w = doc->integer("w");
      if (r && w && driftwire::safe_relative(*r)) f.stamps[*r] = *w;
    } else if (*t == "x") {
      if (const std::string* r = doc->str("r")) f.stamps.erase(*r);
    }
  }
  return f;
}

void who_has::append(const root_config& root, const std::string& line) {
  auto dir = io::make_directories_beneath(root.path, kBackupMetaFolder);
  if (!dir) return;  // kept in memory; the next start asks again
  std::ofstream out(fs_path(register_path(root)), std::ios::binary | std::ios::app);
  out << line << '\n';
}

std::vector<asset_claim> who_has::claim(const root_config& root, const device_key& device, std::string_view label,
                                         const std::vector<asset_ref>& asks, const std::vector<asset_ref>& drops,
                                         book* cache) {
  std::vector<asset_claim> out;
  out.reserve(asks.size());
  // What to check on disk, done outside the lock (a hash may take a while).
  struct check {
    std::size_t at;
    std::string key;
    entry e;
  };
  std::vector<check> checks;
  {
    std::lock_guard lock(m_);
    folder& f = load(root);
    const auto t = clock();
    // Claims nobody renewed are forgotten once there are many (a device that asked and went).
    if (f.claims.size() > kClaimsHeld) std::erase_if(f.claims, [&](const auto& kv) { return kv.second.until <= t; });
    for (const auto& d : drops) {
      const auto it = f.claims.find(key_of(d));
      if (it != f.claims.end() && it->second.device == device) f.claims.erase(it);
    }
    for (const auto& a : asks) {
      out.emplace_back();
      if (!sane_ref(a)) continue;  // mine: nothing to say about it
      const std::string key = key_of(a);
      if (const auto d = f.done.find(key); d != f.done.end()) {
        checks.push_back({out.size() - 1, key, d->second});
        continue;
      }
      auto& c = f.claims[key];
      if (c.device != device && c.until > t) {
        out.back().k = asset_claim::kind::busy;
        out.back().by = c.label;
        continue;
      }
      // Asking again does not make a claim last longer: only its bytes arriving do (alive). A
      // device whose runs keep ending before it sends (a phone left after a minute) holds a file
      // for kClaimSeconds from its first question at most, never for good.
      if (c.device == device && c.until > t) continue;
      c.device = device;
      c.label = std::string(label);
      c.until = t + std::chrono::seconds(kClaimSeconds);
    }
  }
  // Still there, and still those bytes: its size, then its time as recorded, else its hash. Hashed
  // at most kHashBytesAtOnce in one answer, so a device's question is answered in seconds (a
  // folder moved to a new disk has every time changed); the rest are "busy", asked again later.
  std::vector<std::string> gone;
  struct hashed_as {
    std::string key;
    std::int64_t mtime_ns, created;
    io::file_id id;
  };
  std::vector<hashed_as> verified;  // the file as it was hashed
  std::uint64_t hashed = 0;
  for (auto& c : checks) {
    const auto st = io::stat_beneath(root.path, c.e.rel);
    bool there = st && !st->is_directory && st->size == c.e.size;
    asset_claim& a = out[c.at];
    io::file_id id_now{};
    if (there) id_now = id_of(root, c.e.rel);
    const bool unchanged = there && c.e.mtime_ns != 0 && st->mtime_ns == c.e.mtime_ns && c.e.id.known() &&
                           id_now == c.e.id && st->created_unix == c.e.created;
    if (there && !unchanged) {
      if (hashed > 0 && hashed + c.e.size > kHashBytesAtOnce) {
        a.k = asset_claim::kind::busy;  // not looked at yet: come back to it
        continue;
      }
      hashed += c.e.size;
      const std::string path = io::join_path(root.path, io::native_relative(c.e.rel));
      there = cache ? cache->same_file(path, c.e.size, c.e.hash) : same_file(path, c.e.size, c.e.hash);
      if (there) verified.push_back({c.key, st->mtime_ns, st->created_unix, id_now});
    }
    if (there) {
      a.k = asset_claim::kind::done;
      a.rel = c.e.rel;
      a.size = c.e.size;
      a.hash = c.e.hash;
      a.by = c.e.by;
      a.other = c.e.device != device;
    } else {
      gone.push_back(c.key);
    }
  }
  if (!verified.empty() || !gone.empty()) {
    std::lock_guard lock(m_);
    folder& f = load(root);
    // Hashed and found the same: its time now is the one to trust next time (no hash again).
    for (const auto& v : verified) {
      const auto d = f.done.find(v.key);
      if (d == f.done.end()) continue;
      for (const auto& c : checks) {
        if (c.key != v.key || d->second.rel != c.e.rel || d->second.hash != c.e.hash) continue;
        d->second.mtime_ns = v.mtime_ns;
        d->second.created = v.created;
        d->second.id = v.id;
      }
    }
    // Deleted from the folder (or changed there): copied back by whoever asks first.
    const auto t = clock();
    for (std::size_t i = 0, g = 0; i < checks.size(); ++i) {
      if (g >= gone.size() || checks[i].key != gone[g]) continue;
      ++g;
      // Delivered again since it was looked at (another device, between the two locks): kept.
      if (const auto d = f.done.find(checks[i].key);
          d != f.done.end() && (d->second.rel != checks[i].e.rel || d->second.hash != checks[i].e.hash)) {
        continue;
      }
      f.done.erase(checks[i].key);
      asset_claim& a = out[checks[i].at];
      auto& c = f.claims[checks[i].key];
      if (c.device != device && c.until > t) {
        a.k = asset_claim::kind::busy;
        a.by = c.label;
        continue;
      }
      c.device = device;
      c.label = std::string(label);
      c.until = t + std::chrono::seconds(kClaimSeconds);
    }
  }
  return out;
}

void who_has::alive(const root_config& root, const asset_ref& ref, const device_key& device, std::string_view label) {
  if (!sane_ref(ref)) return;
  std::lock_guard lock(m_);
  folder& f = load(root);
  auto& c = f.claims[key_of(ref)];
  // Another device's claim is not taken over: its write goes on and the first to finish places it.
  if (c.device != device && c.until > clock()) return;
  c.device = device;
  c.label = std::string(label);
  c.until = clock() + std::chrono::seconds(kClaimSeconds);
}

void who_has::delivered(const root_config& root, const asset_ref& ref, const std::string& rel, std::uint64_t size,
                        const std::string& hash, const device_key& device, std::string_view label) {
  if (!sane_ref(ref) || !driftwire::safe_relative(rel)) return;
  // The service has just checked these bytes against `hash` (its commit, or its same-file check).
  const auto st = io::stat_beneath(root.path, rel);
  const io::file_id id = st ? id_of(root, rel) : io::file_id{};
  std::lock_guard lock(m_);
  folder& f = load(root);
  const std::string key = key_of(ref);
  f.claims.erase(key);
  if (const auto d = f.done.find(key); d != f.done.end() && d->second.rel == rel && d->second.hash == hash) {
    // Already known there (a device offering a file another sent): the file as it is now.
    d->second.mtime_ns = st ? st->mtime_ns : 0;
    d->second.created = st ? st->created_unix : 0;
    d->second.id = id;
    return;
  }
  // Another photo's record at this place no longer vouches for what is there by its time alone
  // (a file system may give the new file the old one's number, and both were dated the same):
  // the next question about it hashes.
  for (auto& [other, d] : f.done) {
    if (other != key && d.rel == rel) d.mtime_ns = 0;
  }
  entry e;
  e.rel = rel;
  e.hash = hash;
  e.size = size;
  e.by = std::string(label);
  e.device = device;
  e.mtime_ns = st ? st->mtime_ns : 0;
  e.created = st ? st->created_unix : 0;
  e.id = id;
  json::writer w;
  w.begin_object().key("t").string("d").key("a").string(ref.asset).key("n").string(ref.name).key("r").string(rel)
      .key("s").integer(static_cast<std::int64_t>(size)).key("h").string(hash).key("b").string(e.by)
      .key("k").string(hex(device)).key("m").integer(e.mtime_ns).end_object();
  append(root, w.take());
  f.done[key] = std::move(e);
}

bool who_has::stamp_file(const root_config& root, const std::string& rel, std::int64_t taken) {
  if (!driftwire::safe_relative(rel)) return false;
  const auto before = io::stat_beneath(root.path, rel);
  const bool ok = set_time(io::join_path(root.path, io::native_relative(rel)), taken);
  std::lock_guard lock(m_);
  folder& f = load(root);
  const auto it = f.stamps.find(rel);
  if (ok) {
    if (it != f.stamps.end()) {
      f.stamps.erase(it);
      json::writer w;
      w.begin_object().key("t").string("x").key("r").string(rel).end_object();
      append(root, w.take());
    }
    follow_time(root, f, rel, before ? before->mtime_ns : 0);
  } else if (it == f.stamps.end() || it->second != taken) {
    f.stamps[rel] = taken;
    json::writer w;
    w.begin_object().key("t").string("u").key("r").string(rel).key("w").integer(taken).end_object();
    append(root, w.take());
  }
  return ok;
}

// A file's time was set: the records of it as it was just before (same place, same time, so the
// same bytes as recorded) follow, so "done" needs no hash. A record of other bytes once at that
// place (a copy deleted, and another photo of that name and size put there since) never does:
// it is hashed at its next question, and found not to be there.
void who_has::follow_time(const root_config& root, folder& f, const std::string& rel, std::int64_t before_ns) {
  if (before_ns == 0) return;
  const auto st = io::stat_beneath(root.path, rel);
  if (!st) return;
  const io::file_id id = id_of(root, rel);
  for (auto& [key, e] : f.done) {
    if (e.rel == rel && e.mtime_ns == before_ns && e.id.known() && e.id == id) e.mtime_ns = st->mtime_ns;
  }
}

std::uint64_t who_has::retry_locked(const root_config& root, folder& f) {
  std::size_t tried = 0;
  for (auto it = f.stamps.begin(); it != f.stamps.end() && tried < kStampsAtOnce;) {
    ++tried;
    const std::string path = io::join_path(root.path, io::native_relative(it->first));
    const auto st = io::stat_beneath(root.path, it->first);
    if (!st) {
      // Gone from the folder: nothing left to date.
      json::writer w;
      w.begin_object().key("t").string("x").key("r").string(it->first).end_object();
      append(root, w.take());
      it = f.stamps.erase(it);
      continue;
    }
    if (st->mtime_unix == it->second || set_time(path, it->second)) {
      follow_time(root, f, it->first, st->mtime_ns);
      json::writer w;
      w.begin_object().key("t").string("x").key("r").string(it->first).end_object();
      append(root, w.take());
      it = f.stamps.erase(it);
      continue;
    }
    ++it;
  }
  return f.stamps.size();
}

std::uint64_t who_has::retry_stamps(const root_config& root) {
  std::lock_guard lock(m_);
  folder& f = load(root);
  return retry_locked(root, f);
}

}  // namespace mv::driftwire::serve::backup
