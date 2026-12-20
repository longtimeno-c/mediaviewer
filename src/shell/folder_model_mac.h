// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 18 (folded-in PR 4, docs/design/12 2026-09-17): the backend a SwiftUI
// filmstrip/gallery consumes. Folder listing + FSEvents watch (io/dir_mac.cpp)
// tied to the JPEG-512 thumbnail cache (image/thumb.h). No UI, no key
// router, no marks/copy-to/Trash/drag-drop, no RAW+JPEG/Live Photo pairing —
// those are the SwiftUI-side follow-up's job.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/job_system.h"
#include "core/result.h"
#include "image/thumb.h"
#include "io/dir.h"

namespace mv::shell {

class folder_model {
 public:
  folder_model();
  ~folder_model();

  folder_model(const folder_model&) = delete;
  folder_model& operator=(const folder_model&) = delete;

  // Lists `dir_utf8`, opens its thumbnail cache, and starts watching it.
  // Safe to call again with a different directory — tears down the old one
  // first. `jobs` must outlive this object; relist/thumb jobs run on it, but
  // — see the shared_state note below — a job in flight when this object is
  // destroyed does not touch a dangling `this`.
  [[nodiscard]] expected open(std::string_view dir_utf8, job_system& jobs) noexcept;
  void close() noexcept;

  // Milestone H (docs/design/17 "UI and commands"; the Mac twin of mv_folder_open_list
  // in abi/abi.cpp): a listing that is not a directory -- search results. The
  // items keep the order given (best match first; no sort), are not paired
  // and are not watched; a file that no longer exists drops out. An item with
  // a moment (>= 0) is a clip that opens paused on that frame. directory() is
  // "" while a list is open; open() of a directory ends it. Real I/O (a stat
  // per item, the thumbnail cache): call it on a worker, as open() is.
  //
  // docs/design/26: a VIRTUAL entry is an item with no file (a Photos library asset,
  // "photos:<id>"). It is listed as given -- name, stamp and size from the
  // provider, no stat -- and its tile comes from the virtual thumb provider
  // (set_virtual_items) under the same cache key as a file's. The host
  // resolves it to a real file when it is about to be shown.
  struct list_entry {
    std::string path_utf8;
    std::int64_t moment_ms = -1;
    bool is_virtual = false;
    std::string name_utf8;      // virtual only
    std::int64_t mtime_unix = 0;  // virtual only
    std::uint64_t size = 0;       // virtual only
  };
  // `subfolders` are the list's folder tiles (subfolders()), as given: another
  // computer's folder lists its folders this way, by key ("remote:..."). A list
  // of folders alone, with no items, is a list too.
  [[nodiscard]] expected open_list(std::string title_utf8, std::vector<list_entry> entries,
                                   job_system& jobs, std::vector<io::subdir_entry> subfolders = {}) noexcept;
  // S0 (docs/plans/edit-refresh.md §5): a virtual entry added to the open list
  // right after `after_path`, as a new library photo made from that item is.
  // False when no list is open, `after_path` is not in it, or the entry is not
  // virtual or already listed. The change is published like a
  // relist (consume_changed, the notify). Any thread; no I/O.
  bool insert_virtual(std::string_view after_path, list_entry entry);

  // [pool thread] A JPEG tile (<= image::kThumbLongEdge) for a virtual item,
  // or an error. Called by request_thumb for a path under `prefix` when the
  // cache has no row for it; the result is stored under the item's key.
  // `ctx` is cancelled once the tile is no longer wanted (issue #835): its cell
  // left the screen (thumb_gone), or another folder or list opened. A provider
  // that fetches over the network stops there, at the latest before its fetch.
  using virtual_thumb_fn =
      std::function<result<std::vector<std::uint8_t>>(const std::string& path_utf8, const job_context* ctx)>;
  // Paths starting with `prefix` are virtual items. Set before the first
  // open_list that lists one. One provider per prefix (the Photos library's
  // "photos:", a remote folder's "remote:"); a null `thumb` removes that
  // prefix's, an empty prefix removes every one.
  void set_virtual_items(std::string prefix, virtual_thumb_fn thumb) noexcept;
  [[nodiscard]] bool is_virtual_path(std::string_view path_utf8) const noexcept;

  // Everything a relist replaced, read under one lock so the pieces agree
  // (moments[i] belongs to items[i]; empty unless is_list).
  struct listing {
    std::vector<io::dir_entry> items;
    std::vector<io::subdir_entry> subdirs;
    // The directory's files that are neither media nor folders (installers,
    // documents), natural order; empty for a list. The gallery's Files section.
    std::vector<io::dir_entry> files;
    std::vector<std::int64_t> moments;
    std::string title;
    std::string dir;
    bool is_list = false;
  };
  [[nodiscard]] listing snapshot() const;

  // A snapshot of the current listing. Copies under the lock — callers are
  // expected to poll this at UI-refresh cadence, not per frame; a filmstrip
  // holding thousands of items should diff by name/mtime rather than take
  // this on every draw.
  [[nodiscard]] std::vector<io::dir_entry> items() const;
  [[nodiscard]] std::size_t item_count() const noexcept;

  // Child folders of the open directory (docs/design/10 PR 26), natural order,
  // refreshed by the same relist that refreshes items().
  [[nodiscard]] std::vector<io::subdir_entry> subfolders() const;
  [[nodiscard]] std::string directory() const;

  using summary_ready_fn = std::function<void(std::string dir_utf8, bool ok, io::folder_summary)>;

  // Counts and picks a cover for a folder tile on a pool thread (io::summarize_dir
  // is bounded, but it is still directory I/O). `on_ready` runs on that thread;
  // `ok` is false on failure or when the model moved to another folder first.
  void request_summary(std::string dir_utf8, summary_ready_fn on_ready);

  // True once the watcher has fired and the relist has completed since the
  // last call. Callers poll this (e.g. once per UI tick) to know a redraw
  // of the filmstrip/gallery is due.
  [[nodiscard]] bool consume_changed() noexcept;

  // Lists the open directory again now, as the watcher would (issue #210: the
  // host renamed a file and need not wait for FSEvents). A list is not
  // relisted. Any thread.
  void relist() { relist_async(); }

  // Called on the pool thread each time a listing lands (just after
  // consume_changed() turns true), so the host can hop to its UI thread at
  // once instead of finding it on its next poll. Must not block. Set before
  // open(); the host marshals.
  using changed_fn = void (*)(void* user);
  void set_changed_notify(changed_fn fn, void* user) noexcept;

  using thumb_ready_fn = std::function<void(std::string path_utf8, std::string thumb_path)>;

  // Looks up (or generates and caches) the thumbnail for `path_utf8`/
  // `mtime_unix`/`size`. `on_ready` runs on the pool thread that produced the
  // result (job_system's contract, docs/design/02) — never the calling thread — with
  // an empty `thumb_path` on failure. The caller marshals to its own thread.
  // Safe to call after this object is later destroyed while the job is still
  // in flight: `on_ready` still fires (job_system's contract), operating on
  // the shared cache state, which the job keeps alive.
  //
  // Milestone H: `moment_ms` >= 0 is a result list's clip tile. It shows the
  // moment's own row (image/thumb.h moment_thumb_key, the pack stores them),
  // made here from that one frame when the pack has not; a clip whose moment
  // cannot be decoded falls back to its poster like any folder tile.
  void request_thumb(std::string path_utf8, std::int64_t mtime_unix, std::uint64_t size,
                     thumb_ready_fn on_ready, std::int64_t moment_ms = -1);
  // Issue #835: the cell showing a virtual item's tile has gone (scrolled away).
  // Its request, if still queued or fetching, is cancelled through the provider's
  // ctx and ends with an empty `thumb_path`; asking again makes a new request.
  // Any thread; never blocks.
  void thumb_gone(std::string_view path_utf8);

  // Issue #429, the page sidebar: looks up or renders the thumbnails of
  // `pages` of the document `path_utf8` in one job, from one open of the file
  // (image/page_thumbs.h). `still_wanted` runs first on the pool thread and
  // returns the pages still worth rendering (page_thumb_book::still_wanted);
  // `on_page` runs there for each that lands and returns false to stop;
  // `on_done` runs there last, with the pages the job set out to render,
  // whatever happened. The caller marshals to its own thread.
  using page_filter_fn = std::function<std::vector<std::uint32_t>(std::vector<std::uint32_t>)>;
  using page_thumb_fn = std::function<bool(std::uint32_t page, std::string thumb_path)>;
  using page_done_fn = std::function<void(std::vector<std::uint32_t> pages)>;
  void request_page_thumbs(std::string path_utf8, std::int64_t mtime_unix, std::uint64_t size,
                           std::vector<std::uint32_t> pages, page_filter_fn still_wanted,
                           page_thumb_fn on_page, page_done_fn on_done);

  // [pool thread] The cached JPEG-512 for a clip about to open on `moment_ms`:
  // the moment's row, else the clip's poster; "" when neither is cached. A
  // lookup only, never a decode or a stat (rule 3's "disk thumb" step for a
  // clip; issue #168): the caller's read is the check, and a row whose file
  // has gone is dropped by the sweep's next verified lookup.
  [[nodiscard]] std::string cached_clip_thumb(const std::string& path_utf8, std::int64_t mtime_unix,
                                              std::uint64_t size, std::int64_t moment_ms) const;
  // Issue #429, [pool thread]: page `page`'s cached sidebar thumbnail, "" when
  // none; a lookup only, as cached_clip_thumb.
  [[nodiscard]] std::string cached_page_thumb(const std::string& path_utf8, std::int64_t mtime_unix,
                                              std::uint64_t size, std::uint32_t page) const;

  // #612 (docs/design/04 "Thumbnail cache upkeep"), the Mac twin of the
  // session's sweep in abi/abi.cpp: queues the cache's sweep on `jobs` (the
  // host's pool, the one open() takes) behind the view, opening the cache on
  // that worker if no thumbnail has yet. `busy` is the present loop's
  // should_yield flag. A sweep already under way makes this a no-op. Any
  // thread; never blocks.
  void start_thumb_sweep(job_system& jobs, std::uint64_t cap_bytes, std::function<bool()> busy);
  // Before the host shuts its pool down (a sweep waiting out a busy viewer
  // holds a worker the join waits for). Any thread.
  void stop_thumb_sweep() noexcept;
  // Settings -> Storage -> Clear: every cached thumbnail and its row. A worker
  // only: it deletes thousands of files.
  [[nodiscard]] expected clear_thumb_cache();

 private:
  // job_system's queue can outlive this object (jobs already submitted when
  // close()/~folder_model() runs are not retracted, only not-yet-started ones
  // are — job_system.h). A job lambda captures shared_state by shared_ptr,
  // not `this`, so it keeps the cache/listing alive for its own duration
  // instead of touching a folder_model that may already be gone.
  struct shared_state {
    std::mutex mutex;
    std::string dir;
    std::vector<io::dir_entry> items;
    std::vector<io::subdir_entry> subdirs;
    std::vector<io::dir_entry> files;  // listing::files
    // Milestone H result lists: parallel to `items`, and the list's title.
    std::vector<std::int64_t> moments;
    std::string list_title;
    bool is_list = false;
    // docs/design/26 virtual items (set once, before any list; read on pool threads).
    // One per prefix ("photos:", "remote:"), first match wins.
    std::vector<std::pair<std::string, virtual_thumb_fn>> virtual_providers;
    [[nodiscard]] const virtual_thumb_fn* provider_of(std::string_view path) const noexcept;
    image::thumb_store thumbs;
    std::atomic<bool> changed{false};
    changed_fn notify = nullptr;
    void* notify_user = nullptr;
    // Bumped by every open(): `thumbs` is one mutable object re-pointed at a
    // new directory's cache DB on each open(), so a request_thumb() job
    // queued for the old directory has no other way to tell, once it finally
    // runs, that `thumbs` no longer means what it did when the job was
    // requested (it would otherwise mis-associate an old-directory path
    // with the new directory's cache database).
    std::atomic<std::uint64_t> generation{0};
    // Issue #835: each virtual tile asked for and not yet made, by path, and the
    // generation its provider's ctx compares with (kWanted until it is not).
    // Under `mutex`. Every open, open_list and close cancels them all.
    static constexpr std::uint32_t kWanted = 1;
    std::map<std::string, std::shared_ptr<std::atomic<std::uint32_t>>, std::less<>> wanted;
    void drop_wanted_locked() noexcept;
  };

  static void watch_callback(void* user) noexcept;
  void relist_async();
  static status relist_now(shared_state& state, const std::string& dir);

  std::shared_ptr<shared_state> state_;
  // open() and open_list() one at a time: each starts or stops `watcher_` and
  // re-points `thumbs`, and the one that finishes last must be the one whose
  // listing stands. Workers only; close() (main thread, at teardown) does not
  // take it.
  std::mutex ops_mutex_;
  io::directory_watcher watcher_;
  job_system* jobs_ = nullptr;
};

}  // namespace mv::shell
