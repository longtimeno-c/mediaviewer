// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addon/sensitive_set.h"

#include "addon/sensitive_keys_writer.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <set>
#include <shared_mutex>

namespace mv::addon {

namespace {

struct state {
  std::shared_mutex source_m;  // shared while a call is inside the source
  sensitive_source source;
  std::mutex set_m;            // the copy and the reveals (a leaf)
  std::vector<std::string> paths;
  std::uint64_t seen = 0;      // the pack's generation `paths` is from
  std::set<std::string, std::less<>> revealed;
  std::atomic<std::uint64_t> local{1};  // moves on a reveal, a publish, a retract
};

state& g() {
  static state* s = new state();  // never destroyed: hosts call at exit
  return *s;
}

// Fetches the set when the pack's generation moved. Not under set_m while
// the pack runs.
void refresh() {
  state& s = g();
  std::shared_lock src(s.source_m);
  if (!s.source) return;
  const std::uint64_t now = s.source.generation();
  {
    std::lock_guard lock(s.set_m);
    if (now == s.seen) return;
  }
  std::vector<std::string> paths;
  std::uint64_t gen = now;
  const bool ok = s.source.each(
      [&](const char* p) {
        if (p) paths.emplace_back(p);
        return true;
      },
      &gen);
  if (!ok) return;
  std::sort(paths.begin(), paths.end());
  std::lock_guard lock(s.set_m);
  s.paths = std::move(paths);
  s.seen = gen;
}

bool contains(const std::vector<std::string>& v, std::string_view p) {
  auto it = std::lower_bound(v.begin(), v.end(), p, [](const std::string& a, std::string_view b) { return a < b; });
  return it != v.end() && *it == p;
}

}  // namespace

sensitive_source ai_sensitive(const mv_ai_api* api) {
  sensitive_source out;
  if (!api || api->struct_size < offsetof(mv_ai_api, sensitive_generation) + sizeof(api->sensitive_generation) ||
      !api->each_sensitive || !api->sensitive_generation) {
    return out;
  }
  void* ctx = api->ctx;
  auto each = api->each_sensitive;
  auto gen = api->sensitive_generation;
  out.each = [ctx, each](const std::function<bool(const char*)>& visit, std::uint64_t* generation) {
    struct box {
      const std::function<bool(const char*)>* visit;
    } b{&visit};
    const mv_status st = each(
        ctx,
        [](void* user, const char* path) -> int32_t {
          return (*static_cast<box*>(user)->visit)(path) ? 1 : 0;
        },
        &b, generation);
    return st == MV_OK;
  };
  out.generation = [ctx, gen] { return gen(ctx); };
  return out;
}

void publish_sensitive(sensitive_source source) {
  state& s = g();
  const bool attached = static_cast<bool>(source);
  {
    std::unique_lock src(s.source_m);
    s.source = std::move(source);
  }
  {
    std::lock_guard lock(s.set_m);
    s.paths.clear();
    s.seen = 0;
  }
  s.local.fetch_add(1);
  // A pack attaching may already have a set (its event can come first).
  if (attached) note_sensitive_changed();
}

void retract_sensitive() noexcept { publish_sensitive({}); }

sensitive_state sensitive_snapshot(std::vector<std::string>& out) {
  refresh();
  state& s = g();
  std::uint64_t gen = 0;
  {
    std::shared_lock src(s.source_m);
    if (!s.source) return sensitive_state::none;
    gen = s.source.generation();
  }
  if (gen == 0) return sensitive_state::off;  // mv_ai_api: 0 while the setting is off
  std::lock_guard lock(s.set_m);
  if (s.seen == 0) return sensitive_state::none;
  out = s.paths;
  return sensitive_state::on;
}

bool is_sensitive(std::string_view path) {
  refresh();
  state& s = g();
  std::lock_guard lock(s.set_m);
  return contains(s.paths, path) && s.revealed.find(path) == s.revealed.end();
}

bool sensitive_enabled() {
  refresh();
  state& s = g();
  std::lock_guard lock(s.set_m);
  return s.seen != 0;
}

bool in_sensitive_set(std::string_view path) {
  refresh();
  state& s = g();
  std::lock_guard lock(s.set_m);
  return contains(s.paths, path);
}

std::uint64_t sensitive_generation() {
  refresh();
  state& s = g();
  std::lock_guard lock(s.set_m);
  // Both halves: the pack's set and this run's reveals.
  return s.seen * 1000003ull + s.local.load();
}

void reveal_sensitive(std::string_view path, bool revealed) {
  state& s = g();
  {
    std::lock_guard lock(s.set_m);
    if (revealed) {
      s.revealed.emplace(path);
    } else if (auto it = s.revealed.find(path); it != s.revealed.end()) {
      s.revealed.erase(it);
    }
  }
  s.local.fetch_add(1);
}

bool is_revealed(std::string_view path) {
  state& s = g();
  std::lock_guard lock(s.set_m);
  return s.revealed.find(path) != s.revealed.end();
}

void reset_sensitive_for_tests() noexcept {
  retract_sensitive();
  state& s = g();
  std::lock_guard lock(s.set_m);
  s.revealed.clear();
}

}  // namespace mv::addon
