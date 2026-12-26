// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addon/sensitive_keys_writer.h"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "addon/sensitive_set.h"
#include "io/file_port.h"
#include "io/sensitive_keys.h"

namespace mv::addon {
namespace {

namespace keys = io::sensitive_keys;

struct remembered {
  std::uint64_t size = 0;
  std::int64_t mtime_ns = 0;
  keys::key k{};
};

struct state {
  std::mutex m;
  std::condition_variable idle_cv;
  std::string dir;
  bool queued = false;
  bool busy = false;
  // The worker's own (only it touches these).
  keys::salt salt{};
  std::string salt_dir;
  std::map<std::string, remembered, std::less<>> known;
  std::vector<keys::key> written;
  bool have_written = false;
};

state& g() {
  static state* s = new state();  // never destroyed: the worker may outlive statics
  return *s;
}

// A file's own path, not an index key such as photos:... (a library item
// has no file a handler is asked about).
bool is_file_path(std::string_view p) {
#if defined(_WIN32)
  return (p.size() > 2 && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) || p.starts_with("\\\\");
#else
  return p.starts_with('/');
#endif
}

void write_once(state& s, const std::string& dir) {
  std::vector<std::string> paths;
  const sensitive_state now = sensitive_snapshot(paths);
  if (now == sensitive_state::none) return;
  if (now == sensitive_state::off) {
    (void)keys::remove_keys(dir);
    s.known.clear();
    s.written.clear();
    s.have_written = false;
    return;
  }
  if (s.salt_dir != dir) {
    auto salt = keys::load_or_make_salt(dir);
    if (!salt) return;
    s.salt = *salt;
    s.salt_dir = dir;
    s.known.clear();
    s.have_written = false;
  }
  std::vector<keys::key> out;
  out.reserve(paths.size());
  std::map<std::string, remembered, std::less<>> next;
  for (const std::string& p : paths) {
    if (!is_file_path(p)) continue;
    auto st = io::stat_path(p);
    if (!st || st->is_directory) continue;
    auto it = s.known.find(p);
    if (it != s.known.end() && it->second.size == st->size && it->second.mtime_ns == st->mtime_ns) {
      out.push_back(it->second.k);
      next.emplace(p, it->second);
      continue;
    }
    auto k = keys::key_of_file(s.salt, p, keys::kNative);
    if (!k) continue;
    out.push_back(*k);
    next.emplace(p, remembered{st->size, st->mtime_ns, *k});
  }
  s.known = std::move(next);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  if (s.have_written && out == s.written && io::stat_path(io::join_path(dir, keys::kKeysName))) return;
  if (keys::write_keys(dir, s.salt, keys::kNative, out)) {
    s.written = std::move(out);
    s.have_written = true;
  }
}

void run() {
  state& s = g();
  for (;;) {
    std::string dir;
    {
      std::lock_guard lock(s.m);
      if (!s.queued || s.dir.empty()) {
        s.queued = false;
        s.busy = false;
        s.idle_cv.notify_all();
        return;
      }
      s.queued = false;
      dir = s.dir;
    }
    try {
      write_once(s, dir);
    } catch (...) {
      // Out of memory or the like: the handlers keep what they had.
    }
  }
}

}  // namespace

void set_sensitive_keys_dir(std::string dir) {
  state& s = g();
  std::lock_guard lock(s.m);
  s.dir = std::move(dir);
}

void note_sensitive_changed() noexcept {
  state& s = g();
  std::unique_lock lock(s.m, std::defer_lock);
  try {
    lock.lock();
    if (s.dir.empty()) return;
    s.queued = true;
    if (s.busy) return;
    s.busy = true;
    std::thread(run).detach();
  } catch (...) {
    if (lock.owns_lock()) s.busy = false;  // no thread: the next note tries again
  }
}

void wait_sensitive_keys_idle_for_tests() {
  state& s = g();
  std::unique_lock lock(s.m);
  s.idle_cv.wait(lock, [&] { return !s.busy; });
}

}  // namespace mv::addon
