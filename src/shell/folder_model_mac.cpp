// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/folder_model_mac.h"

#include <algorithm>
#include <utility>

#include "abi/addon_media.h"
#include "addon/sensitive_set.h"
#include "core/trace.h"
#include "image/page_thumbs.h"
#include "image/sensitive_blur.h"
#include "image/thumb.h"
#include "io/file.h"
#include "io/file_port.h"
#include "io/paths.h"
#include "player/poster.h"
#include "remote/key.h"
#include "shell/media_kind.h"

namespace mv::shell {

folder_model::folder_model() : state_(std::make_shared<shared_state>()) {}

folder_model::~folder_model() { close(); }

expected folder_model::open(std::string_view dir_utf8, job_system& jobs) noexcept {
  if (dir_utf8.empty()) return err(status::invalid_arg);
  std::lock_guard<std::mutex> ops(ops_mutex_);
  jobs_ = &jobs;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->dir.assign(dir_utf8);
    // A result list's items are not this folder's: never let a relist that
    // has not landed yet be read as them.
    if (state_->is_list) state_->items.clear();
    state_->is_list = false;
    state_->list_title.clear();
    state_->moments.clear();
    state_->generation.fetch_add(1, std::memory_order_acq_rel);
    state_->drop_wanted_locked();
  }

  // The cache lives in ~/Library/Caches, not in dir_utf8: the browsed folder
  // is the user's, and thumbnails written there would appear in its own
  // listing (and be thumbnailed in turn).
  auto cache = io::thumb_cache_dir();
  if (!cache) return err(cache.error());
  if (auto opened = state_->thumbs.open(cache.value()); !opened) return opened;
  if (auto started = watcher_.start(dir_utf8, &folder_model::watch_callback, this); !started) {
    state_->thumbs.close();
    return started;
  }

  // List here, on the worker open() already runs on (the host never calls it
  // on the UI thread), rather than queueing a second job behind the thumbnail
  // sweep. The watcher is already running, so nothing added from here on is
  // missed.
  (void)relist_now(*state_, std::string(dir_utf8));
  return {};
}

expected folder_model::open_list(std::string title_utf8, std::vector<list_entry> entries,
                                 job_system& jobs, std::vector<io::subdir_entry> subfolders) noexcept {
  std::lock_guard<std::mutex> ops(ops_mutex_);
  jobs_ = &jobs;
  // Nothing to watch: a result list changes only when the user searches again.
  watcher_.stop();
  std::uint64_t mine = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->dir.clear();  // a queued relist of the old folder now drops itself
    mine = state_->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    state_->drop_wanted_locked();
  }
  auto cache = io::thumb_cache_dir();
  if (!cache) return err(cache.error());
  if (!state_->thumbs.is_open()) {
    if (auto opened = state_->thumbs.open(cache.value()); !opened) return opened;
  }
  // One stat per result: size and mtime key the thumbnail cache. A file
  // deleted or moved since it was indexed simply drops out.
  std::vector<io::dir_entry> items;
  std::vector<std::int64_t> moments;
  items.reserve(entries.size());
  moments.reserve(entries.size());
  for (list_entry& e : entries) {
    io::dir_entry d;
    if (e.is_virtual) {
      // docs/design/26: no file to stat; the provider's name and stamp stand.
      if (e.name_utf8.empty()) continue;
      d.name_utf8 = std::move(e.name_utf8);
      d.size = e.size;
      d.mtime_unix = e.mtime_unix;
    } else {
      auto st = io::stat_path(e.path_utf8);
      if (!st || st.value().is_directory) continue;
      d.name_utf8 = std::string(io::file_name_of(e.path_utf8));
      d.size = st.value().size;
      d.mtime_unix = st.value().mtime_unix;
    }
    d.path_utf8 = std::move(e.path_utf8);
    items.push_back(std::move(d));
    moments.push_back(e.moment_ms);
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    // close() may have moved the model on while the stats ran (it does not
    // take ops_mutex_): it wins, rather than a list marked open over it.
    if (state_->generation.load(std::memory_order_acquire) != mine) return {};
    state_->is_list = true;
    state_->list_title = std::move(title_utf8);
    state_->items = std::move(items);
    state_->moments = std::move(moments);
    state_->subdirs = std::move(subfolders);
    state_->files.clear();
  }
  state_->changed.store(true, std::memory_order_release);
  if (state_->notify) state_->notify(state_->notify_user);
  return {};
}

bool folder_model::insert_virtual(std::string_view after_path, list_entry entry) {
  if (!entry.is_virtual || entry.path_utf8.empty() || entry.name_utf8.empty()) return false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->is_list) return false;
    std::vector<io::dir_entry>& items = state_->items;
    std::size_t at = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (items[i].path_utf8 == entry.path_utf8) return false;
      if (at == 0 && items[i].path_utf8 == after_path) at = i + 1;
    }
    if (at == 0) return false;
    io::dir_entry d;
    d.path_utf8 = std::move(entry.path_utf8);
    d.name_utf8 = std::move(entry.name_utf8);
    d.size = entry.size;
    d.mtime_unix = entry.mtime_unix;
    items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), std::move(d));
    std::vector<std::int64_t>& moments = state_->moments;  // one per item
    moments.insert(moments.begin() + static_cast<std::ptrdiff_t>(std::min(at, moments.size())), entry.moment_ms);
  }
  state_->changed.store(true, std::memory_order_release);
  if (state_->notify) state_->notify(state_->notify_user);
  return true;
}

folder_model::listing folder_model::snapshot() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  listing out;
  out.items = state_->items;
  out.subdirs = state_->subdirs;
  out.files = state_->files;
  out.is_list = state_->is_list;
  if (state_->is_list) {
    out.moments = state_->moments;
    out.title = state_->list_title;
  }
  out.dir = state_->dir;
  return out;
}

void folder_model::set_changed_notify(changed_fn fn, void* user) noexcept {
  state_->notify = fn;
  state_->notify_user = user;
}

void folder_model::set_virtual_items(std::string prefix, virtual_thumb_fn thumb) noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto& v = state_->virtual_providers;
  if (prefix.empty()) {
    v.clear();
    return;
  }
  std::erase_if(v, [&](const auto& p) { return p.first == prefix; });
  if (thumb) v.emplace_back(std::move(prefix), std::move(thumb));
}

const folder_model::virtual_thumb_fn* folder_model::shared_state::provider_of(std::string_view path) const noexcept {
  for (const auto& [prefix, fn] : virtual_providers) {
    if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0) return &fn;
  }
  return nullptr;
}

bool folder_model::is_virtual_path(std::string_view path_utf8) const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->provider_of(path_utf8) != nullptr;
}

status folder_model::relist_now(shared_state& state, const std::string& dir) {
  std::vector<io::dir_entry> files;
  auto listed = io::list_still_files(dir, &files);
  if (!listed) return listed.error();
  // A folder whose subfolders cannot be read still shows its files: the
  // tiles are additive.
  std::vector<io::subdir_entry> subdirs;
  if (auto subs = io::list_subfolders(dir)) subdirs = std::move(subs).value();
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    // The directory may have changed again (or closed) while this ran.
    if (state.dir != dir) return status::cancelled;
    state.items = std::move(listed).value();
    state.subdirs = std::move(subdirs);
    state.files = std::move(files);
  }
  state.changed.store(true, std::memory_order_release);
  if (state.notify) state.notify(state.notify_user);
  return status::ok;
}

void folder_model::shared_state::drop_wanted_locked() noexcept {
  for (auto& [path, token] : wanted) token->store(kWanted + 1, std::memory_order_release);
  wanted.clear();
}

void folder_model::thumb_gone(std::string_view path_utf8) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  auto it = state_->wanted.find(path_utf8);
  if (it == state_->wanted.end()) return;
  it->second->store(shared_state::kWanted + 1, std::memory_order_release);
  state_->wanted.erase(it);
}

void folder_model::close() noexcept {
  // Stops and joins the FSEvents watch thread first, so watch_callback (which
  // captures `this`, not shared_state) cannot fire again after this point.
  watcher_.stop();
  state_->thumbs.close();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->dir.clear();
    state_->items.clear();
    state_->subdirs.clear();
    state_->files.clear();
    state_->moments.clear();
    state_->list_title.clear();
    state_->is_list = false;
    state_->generation.fetch_add(1, std::memory_order_acq_rel);
    state_->drop_wanted_locked();
  }
  // Jobs already submitted to `jobs_` (relist/thumb) keep their own
  // std::shared_ptr<shared_state> and finish safely against it; this object
  // is free to be destroyed without waiting for them.
}

void folder_model::start_thumb_sweep(job_system& jobs, std::uint64_t cap_bytes, std::function<bool()> busy) {
  std::shared_ptr<shared_state> state = state_;
  job_system* pool = &jobs;
  (void)jobs.submit_at(
      background_generation,
      [state, pool, cap_bytes, busy = std::move(busy)](const job_context&) -> status {
        if (!state->thumbs.is_open()) {
          auto cache = io::thumb_cache_dir();
          if (!cache) return cache.error();
          if (auto opened = state->thumbs.open(cache.value()); !opened) return opened.error();
        }
        (void)state->thumbs.submit_sweep(
            *pool, cap_bytes, busy,
            [](result<image::thumb_sweep_stats> r) {
              if (!r) return;
              const image::thumb_sweep_stats& s = r.value();
              // Counts only: never a path or a name (rule 6).
              MV_LOG_INFO("thumb sweep: %llu rows and %llu files (%llu bytes) removed; %llu files "
                          "(%llu bytes) kept",
                          static_cast<unsigned long long>(s.rows_removed),
                          static_cast<unsigned long long>(s.files_removed),
                          static_cast<unsigned long long>(s.bytes_removed),
                          static_cast<unsigned long long>(s.files_kept),
                          static_cast<unsigned long long>(s.bytes_kept));
            },
            state);  // the pass keeps the cache alive, as a thumb job does
        return status::ok;
      });
}

void folder_model::stop_thumb_sweep() noexcept { state_->thumbs.stop_sweep(); }

expected folder_model::clear_thumb_cache() {
  if (!state_->thumbs.is_open()) {
    auto cache = io::thumb_cache_dir();
    if (!cache) return err(cache.error());
    if (auto opened = state_->thumbs.open(cache.value()); !opened) return opened;
  }
  return state_->thumbs.clear();
}

std::vector<io::dir_entry> folder_model::items() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->items;
}

std::vector<io::subdir_entry> folder_model::subfolders() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->subdirs;
}

std::string folder_model::directory() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->dir;
}

std::size_t folder_model::item_count() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->items.size();
}

bool folder_model::consume_changed() noexcept {
  return state_->changed.exchange(false, std::memory_order_acq_rel);
}

void folder_model::watch_callback(void* user) noexcept {
  static_cast<folder_model*>(user)->relist_async();
}

void folder_model::relist_async() {
  if (!jobs_) return;
  std::string dir_copy;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    dir_copy = state_->dir;
  }
  if (dir_copy.empty()) return;

  // Background generation (core/job_system.h): a relist triggered by a
  // filesystem event is not tied to the current view intent and must not be
  // abandoned just because the user arrowed to the next photo mid-scan.
  jobs_->submit_at(background_generation,
                   [state = state_, dir_copy](const job_context&) -> status {
                     return relist_now(*state, dir_copy);
                   });
}

void folder_model::request_summary(std::string dir_utf8, summary_ready_fn on_ready) {
  if (!jobs_) {
    if (on_ready) on_ready(std::move(dir_utf8), false, {});
    return;
  }
  // Same staleness rule as request_thumb: a tile asked for in one folder must
  // not report into the next one the user has already navigated to.
  const std::uint64_t requested_generation = state_->generation.load(std::memory_order_acquire);
  jobs_->submit_at(background_generation,
                   [state = state_, dir = std::move(dir_utf8), on_ready = std::move(on_ready),
                    requested_generation](const job_context&) -> status {
                     if (state->generation.load(std::memory_order_acquire) != requested_generation) {
                       if (on_ready) on_ready(dir, false, {});
                       return status::cancelled;
                     }
                     auto summary = io::summarize_dir(dir);
                     if (!summary) {
                       if (on_ready) on_ready(dir, false, {});
                       return summary.error();
                     }
                     if (on_ready) on_ready(dir, true, std::move(summary).value());
                     return status::ok;
                   });
}

std::string folder_model::cached_clip_thumb(const std::string& path_utf8, std::int64_t mtime_unix,
                                            std::uint64_t size, std::int64_t moment_ms) const {
  image::thumb_store& thumbs = state_->thumbs;
  if (moment_ms >= 0) {
    auto hit =
        thumbs.lookup_unverified(image::moment_thumb_key(path_utf8, moment_ms, mtime_unix, size));
    if (hit && !hit.value().empty()) return std::move(hit).value();
  }
  auto poster = thumbs.lookup_unverified(image::thumb_key{path_utf8, mtime_unix, size});
  if (poster && !poster.value().empty()) return std::move(poster).value();
  return {};
}

std::string folder_model::cached_page_thumb(const std::string& path_utf8, std::int64_t mtime_unix,
                                            std::uint64_t size, std::uint32_t page) const {
  auto hit = state_->thumbs.lookup_unverified(image::page_thumb_key(path_utf8, page, mtime_unix, size));
  return hit ? std::move(hit).value() : std::string();
}

void folder_model::request_thumb(std::string path_utf8, std::int64_t mtime_unix,
                                 std::uint64_t size, thumb_ready_fn on_ready,
                                 std::int64_t moment_ms) {
  if (!jobs_) {
    if (on_ready) on_ready(std::move(path_utf8), {});
    return;
  }

  // `thumbs` is one mutable object that open() re-points at a new directory's
  // cache DB on every call — a generation captured now and rechecked in the
  // job (see shared_state::generation) is what stops a job queued for the
  // directory open() when request_thumb() was called from mis-associating
  // its path with whatever directory's cache happens to be open by the time
  // the job actually runs.
  const std::uint64_t requested_generation = state_->generation.load(std::memory_order_acquire);
  // Issue #835: a virtual item's tile can be called off (thumb_gone, another folder) while it
  // waits or fetches; its provider sees that through the ctx it is given.
  std::shared_ptr<std::atomic<std::uint32_t>> wanted;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->provider_of(path_utf8) && state_->generation.load(std::memory_order_acquire) == requested_generation) {
      wanted = std::make_shared<std::atomic<std::uint32_t>>(shared_state::kWanted);
      auto& slot = state_->wanted[path_utf8];
      if (slot) slot->store(shared_state::kWanted + 1, std::memory_order_release);  // the older ask is replaced
      slot = wanted;
    }
  }

  // #833: a picture in the sensitive set gets its blurred copy instead,
  // made here on the pool thread from the tile (or "" when it cannot be:
  // the chrome's placeholder, never the picture).
  // Decided now, when the caller built its key (`#sensitive` or not), never
  // when the tile lands: Show pressed meanwhile must not store the picture
  // under the blurred key.
  if (on_ready) {
    const bool blur = addon::is_sensitive(path_utf8);
    on_ready = [state = state_, on = std::move(on_ready), mtime_unix, size, moment_ms, blur](std::string p,
                                                                                            std::string thumb) {
      if (!thumb.empty() && blur) {
        auto blurred = image::blurred_thumb_file(state->thumbs, p, mtime_unix, size, moment_ms, thumb);
        thumb = blurred ? std::move(blurred).value() : std::string();
      }
      on(std::move(p), std::move(thumb));
    };
  }

  // Captures `state_` (shared_ptr), never `this` — see the shared_state note
  // in folder_model_mac.h. The job outlives this folder_model if close()/the
  // destructor runs before it starts or finishes.
  // Another computer's file (a `remote:` key): its tile is a fetch over the network, the most
  // recent ask (the cells on screen now, the filmstrip around the photo) first, as Windows does
  // for visible tiles. A local file's or a Photos asset's keeps the lane's order.
  const bool newest_first = remote::is_key(path_utf8);
  const auto submit = [&](auto&& fn) {
    if (newest_first) {
      jobs_->submit_front(background_generation, std::forward<decltype(fn)>(fn));
    } else {
      jobs_->submit_at(background_generation, std::forward<decltype(fn)>(fn));
    }
  };
  submit([state = state_, path = std::move(path_utf8), mtime_unix, size,
                    on_ready = std::move(on_ready), requested_generation,
                    moment_ms, wanted](const job_context& ctx) -> status {
                     const auto stale = [&] {
                       return state->generation.load(std::memory_order_acquire) !=
                              requested_generation;
                     };
                     if (stale()) {
                       if (on_ready) on_ready(path, {});
                       return status::cancelled;
                     }

                     // docs/design/26: a virtual item (a Photos asset). Its row in the
                     // cache first (the pack stores moment rows under the same
                     // key); then the provider's picture, stored like a file's.
                     bool is_virtual = false;
                     virtual_thumb_fn virtual_thumb;
                     {
                       std::lock_guard<std::mutex> lock(state->mutex);
                       if (const virtual_thumb_fn* fn = state->provider_of(path)) {
                         is_virtual = true;
                         virtual_thumb = *fn;
                       }
                     }
                     if (is_virtual) {
                       if (moment_ms >= 0) {
                         const image::thumb_key mkey = image::moment_thumb_key(path, moment_ms, mtime_unix, size);
                         if (auto hit = state->thumbs.lookup(mkey); hit && !hit.value().empty()) {
                           if (on_ready) on_ready(path, hit.value());
                           return status::ok;
                         }
                       }
                       const image::thumb_key key{path, mtime_unix, size};
                       if (auto hit = state->thumbs.lookup(key); hit && !hit.value().empty()) {
                         if (on_ready) on_ready(path, hit.value());
                         return status::ok;
                       }
                       // Done with this ask, however it ends: no longer one to call off.
                       struct unlist {
                         shared_state& st;
                         const std::string& p;
                         const std::shared_ptr<std::atomic<std::uint32_t>>& token;
                         ~unlist() {
                           if (!token) return;
                           std::lock_guard<std::mutex> lock(st.mutex);
                           auto it = st.wanted.find(p);
                           if (it != st.wanted.end() && it->second == token) st.wanted.erase(it);
                         }
                       } unlisted{*state, path, wanted};
                       if (!virtual_thumb) {
                         if (on_ready) on_ready(path, {});
                         return status::unsupported_format;
                       }
                       // Cancelled once `wanted` moves off kWanted (generation 0 is never
                       // cancelled, so the token starts at 1).
                       const job_context tile_ctx =
                           wanted ? job_context(ctx.id(), shared_state::kWanted, wanted.get(), ctx.worker_index()) : ctx;
                       if (tile_ctx.cancelled()) {
                         if (on_ready) on_ready(path, {});
                         return status::cancelled;
                       }
                       auto jpeg = virtual_thumb(path, &tile_ctx);
                       if (!jpeg || stale()) {
                         if (on_ready) on_ready(path, {});
                         return jpeg ? status::cancelled : jpeg.error();
                       }
                       auto stored = state->thumbs.store(key, jpeg.value());
                       if (!stored) {
                         if (on_ready) on_ready(path, {});
                         return stored.error();
                       }
                       if (on_ready) on_ready(path, stored.value());
                       return status::ok;
                     }

                     // A result list's clip tile: the matched moment, not the
                     // clip's head. Made from that one frame when the pack has
                     // not stored it; the poster below if it cannot be. #354:
                     // a document's moment is its matched page (page 0 is its
                     // own tile).
                     if ((moment_ms >= 0 && is_video_name(path)) ||
                         (moment_ms > 0 && io::is_document_name(path))) {
                       const image::thumb_key mkey =
                           image::moment_thumb_key(path, moment_ms, mtime_unix, size);
                       if (auto hit = state->thumbs.lookup(mkey); hit && !hit.value().empty()) {
                         if (on_ready) on_ready(path, hit.value());
                         return status::ok;
                       }
                       if (auto frame = addon::media::encode_moment_thumb(path, moment_ms)) {
                         if (stale()) {
                           if (on_ready) on_ready(path, {});
                           return status::cancelled;
                         }
                         if (auto stored = state->thumbs.store(mkey, frame.value())) {
                           if (on_ready) on_ready(path, stored.value());
                           return status::ok;
                         }
                       }
                     }

                     const image::thumb_key key{path, mtime_unix, size};
                     if (auto hit = state->thumbs.lookup(key); hit && !hit.value().empty()) {
                       if (on_ready) on_ready(path, hit.value());
                       return status::ok;
                     }

                     // A clip has no still to decode: take one software-decoded frame
                     // near its head (player/poster.h, a one-shot on this pool thread,
                     // deliberately not the playback pipeline) through the same
                     // downscale-and-encode every photo takes.
                     result<std::vector<std::uint8_t>> jpeg = err(status::internal);
                     if (is_video_name(path)) {
                       auto poster = player::poster_frame(path.c_str(), image::kThumbLongEdge, &ctx);
                       if (!poster) {
                         if (on_ready) on_ready(path, {});
                         return poster.error();
                       }
                       jpeg = image::encode_thumb_rgba(poster.value().rgba, poster.value().width,
                                                       poster.value().height);
                     } else {
                       auto bytes = io::read_all(path);
                       if (!bytes) {
                         if (on_ready) on_ready(path, {});
                         return bytes.error();
                       }
                       jpeg = image::make_thumb_jpeg(bytes.value(), &ctx);
                     }
                     if (!jpeg) {
                       if (on_ready) on_ready(path, {});
                       return jpeg.error();
                     }
                     // Recheck right before writing: the read+decode above is
                     // the job's slowest part and the likeliest place for a
                     // directory switch to land mid-flight. Skipping the
                     // store (rather than caching under the new directory's
                     // db anyway) is the one thing that actually matters —
                     // dropping this thumbnail just means the new directory
                     // regenerates it itself when it lists this path.
                     if (stale()) {
                       if (on_ready) on_ready(path, {});
                       return status::cancelled;
                     }
                     auto stored = state->thumbs.store(key, jpeg.value());
                     if (!stored) {
                       if (on_ready) on_ready(path, {});
                       return stored.error();
                     }
                     if (on_ready) on_ready(path, stored.value());
                     return status::ok;
                   });
}

void folder_model::request_page_thumbs(std::string path_utf8, std::int64_t mtime_unix,
                                       std::uint64_t size, std::vector<std::uint32_t> pages,
                                       page_filter_fn still_wanted, page_thumb_fn on_page,
                                       page_done_fn on_done) {
  if (!jobs_ || pages.empty()) {
    if (on_done) on_done(std::move(pages));
    return;
  }
  // Captures `state_`, never `this`, as request_thumb does.
  jobs_->submit_at(
      background_generation,
      [state = state_, path = std::move(path_utf8), mtime_unix, size, pages = std::move(pages),
       still_wanted = std::move(still_wanted), on_page = std::move(on_page),
       on_done = std::move(on_done)](const job_context& ctx) -> status {
        std::vector<std::uint32_t> todo = still_wanted ? still_wanted(pages) : pages;
        status made = status::cancelled;
        if (!todo.empty()) {
          struct sink {
            const page_thumb_fn* on_page;
          } user{&on_page};
          const image::thumb_key file{path, mtime_unix, size};
          made = image::make_page_thumbs(
              state->thumbs, file, todo, &ctx, &user,
              [](void* u, std::uint32_t page, std::string_view jpeg) {
                const auto& fn = *static_cast<sink*>(u)->on_page;
                return !fn || fn(page, std::string(jpeg));
              });
        }
        if (on_done) on_done(std::move(todo));
        return made;
      });
}

}  // namespace mv::shell
