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
      e.mtime_ns = doc->integer("m").value_or(0);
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

std::vector<claim_answer> who_has::claim(const root_config& root, const device_key& device, std::string_view label,
                                         const std::vector<asset_ref>& asks, const std::vector<asset_ref>& drops,
                                         book* cache) {
  std::vector<claim_answer> out;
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
        out.back().k = claim_answer::kind::busy;
        out.back().by = c.label;
        continue;
      }
      c.device = device;
      c.label = std::string(label);
      c.until = t + std::chrono::seconds(kClaimSeconds);
    }
  }
  // Still there, and still those bytes: its size, then its time as recorded, else its hash.
  std::vector<std::string> gone;
  for (auto& c : checks) {
    const auto st = io::stat_beneath(root.path, c.e.rel);
    bool there = st && !st->is_directory && st->size == c.e.size;
    if (there && (c.e.mtime_ns == 0 || st->mtime_ns != c.e.mtime_ns)) {
      const std::string path = io::join_path(root.path, io::native_relative(c.e.rel));
      there = cache ? cache->same_file(path, c.e.size, c.e.hash) : same_file(path, c.e.size, c.e.hash);
    }
    claim_answer& a = out[c.at];
    if (there) {
      a.k = claim_answer::kind::done;
      a.rel = c.e.rel;
      a.size = c.e.size;
      a.hash = c.e.hash;
      a.by = c.e.by;
      a.other = c.e.device != device;
    } else {
      gone.push_back(c.key);
    }
  }
  if (!gone.empty()) {
    // Deleted from the folder (or changed there): copied back by whoever asks first.
    std::lock_guard lock(m_);
    folder& f = load(root);
    const auto t = clock();
    for (std::size_t i = 0, g = 0; i < checks.size(); ++i) {
      if (g >= gone.size() || checks[i].key != gone[g]) continue;
      ++g;
      f.done.erase(checks[i].key);
      claim_answer& a = out[checks[i].at];
      auto& c = f.claims[checks[i].key];
      if (c.device != device && c.until > t) {
        a.k = claim_answer::kind::busy;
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
  const auto st = io::stat_beneath(root.path, rel);
  std::lock_guard lock(m_);
  folder& f = load(root);
  const std::string key = key_of(ref);
  f.claims.erase(key);
  if (const auto d = f.done.find(key); d != f.done.end() && d->second.rel == rel && d->second.hash == hash) {
    // Already known there (a device offering a file another sent): its time as it is now.
    if (st) d->second.mtime_ns = st->mtime_ns;
    return;
  }
  entry e;
  e.rel = rel;
  e.hash = hash;
  e.size = size;
  e.by = std::string(label);
  e.device = device;
  e.mtime_ns = st ? st->mtime_ns : 0;
  json::writer w;
  w.begin_object().key("t").string("d").key("a").string(ref.asset).key("n").string(ref.name).key("r").string(rel)
      .key("s").integer(static_cast<std::int64_t>(size)).key("h").string(hash).key("b").string(e.by)
      .key("k").string(hex(device)).key("m").integer(e.mtime_ns).end_object();
  append(root, w.take());
  f.done[key] = std::move(e);
}

bool who_has::stamp_file(const root_config& root, const std::string& rel, std::int64_t taken) {
  if (!driftwire::safe_relative(rel)) return false;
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
    // Its time moved: the register's record of it follows, so "done" needs no hash.
    for (auto& [key, e] : f.done) {
      if (e.rel != rel) continue;
      if (const auto st = io::stat_beneath(root.path, rel)) e.mtime_ns = st->mtime_ns;
    }
  } else if (it == f.stamps.end() || it->second != taken) {
    f.stamps[rel] = taken;
    json::writer w;
    w.begin_object().key("t").string("u").key("r").string(rel).key("w").integer(taken).end_object();
    append(root, w.take());
  }
  return ok;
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
