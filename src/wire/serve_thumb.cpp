// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wire/serve_thumb.h"

#include <sodium.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace mv::driftwire::serve::thumbs {

namespace fs = std::filesystem;

namespace {

fs::path fs_path(const std::string& s) { return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size())); }

std::string utf8_of(const fs::path& p) {
  const std::u8string u = p.u8string();
  return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

std::uint32_t clamp_edge(std::uint32_t edge) noexcept { return std::clamp(edge, kMinThumbEdge, kMaxThumbEdge); }

// A made file that is a JPEG of a sane size: what a maker wrote, checked before it is kept.
bool looks_like_jpeg(const fs::path& p, std::uint64_t& bytes) {
  std::error_code ec;
  bytes = fs::file_size(p, ec);
  if (ec || bytes < 4 || bytes > kMaxThumbBytes) return false;
  std::ifstream f(p, std::ios::binary);
  unsigned char head[2] = {0, 0};
  f.read(reinterpret_cast<char*>(head), 2);
  return f && head[0] == 0xFF && head[1] == 0xD8;
}

}  // namespace

std::string cache_key(const source& s, std::uint32_t edge) {
  std::string in;
  auto put = [&in](std::string_view v) {
    in += std::to_string(v.size());
    in += ':';
    in += v;
  };
  put("thumb");
  put(s.root_id);
  put(s.rel);
  put(std::to_string(s.size));
  put(std::to_string(s.mtime));
  put(std::to_string(clamp_edge(edge)));
  put(std::to_string(kFormat));
  unsigned char h[16];
  crypto_generichash(h, sizeof h, reinterpret_cast<const unsigned char*>(in.data()), in.size(), nullptr, 0);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (unsigned char b : h) {
    out += kHex[b >> 4];
    out += kHex[b & 15];
  }
  return out;
}

struct service::state {
  options o;
  fs::path dir;

  struct job {
    std::string key;
    source src;
    std::uint32_t edge = 0;
    std::vector<done_cb> waiting;
  };

  mutable std::mutex m;
  std::condition_variable cv;
  std::deque<job> queue;                           // under m; the newest at the front
  std::map<std::string, std::vector<done_cb>> running;  // under m: keys being made now, and who else waits
  stats st;                                        // under m
  bool stopping = false;                           // under m
  std::uint64_t generation = 0;                    // under m: bumped by purge
  std::uint64_t serial = 0;                        // under m: unfinished files' names
  std::vector<std::thread> workers;

  fs::path file_of(const std::string& key) const { return dir / key.substr(0, 2) / (key + ".jpg"); }
  fs::path none_of(const std::string& key) const { return dir / key.substr(0, 2) / (key + ".none"); }

  std::uint64_t scan(std::vector<std::pair<fs::path, fs::file_time_type>>* out, std::uint64_t* sizes = nullptr) const {
    std::error_code ec;
    std::uint64_t total = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      const auto bytes = it->file_size(ec);
      if (ec) continue;
      total += bytes;
      if (out && it->path().extension() == ".jpg") out->push_back({it->path(), it->last_write_time(ec)});
    }
    if (sizes) *sizes = total;
    return total;
  }

  // Oldest-used files go until the cache is under nine tenths of its bound; `keep` (the one
  // just made) stays whatever the bound.
  void trim_locked(const fs::path& keep) {
    if (st.cached_bytes <= o.max_bytes) return;
    std::vector<std::pair<fs::path, fs::file_time_type>> all;
    st.cached_bytes = scan(&all);
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    const std::uint64_t goal = o.max_bytes / 10 * 9;
    std::error_code ec;
    for (const auto& [p, used] : all) {
      if (st.cached_bytes <= goal) break;
      if (p == keep) continue;
      const auto bytes = fs::file_size(p, ec);
      if (ec) continue;
      if (fs::remove(p, ec)) st.cached_bytes -= std::min<std::uint64_t>(st.cached_bytes, bytes);
    }
  }

  void loop() {
    for (;;) {
      job j;
      std::uint64_t gen = 0;
      std::string part;
      {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return stopping || !queue.empty(); });
        if (stopping) return;
        j = std::move(queue.front());
        queue.pop_front();
        running[j.key] = std::move(j.waiting);
        gen = generation;
        part = utf8_of(dir / "tmp" / (j.key + "." + std::to_string(++serial) + ".part"));
      }
      std::error_code ec;
      fs::create_directories(fs_path(part).parent_path(), ec);
      const made r = o.make(j.src.path, j.edge, part);
      outcome out = outcome::failed;
      std::string file;
      {
        std::lock_guard lock(m);
        const fs::path final_path = file_of(j.key);
        std::uint64_t bytes = 0;
        if (gen != generation) {
          out = outcome::off;  // purged while it was made
        } else if (r == made::ok && looks_like_jpeg(fs_path(part), bytes)) {
          fs::create_directories(final_path.parent_path(), ec);
          fs::rename(fs_path(part), final_path, ec);
          if (!ec) {
            out = outcome::ok;
            file = utf8_of(final_path);
            ++st.made;
            st.cached_bytes += bytes;
            trim_locked(final_path);
          }
        } else if (r == made::not_a_picture) {
          out = outcome::not_a_picture;
          ++st.not_pictures;
          fs::create_directories(final_path.parent_path(), ec);
          std::ofstream(none_of(j.key), std::ios::binary | std::ios::trunc);
        }
        if (out == outcome::failed) ++st.failed;
      }
      fs::remove(fs_path(part), ec);
      std::vector<done_cb> cbs;
      {
        std::lock_guard lock(m);
        auto it = running.find(j.key);
        if (it != running.end()) {
          cbs = std::move(it->second);
          running.erase(it);
        }
      }
      for (auto& cb : cbs) cb(out, file);
    }
  }
};

std::unique_ptr<service> service::start(options o) {
  if (!o.make || o.cache_dir.empty()) return nullptr;
  std::unique_ptr<service> s(new service());
  s->st_ = std::make_shared<state>();
  s->st_->o = std::move(o);
  s->st_->dir = fs_path(s->st_->o.cache_dir);
  std::error_code ec;
  fs::create_directories(s->st_->dir, ec);
  if (!fs::is_directory(s->st_->dir, ec)) return nullptr;
  fs::permissions(s->st_->dir, fs::perms::owner_all, fs::perm_options::replace, ec);
  fs::remove_all(s->st_->dir / "tmp", ec);  // unfinished files of a run that ended mid-job
  s->st_->st.cached_bytes = s->st_->scan(nullptr);
  const int n = std::clamp(s->st_->o.workers, 1, 8);
  for (int i = 0; i < n; ++i) s->st_->workers.emplace_back([st = s->st_.get()] { st->loop(); });
  return s;
}

service::~service() {
  std::deque<state::job> left;
  {
    std::lock_guard lock(st_->m);
    st_->stopping = true;
    left.swap(st_->queue);
  }
  st_->cv.notify_all();
  for (auto& w : st_->workers) {
    if (w.joinable()) w.join();
  }
  for (auto& j : left) {
    for (auto& cb : j.waiting) cb(outcome::off, {});
  }
}

void service::thumb(const source& s, std::uint32_t edge, done_cb done) {
  edge = clamp_edge(edge);
  const std::string key = cache_key(s, edge);
  const fs::path file = st_->file_of(key);
  std::error_code ec;
  outcome now = outcome::failed;
  bool answered = false;
  std::vector<done_cb> dropped;
  {
    std::lock_guard lock(st_->m);
    if (st_->stopping) {
      now = outcome::off;
      answered = true;
    } else if (fs::is_regular_file(file, ec)) {
      // Used now: the last to go when the cache trims.
      fs::last_write_time(file, fs::file_time_type::clock::now(), ec);
      ++st_->st.hits;
      now = outcome::ok;
      answered = true;
    } else if (fs::exists(st_->none_of(key), ec)) {
      now = outcome::not_a_picture;
      answered = true;
    } else if (auto r = st_->running.find(key); r != st_->running.end()) {
      r->second.push_back(std::move(done));
      return;
    } else {
      auto it = std::find_if(st_->queue.begin(), st_->queue.end(), [&](const state::job& j) { return j.key == key; });
      state::job j;
      if (it != st_->queue.end()) {
        j = std::move(*it);
        st_->queue.erase(it);
      } else {
        j.key = key;
        j.src = s;
        j.edge = edge;
      }
      j.waiting.push_back(std::move(done));
      st_->queue.push_front(std::move(j));
      while (st_->queue.size() > kMaxQueued) {
        for (auto& cb : st_->queue.back().waiting) dropped.push_back(std::move(cb));
        st_->queue.pop_back();
      }
    }
  }
  if (answered) {
    done(now, now == outcome::ok ? utf8_of(file) : std::string());
    return;
  }
  st_->cv.notify_one();
  for (auto& cb : dropped) cb(outcome::busy, {});
}

void service::purge() {
  std::deque<state::job> left;
  {
    std::lock_guard lock(st_->m);
    ++st_->generation;
    left.swap(st_->queue);
    std::error_code ec;
    for (auto it = fs::directory_iterator(st_->dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
      std::error_code rec;
      fs::remove_all(it->path(), rec);
    }
    st_->st.cached_bytes = 0;
  }
  for (auto& j : left) {
    for (auto& cb : j.waiting) cb(outcome::off, {});
  }
}

stats service::now() const {
  std::lock_guard lock(st_->m);
  return st_->st;
}

}  // namespace mv::driftwire::serve::thumbs
