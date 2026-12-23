// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The C ABI implementation. Every exported symbol in this file is `noexcept`
// and does its real work inside mv::abi::guard.

#include "mediaviewer/mediaviewer.h"
#include "mediaviewer/mediaviewer_clip.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "abi/addon_bridge.h"
#include "abi/addon_media.h"
#include "abi/animation_session.h"
#include "abi/clip_session.h"
#include "abi/folder_reselect.h"
#include "codec/decode.h"
#include "image/colour.h"
#include "abi/guard.h"
#include "abi/remote_source.h"
#include "remote/key.h"
#include "abi/native.h"
#include "abi/video_session.h"
#include "player/container_probe.h"
#include "player/poster.h"
#include "core/calendar.h"
#include "core/job_system.h"
#include "core/result.h"
#include "core/sound_envelope.h"
#include "core/spsc_ring.h"
#include "core/status.h"
#include "core/trace.h"
#include "edit/clip.h"
#include "gfx/device.h"
#include "image/page_thumbs.h"
#include "image/pipeline.h"
#include "addon/sensitive_set.h"
#include "image/sensitive_blur.h"
#include "image/thumb.h"
#include "image/tiles.h"
#include "canvas/refinement.h"
#include "image/upload.h"
#include "io/dir.h"
#include "io/file.h"
#include "io/file_port.h"
#include "io/pairing.h"
#include "io/sort_order.h"
#include "meta/meta.h"
#include "meta/tag_index.h"
#include "core/json.h"
#include "io/paths.h"
#include "io/storage.h"

// The enum values on both sides of the line must stay numerically identical.
// If someone reorders mv::status, this stops the build rather than shipping a
// core that reports IO errors as corruption.
static_assert(static_cast<int>(mv::status::ok) == MV_OK, "mv_status drift");
static_assert(static_cast<int>(mv::status::invalid_arg) == MV_ERR_INVALID_ARG, "mv_status drift");
static_assert(static_cast<int>(mv::status::out_of_memory) == MV_ERR_OUT_OF_MEMORY,
              "mv_status drift");
static_assert(static_cast<int>(mv::status::io) == MV_ERR_IO, "mv_status drift");
static_assert(static_cast<int>(mv::status::unsupported_format) == MV_ERR_UNSUPPORTED_FORMAT,
              "mv_status drift");
static_assert(static_cast<int>(mv::status::corrupt) == MV_ERR_CORRUPT, "mv_status drift");
static_assert(static_cast<int>(mv::status::cancelled) == MV_ERR_CANCELLED, "mv_status drift");
static_assert(static_cast<int>(mv::status::device_lost) == MV_ERR_DEVICE_LOST, "mv_status drift");
static_assert(static_cast<int>(mv::status::internal) == MV_ERR_INTERNAL, "mv_status drift");
static_assert(static_cast<int>(mv::status::busy) == MV_ERR_BUSY, "mv_status drift");
static_assert(static_cast<int>(mv::status::not_removable) == MV_ERR_NOT_REMOVABLE,
              "mv_status drift");
static_assert(static_cast<int>(mv::status::permission_denied) == MV_ERR_PERMISSION_DENIED,
              "mv_status drift");
static_assert(static_cast<int>(mv::status::not_found) == MV_ERR_NOT_FOUND, "mv_status drift");
static_assert(static_cast<int>(mv::status::timeout) == MV_ERR_TIMEOUT, "mv_status drift");

static_assert(sizeof(mv_completion) == 40, "mv_completion layout is part of the ABI");
static_assert(alignof(mv_completion) == 8, "mv_completion layout is part of the ABI");
static_assert(sizeof(mv_image_info) == 24, "mv_image_info layout is part of the ABI");
static_assert(sizeof(mv_folder_item) == 32, "mv_folder_item layout is part of the ABI");
static_assert(offsetof(mv_folder_item, pair_kind) == 24, "mv_folder_item layout is part of the ABI");
static_assert(sizeof(mv_folder_entry) == 56, "mv_folder_entry layout is part of the ABI");
static_assert(offsetof(mv_folder_entry, moment_ms) == 32, "mv_folder_entry layout is part of the ABI");
static_assert(sizeof(mv_folder_summary) == 16, "mv_folder_summary layout is part of the ABI");
// ABI 0.13 appended ranges_ns / range_count (PR 30); a 0.10 caller's struct is
// the first 40 bytes and is still accepted (clip_session::to_request).
static_assert(sizeof(mv_clip_request) == 64, "mv_clip_request layout is part of the ABI");
static_assert(offsetof(mv_clip_request, look) == 56, "mv_clip_request 0.13 prefix is part of the ABI");
static_assert(sizeof(mv_clip_look) == 56, "mv_clip_look layout is part of the ABI");
static_assert(offsetof(mv_clip_look, volume) == 36, "mv_clip_look layout is part of the ABI");
static_assert(offsetof(mv_clip_request, in_ns) == 8, "mv_clip_request layout is part of the ABI");
static_assert(offsetof(mv_clip_request, ranges_ns) == 40, "mv_clip_request 0.10 prefix is part of the ABI");
static_assert(sizeof(mv_clip_progress) == 368, "mv_clip_progress layout is part of the ABI");
static_assert(offsetof(mv_clip_progress, title_utf8) == 48, "mv_clip_progress layout is part of the ABI");
static_assert(MV_COMPLETION_CLIP_INDEX == MV_COMPLETION_FOLDER_SUMMARY + 1, "clip completion kinds follow");
static_assert(static_cast<int>(mv::io::pair_kind::none) == MV_PAIR_NONE, "mv_pair_kind drift");
static_assert(static_cast<int>(mv::io::pair_kind::raw_jpeg) == MV_PAIR_RAW_JPEG, "mv_pair_kind drift");
static_assert(static_cast<int>(mv::io::pair_kind::live_photo) == MV_PAIR_LIVE_PHOTO,
              "mv_pair_kind drift");

namespace mv::abi {

namespace {

constexpr std::size_t last_error_capacity = 512;

struct thread_error_state {
  std::uint64_t current_correlation = 0;
  std::uint64_t failed_correlation = 0;
  char message[last_error_capacity] = {0};
};

thread_local thread_error_state t_error;
std::atomic<std::uint64_t> g_next_correlation{1};

}  // namespace

std::uint64_t next_correlation_id() noexcept {
  return g_next_correlation.fetch_add(1, std::memory_order_relaxed);
}

void begin_call(std::uint64_t correlation_id) noexcept {
  t_error.current_correlation = correlation_id;
  t_error.message[0] = '\0';
}

void set_last_error(std::uint64_t correlation_id, const char* message) noexcept {
  t_error.failed_correlation = correlation_id;
  if (message == nullptr) {
    t_error.message[0] = '\0';
    return;
  }
  const std::size_t n = std::strlen(message);
  const std::size_t copy = n < last_error_capacity - 1 ? n : last_error_capacity - 1;
  std::memcpy(t_error.message, message, copy);
  t_error.message[copy] = '\0';
}

const char* last_error_message() noexcept { return t_error.message; }
std::uint64_t last_error_correlation_id() noexcept { return t_error.failed_correlation; }
std::uint64_t current_correlation_id() noexcept { return t_error.current_correlation; }

}  // namespace mv::abi

// ---------------------------------------------------------------------------
// The session object. Opaque to the caller; `mv_session_t` is a pointer to it.
// ---------------------------------------------------------------------------
struct mv_session {
  std::atomic<std::uint32_t> ref_count{1};
  mv::job_system jobs;
  mv::abi::video_session video;

  // [render-thread only] The last play state a VIDEO_STATE completion was
  // pushed for. poll_video is the only writer and it runs on the render thread,
  // so this needs no synchronisation of its own.
  mv::player::play_state reported_video_state = mv::player::play_state::stopped;

  // Completions are produced by many worker threads and consumed by one
  // draining thread, so the SPSC ring is not the right shape here — this is the
  // one MPMC-ish edge in the design and it takes a short-held mutex rather than
  // pretending otherwise. The lock is never held across a call we do not own,
  // and never touched by the render thread except in the drain.
  std::mutex completion_mutex;
  std::vector<mv_completion> completions;
  std::atomic<std::uint64_t> completions_dropped{0};  // over the cap, or out of memory
  HANDLE completion_event = nullptr;
  // PR 13 / 14: the clip job queue and keyframe index (mediaviewer_clip.h).
  // Created in mv_session_create once the completion event exists; reset
  // first in release, so its workers' last completions have somewhere to go.
  std::unique_ptr<mv::abi::clip_session> clip;

  std::mutex device_mutex;
  mv::gfx::com_ptr<ID3D11Device> device;

  std::mutex image_mutex;
  std::atomic<mv::image::gpu_image*> ready{nullptr};
  // docs/design/20 "Compare": a second still the render thread draws as the
  // before of a split (an Enhance result's source), with the token of the
  // request it answers. The same one-way hand-off as `ready`.
  struct side_still {
    std::unique_ptr<mv::image::gpu_image> gpu;
    std::uint64_t token = 0;
  };
  std::atomic<side_still*> side_ready{nullptr};
  // Issue #579: survey's cells, each a texture for one slot of the request
  // `token` names. Posted by request_survey (an LRU hit at once) and its
  // background jobs (the disk thumbnail, then a cell-sized decode); the render
  // thread drains them with take_survey_cell. A newer request (or end) moves
  // survey_token on, and the jobs of an older one stop at their next check.
  struct survey_cell {
    std::unique_ptr<mv::image::gpu_image> gpu;
    std::uint64_t token = 0;
    std::uint32_t slot = 0;
  };
  std::mutex survey_mutex;
  std::vector<survey_cell> survey_ready;
  std::atomic<std::uint64_t> survey_token{0};
  std::shared_ptr<mv::image::display_image> cpu;
  // The CPU pyramid of `cpu` when it is a tiled image, so a device rebuild
  // re-creates the overview without rebuilding the pyramid.
  std::shared_ptr<const mv::image::tile_source> cpu_tiles;
  std::uint64_t cpu_key = 0;  // item identity of `cpu` (canvas/refinement.h)
  mv_image_info info{};
  HANDLE image_ready_event = nullptr;
  // (generation << 32) | status of the last on-screen open that failed; 0 is
  // none. The render thread reads it (open_failed) to paint the error card:
  // the IMAGE_OPENED completion that carries the same failure goes to the
  // chrome, never to the canvas.
  std::atomic<std::uint64_t> open_failure{0};

  // Started with the first tiled image; creates tiles the render thread asks
  // for. Reset before `jobs` is destroyed (it reads the generation).
  std::mutex tile_service_mutex;
  std::unique_ptr<mv::image::tile_service> tile_service;

  // Issue #166: a neighbour's single-texture create too big for one frame's
  // upload budget waits while the render thread presents a moving canvas
  // (set_canvas_moving). The render thread only stores and notifies; it never
  // takes `upload_gate_mutex`. Waiters also wake on a selection
  // (mv_folder_select), on `closing`, and every k_upload_gate_poll as a
  // backstop (a cancelled one is noticed there).
  std::atomic<bool> canvas_moving{false};
  std::atomic<bool> closing{false};
  std::mutex upload_gate_mutex;
  std::condition_variable upload_gate_cv;

  // A navigation stop (PR 7). `path` is the primary — what thumbs, decode,
  // prefetch and video detection use; `secondary_path` is the other half of a
  // RAW+JPEG or Live Photo pair, empty when unpaired.
  struct folder_item {
    std::string name;
    std::string path;
    std::string thumb_path;
    // #833: the blurred stand-in for thumb_path, made once the item is in the
    // sensitive set; what the chrome gets in its place while it is blurred.
    std::string blur_path;
    std::string secondary_path;
    std::uint64_t size = 0;
    std::int64_t mtime_unix = 0;
    mv::io::pair_kind pair = mv::io::pair_kind::none;
    bool primary_raw = false;
    bool clip = false;  // ABI 0.15: a video, by extension (io::is_video_name)
    std::int64_t moment_ms = -1;  // Milestone H result listing: open paused here
  };
  struct lru_slot {
    std::string path;
    std::unique_ptr<mv::image::gpu_image> gpu;
    mv_image_info info{};
  };

  // PR 9 sort. `folder_listing` is the paired scan in scan order, kept so a new
  // order (or the date-taken keys) re-applies without another disk scan.
  // #291: the keys come from `tags`, the folder's tag pass (meta/tag_index.h),
  // checked per (mtime, size); meta_cache.db keeps them across launches.
  std::atomic<std::int32_t> sort_packed{0};
  std::unique_ptr<mv::meta::tag_index> tags = std::make_unique<mv::meta::tag_index>(
      mv::meta::tag_index::cache_fn([] { return &mv::meta::default_meta_cache(); }));
  // The listing changed; its tag pass waits for the selected stop's first image.
  std::atomic<bool> tag_pass_due{false};
  std::atomic<std::uint64_t> tag_generation{0};
  // 0.34 (#612): the thumbnail cache's sweep runs once a session, after the
  // first image is on screen (never ahead of the view), and again on
  // mv_thumb_cache_sweep.
  std::atomic<bool> thumb_sweep_due{true};
  // 0.19: io::kHideAudio / kHideDocuments. `folder_listing` stays unfiltered,
  // so turning a kind back on re-applies without another scan.
  std::atomic<std::uint32_t> hidden_kinds{0};
  // 0.22 (issue #206): the kind filter, io::kHide* bits, and for
  // kHideUnmarked the paths that stay (folder_mutex). `kind_filter_changed`
  // is consumed by the relist mv_folder_set_kind_filter makes, the one that
  // does not keep the stop on screen unless it passes.
  std::atomic<std::uint32_t> kind_filter{0};
  std::unordered_set<std::string> kind_kept;
  bool kind_filter_changed = false;
  // 0.21 (issue #210): a rename the host made (folder_mutex). The next relist
  // follows the stop to its new name instead of letting the next one slide in.
  std::string renamed_from;
  std::string renamed_to;
  std::vector<mv::io::listed_item> folder_listing;
  // Issue #207: each file's rating and colour label for View > Show's cull
  // filters (io::needs_cull_marks), checked per (mtime, size) like the date
  // stamps and read on a worker, never at scan. A sidecar write leaves the
  // file's own stamp alone, so the host names a file it rewrote
  // (mv_folder_note_metadata_written) and its entry is dropped. One resolve
  // job at a time (`cull_resolving`); its relist picks up what is left.
  struct cull_stamp {
    std::int64_t mtime_unix = 0;
    std::uint64_t size = 0;
    mv::io::cull_marks marks;
  };
  std::unordered_map<std::string, cull_stamp> cull_stamps;
  bool cull_resolving = false;
  // A read that began before the host named the file (cull_forgotten[path] >
  // the epoch the read started at) is not kept.
  std::uint64_t cull_epoch = 0;
  std::unordered_map<std::string, std::uint64_t> cull_forgotten;

  std::mutex folder_mutex;
  std::vector<folder_item> folder_items;
  // PR 26 folder tiles: child directories of folder_dir, natural order.
  struct folder_card {
    std::string name;
    std::string path;
    std::uint32_t media_count = 0;
    std::uint32_t subdir_count = 0;
    bool requested = false;
    bool loaded = false;
    bool photos_inside = false;
    bool search_incomplete = false;
    bool has_other_files = false;
    // Up to io::kFolderCovers JPEG-512 paths, the tile's big photo first.
    std::vector<std::string> cover_thumbs;
  };
  std::vector<folder_card> folder_subdirs;
  // 0.48: folder_dir's files that are neither media nor folders, natural order.
  std::vector<mv::io::dir_entry> folder_files;
  std::string folder_dir;
  // Milestone H: a result listing instead of a directory (mv_folder_open_list).
  bool folder_is_list = false;
  std::string folder_list_title;
  std::unordered_map<std::string, std::int64_t> folder_list_moments;  // by path
  std::string folder_select_path;
  std::uint32_t folder_selected = 0;
  std::atomic<std::uint32_t> folder_generation{1};
  // Bumped under folder_mutex by every open and close (not by a watcher refresh, which re-lists
  // the same folder). A listing pass carries the epoch it began in and publishes nothing once it
  // has moved on: a pass that ended after mv_folder_close wrote the closed folder's other files
  // and stops back (msvc-asan, PR #846, 2026-12-19).
  std::uint64_t folder_epoch = 0;
  // Held across the watcher's stop and the epoch bump in an open or close, and by an open's job
  // around its start, so a job that lost the race never re-arms a watcher on a closed folder.
  std::mutex watcher_mutex;
  std::atomic<std::uint64_t> sensitive_seen{0};  // #833: the set's generation the listing was flagged by
  // #833: the selected item is on screen as its blurred copy (folder_mutex).
  bool selected_blurred = false;
  // Issue #835: another computer's tiles asked for and not yet made, by index, each with the
  // generation its job's ctx compares with (1 until called off). Under folder_mutex. A tile
  // whose cell left the range mv_folder_thumbs_visible names is called off there; a new
  // listing calls off every one.
  std::map<std::uint32_t, std::pair<std::uint32_t, std::shared_ptr<std::atomic<mv::generation>>>> remote_tiles;
  mv::io::directory_watcher watcher;
  mv::image::thumb_store thumbs;

  // 0.32 (issue #429): the page sidebar's thumbnails of the selected stop
  // (mv_folder_page_thumbs): what is wanted, in flight and landed.
  mv::image::page_thumb_book page_thumbs;

  // A decode already queued or running for a path. Without it, a held arrow
  // key re-submits the same neighbours every step as the LRU churns, and the
  // pool decodes the same JPEG four times over.
  //
  // `handoff` is the generation the job runs under (job_context::
  // handed_off_via). It starts at the one it was submitted at and moves to a
  // later one when the user lands on the path mid-decode, so the navigation
  // keeps the prefetch's work instead of cancelling it and starting over.
  // `shown` is set, under image_mutex, once a full-quality texture of it is
  // on screen: a first-pixel preview must not land on top of that.
  struct decode_ticket {
    std::atomic<mv::generation> handoff{0};
    std::atomic<bool> shown{false};
  };
  // [lru_mutex] `handoff_ok` is false until the job body is running (a
  // queued job was already dropped by the pool's own generation check) and
  // while it runs a one-thread RAW develop, which a fresh foreground decode
  // at raw_foreground_threads() beats.
  struct inflight_decode {
    std::string path;
    std::uint32_t folder_gen = 0;
    bool handoff_ok = false;
    std::shared_ptr<decode_ticket> ticket;
  };

  std::mutex lru_mutex;
  std::vector<lru_slot> lru;
  std::vector<inflight_decode> decode_inflight;

  // The animation's colour transform, built once per published source (review
  // note 34) instead of per frame. Touched only by the animation decode thread
  // (the texture maker below), so it needs no lock. Keyed by the generation and
  // the profile itself (its size and first 64 bytes, which hold the header's
  // size, class, colour space and date) so a new animation never reuses an old
  // one, not by a buffer address that could be reused.
  static constexpr std::size_t kIccKeyBytes = 64;
  std::unique_ptr<mv::image::display_transform> anim_transform;
  std::size_t anim_icc_size = 0;
  std::array<std::uint8_t, kIccKeyBytes> anim_icc_head{};
  std::uint32_t anim_icc_gen = 0;
  std::atomic<std::uint32_t> anim_icc_us{0};  // F3: last frame's colour conversion

  // PR 6 animation feed. Declared after everything its decode thread uses, so
  // it is destroyed (and its thread joined) first. Each frame is colour
  // managed like a still and uploaded top level only: an animation is not
  // mip-mapped, so far below 100 % it can alias.
  mv::abi::animation_session<mv::image::gpu_image> animation{
      [this](const mv::codec::canvas_frame& frame, const mv::codec::animation_info& info,
             std::uint32_t generation) -> std::unique_ptr<mv::image::gpu_image> {
        auto dev = copy_device();
        if (!dev) return nullptr;
        mv::codec::raster raster;
        raster.width = info.width;
        raster.height = info.height;
        raster.format = info.format;
        raster.intent = mv::codec::transfer_intent::display_referred;
        raster.rgba = frame.rgba;
        raster.tagged_srgb = info.tagged_srgb;
        const auto t0 = std::chrono::steady_clock::now();
        mv::result<mv::image::display_image> display = mv::err(mv::status::internal);
        if (info.icc.empty()) {
          display = mv::image::to_display(std::move(raster));  // copy-through
        } else {
          const std::span<const std::uint8_t> icc(info.icc.data(), info.icc.size());
          const std::span<const std::uint8_t> head =
              icc.first(std::min<std::size_t>(icc.size(), kIccKeyBytes));
          const bool same_profile = anim_transform && anim_icc_gen == generation &&
                                    anim_icc_size == icc.size() &&
                                    std::equal(head.begin(), head.end(), anim_icc_head.begin());
          if (!same_profile) {
            auto made = mv::image::display_transform::create(icc);
            if (!made) return nullptr;  // D6: a broken profile is not untagged sRGB
            anim_transform = std::move(made).value();
            anim_icc_size = icc.size();
            anim_icc_head.fill(0);
            std::copy(head.begin(), head.end(), anim_icc_head.begin());
            anim_icc_gen = generation;
          }
          display = anim_transform->apply(std::move(raster));
        }
        anim_icc_us.store(static_cast<std::uint32_t>(
                              std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count()),
                          std::memory_order_relaxed);
        if (!display) return nullptr;
        auto uploaded = mv::image::upload(dev.Get(), display.value(), generation, nullptr, 1);
        if (!uploaded) return nullptr;
        return std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
      }};

  // Issue #236: a host that stops draining must not grow the queue without
  // bound, and this is noexcept, so a bad_alloc or a mutex failure here would
  // be std::terminate. At the cap the oldest quarter goes in one move (not one
  // memmove per push); anything dropped is counted.
  static constexpr std::size_t kCompletionCap = 65536;
  void push_completion(const mv_completion& c) noexcept {
    std::size_t dropped = 0;
    try {
      std::lock_guard lock(completion_mutex);
      if (completions.size() >= kCompletionCap) {
        dropped = kCompletionCap / 4;
        completions.erase(completions.begin(),
                          completions.begin() + static_cast<std::ptrdiff_t>(dropped));
      }
      completions.push_back(c);
    } catch (...) {
      dropped += 1;
    }
    if (dropped != 0) {
      const auto total =
          completions_dropped.fetch_add(dropped, std::memory_order_relaxed) + dropped;
      ::mv::log::write(::mv::log::level::warn, "completion queue: dropped %zu (total %llu)",
                       dropped, static_cast<unsigned long long>(total));
    }
    if (completion_event) ::SetEvent(completion_event);
    // #291: the first image is on its way to the screen: the folder's tag
    // pass may start now (never ahead of the view, CLAUDE.md).
    // #612: and, once a session, the thumbnail cache's sweep.
    if (c.kind == static_cast<uint32_t>(MV_COMPLETION_IMAGE_OPENED) && c.status == static_cast<uint32_t>(MV_OK) &&
        image_shown_hook &&
        (tag_pass_due.load(std::memory_order_relaxed) ||
         thumb_sweep_due.load(std::memory_order_relaxed))) {
      try {
        image_shown_hook();
      } catch (...) {
      }
    }
  }
  std::function<void()> image_shown_hook;

  mv::gfx::com_ptr<ID3D11Device> copy_device() {
    std::lock_guard lock(device_mutex);
    return device;
  }
};

namespace {

using mv::abi::guard;
using mv::status;

// `session` is validated by every entry point before use. There is no way to
// tell a stale pointer from a live one across an ABI, so this checks only for
// null — the SafeHandle on the managed side is what actually prevents
// use-after-free, which is why docs/design/14 makes it non-negotiable.
constexpr bool valid(mv_session_t s) noexcept { return s != nullptr; }

mv_image_info info_from(const mv::image::display_image& cpu) noexcept {
  mv_image_info info{};
  info.width = cpu.width;
  info.height = cpu.height;
  info.format = static_cast<uint32_t>(cpu.format);
  info.icc_tagged = cpu.icc_tagged ? 1u : 0u;
  info.transfer_intent = static_cast<uint32_t>(cpu.intent);
  info.page_count = cpu.page_count;
  return info;
}

std::uint64_t key_for(const std::string& path) noexcept {
  return mv::canvas::item_key_for(path.data(), path.size());
}

// [caller holds image_mutex] Stores the CPU copy and hands the texture to the
// render thread, stamped with who it is (docs/design/04 step 4): the item key the
// caller decoded for and the view generation at this moment. A second publish
// with the same stamp is a refinement the render thread fades in without
// moving the camera; anything else is navigation.
//
// `key` is the identity of the folder entry, not necessarily of the file that
// was decoded: a pairing that shows a JPEG and then its RAW passes the same
// key for both so the RAW refines the JPEG.
void publish_locked(mv_session* session, std::uint64_t key, mv_image_info info,
                    std::shared_ptr<mv::image::display_image> cpu,
                    std::unique_ptr<mv::image::gpu_image> gpu) {
  session->info = info;
  if (cpu) {
    session->cpu = std::move(cpu);
    session->cpu_tiles.reset();
    session->cpu_key = key;
  }
  if (gpu) {
    gpu->item_key = key;
    gpu->view_generation = session->jobs.current_generation();
    if (gpu->tiles) session->cpu_tiles = gpu->tiles->source();
    mv::image::gpu_image* old = session->ready.exchange(gpu.release(), std::memory_order_acq_rel);
    delete old;
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
  }
}

bool publish_view(mv_session* session, const mv::job_context& ctx, std::uint64_t key,
                  mv_image_info info, std::shared_ptr<mv::image::display_image> cpu,
                  std::unique_ptr<mv::image::gpu_image> gpu) {
  std::lock_guard lock(session->image_mutex);
  if (ctx.gen() != session->jobs.current_generation()) return false;
  publish_locked(session, key, info, std::move(cpu), std::move(gpu));
  return true;
}

void publish_ready(mv_session* session, std::uint64_t key, mv_image_info info,
                   std::shared_ptr<mv::image::display_image> cpu,
                   std::unique_ptr<mv::image::gpu_image> gpu) {
  std::lock_guard lock(session->image_mutex);
  publish_locked(session, key, info, std::move(cpu), std::move(gpu));
}

void tiles_landed(void* user) noexcept {
  auto* session = static_cast<mv_session*>(user);
  if (session->image_ready_event) ::SetEvent(session->image_ready_event);
}

mv::image::tile_service& tile_service_for(mv_session* session) {
  std::lock_guard lock(session->tile_service_mutex);
  if (!session->tile_service) {
    session->tile_service =
        std::make_unique<mv::image::tile_service>(&session->jobs, &tiles_landed, session);
  }
  return *session->tile_service;
}

// [worker] The full-resolution GPU form of a decoded still: one texture, or -
// above ~64 MP or past the 16384 texture limit - a tiled pyramid with its
// overview (docs/design/04). `mip_limit` 1 is the top-level-only staging upload of
// the single-texture path; a tiled image has no such stage.
// `gate` (issue #166) holds back an over-budget single-texture create; the
// tiled path has its own budget (the tile service) and ignores it.
status upload_still(mv_session* session, ID3D11Device* device,
                    const std::shared_ptr<mv::image::display_image>& cpu,
                    const mv::job_context& ctx, std::uint32_t mip_limit,
                    std::unique_ptr<mv::image::gpu_image>& out,
                    const mv::image::create_gate* gate = nullptr) {
  if (mv::image::needs_tiles(cpu->width, cpu->height)) {
    std::shared_ptr<const mv::image::tile_source> reuse;
    {
      std::lock_guard lock(session->image_mutex);
      reuse = session->cpu_tiles;
    }
    auto uploaded = mv::image::upload_tiled(device, cpu, ctx.gen(), tile_service_for(session),
                                            &ctx, std::move(reuse));
    if (!uploaded) return uploaded.error();
    out = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
    return status::ok;
  }
  auto uploaded = mv::image::upload(device, *cpu, ctx.gen(), &ctx, mip_limit, gate);
  if (!uploaded) return uploaded.error();
  out = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
  out->quality = mip_limit == 1 ? mv::image::gpu_quality::full_top : mv::image::gpu_quality::full;
  return status::ok;
}

// Worker-only probe; never read a whole multi-gigabyte clip to identify it.
bool video_path(const std::string& path) {
  auto head = mv::io::read_prefix(path, mv::player::probe_bytes);
  return head && mv::player::is_video(mv::player::probe(head.value()));
}
// Milestone H, rule 3 for a clip landing on a moment: its cached JPEG-512 (the
// moment's row, else the clip's poster) goes up as a preview of the item while
// the clip opens and decodes forward to the sought frame, which replaces it. A
// cache lookup and a 512-px decode; nothing cached, nothing shown early.
void publish_clip_placeholder(mv_session* session, const std::string& path, std::int64_t moment_ms,
                              std::int64_t mtime_unix, std::uint64_t size,
                              const mv::job_context& ctx) {
  if (!session->thumbs.is_open()) return;
  // Foreground: no stat per candidate (issue #168). The read is the check, and
  // a row whose file has gone is dropped and the next candidate tried.
  std::optional<std::vector<std::uint8_t>> bytes;
  for (const mv::image::thumb_key& key :
       {mv::image::moment_thumb_key(path, moment_ms, mtime_unix, size),
        mv::image::thumb_key{path, mtime_unix, size}}) {
    if (ctx.cancelled()) return;
    auto hit = session->thumbs.lookup_unverified(key);
    if (!hit || hit.value().empty()) continue;
    auto read = mv::io::read_all(hit.value());
    if (!read) {
      session->thumbs.forget(key);
      continue;
    }
    bytes = std::move(read).value();
    break;
  }
  if (!bytes || ctx.cancelled()) return;
  auto decoded = mv::image::decode_bytes(bytes.value(), &ctx, 1);
  if (!decoded) return;
  auto dev = session->copy_device();
  if (!dev) return;
  auto uploaded = mv::image::upload(dev.Get(), decoded.value(), ctx.gen(), &ctx, 1);
  if (!uploaded) return;
  auto gpu = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
  gpu->quality = mv::image::gpu_quality::preview;
  std::lock_guard lock(session->image_mutex);
  if (ctx.gen() != session->jobs.current_generation()) return;
  // session->info is left as it was: the placeholder is not the clip's size.
  publish_locked(session, key_for(path), session->info, nullptr, std::move(gpu));
}

// `media`: the file to play when it is not `path` itself (a remote folder's
// clip, fetched into the cache: docs/plans/desktop-client.md). `path` stays
// the item's key for the selection and the listing.
status open_video_worker(mv_session* session, const std::string& path, const mv::job_context& ctx,
                         const std::string* media = nullptr) {
  auto device = session->copy_device();
  if (!device) return status::device_lost;
  // Milestone H: a clip opened from search results lands paused on its moment
  // (docs/design/17 "Enter on a video tile opens the clip and seeks to that PTS").
  std::int64_t moment_ms = -1;
  std::int64_t item_mtime = 0;
  std::uint64_t item_size = 0;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_is_list && session->folder_selected < session->folder_items.size() &&
        session->folder_items[session->folder_selected].path == path) {
      const auto& selected_item = session->folder_items[session->folder_selected];
      moment_ms = selected_item.moment_ms;
      item_mtime = selected_item.mtime_unix;
      item_size = selected_item.size;
    }
  }
  if (moment_ms >= 0) publish_clip_placeholder(session, path, moment_ms, item_mtime, item_size, ctx);
  auto result = mv::player::open_media((media ? *media : path).c_str(), device.Get());
  if (!result) return result.error();
  auto* source = result.value();
  if (ctx.cancelled()) { mv::player::close_media(source); return status::cancelled; }
  const auto info = source->info();
  // Refused (and closed) when the view has already moved past this generation.
  if (!session->video.publish(source, ctx.gen())) return status::cancelled;
  if (moment_ms >= 0) {
    const std::int64_t at_ns = moment_ms * 1'000'000;
    session->video.command([at_ns](mv::player::media_source& s) {
      s.pause();
      s.seek(at_ns, true);
    });
  }
  mv_completion c{};
  c.kind = MV_COMPLETION_VIDEO_OPENED; c.status = MV_OK;
  c.generation = ctx.gen(); c.payload = info.duration_ns;
  session->push_completion(c);
  if (session->image_ready_event) ::SetEvent(session->image_ready_event);
  return status::ok;
}

bool path_is_selected(mv_session* session, const std::string& path) {
  std::lock_guard lock(session->folder_mutex);
  // Before the listing lands, the file the folder was opened on is the one
  // on screen: mv_folder_open starts its decode beside the scan, not after.
  if (session->folder_items.empty()) {
    return !path.empty() && path == session->folder_select_path;
  }
  if (session->folder_selected >= session->folder_items.size()) return false;
  const auto& item = session->folder_items[session->folder_selected];
  // #833: the blurred copy of a flagged item decodes and publishes as the
  // selection (mv_folder_select), so the canvas shows it and the host's
  // loading pulse ends.
  return item.path == path || (session->selected_blurred && !item.blur_path.empty() && item.blur_path == path);
}

// Issue #166: wakes upload gates to re-check (the canvas stopped, a
// selection, closing).
void wake_upload_gates(mv_session* session) noexcept { session->upload_gate_cv.notify_all(); }

// The backstop for a wake the render thread's lock-free notify can miss.
constexpr auto k_upload_gate_poll = std::chrono::milliseconds(50);

// [worker] Issue #166's budget for a full-resolution single texture. A
// neighbour's create bigger than one frame's upload budget would hold the
// device lock (ID3D10Multithread) across presents while the user pans or zooms
// the current image, so it waits until the canvas stops moving. What is on
// screen never waits: the selected path (including a neighbour the user has
// just landed on, handed off mid-wait) goes at once, as does any create that
// fits the budget. False when the job was cancelled or the session is closing.
struct neighbour_create_gate {
  mv_session* session = nullptr;
  const std::string* path = nullptr;
  const mv::job_context* ctx = nullptr;
};

bool wait_for_still_canvas(void* user, std::uint64_t texture_bytes) {
  const auto& g = *static_cast<const neighbour_create_gate*>(user);
  mv_session* session = g.session;
  if (texture_bytes <= mv::image::k_frame_budget_create_bytes) return true;
  for (;;) {
    if (session->closing.load(std::memory_order_acquire) || g.ctx->cancelled()) return false;
    if (!session->canvas_moving.load(std::memory_order_acquire)) return true;
    if (path_is_selected(session, *g.path)) return true;
    // Any wake (or the poll) goes round the checks above again.
    std::unique_lock lock(session->upload_gate_mutex);
    if (!session->canvas_moving.load(std::memory_order_acquire)) continue;
    (void)session->upload_gate_cv.wait_for(lock, k_upload_gate_poll);
  }
}

void push_folder_selected(mv_session* session, uint32_t index) {
  mv_completion c{};
  c.kind = MV_COMPLETION_FOLDER_SELECTED;
  c.status = MV_OK;
  c.payload = static_cast<int64_t>(index);
  session->push_completion(c);
}

std::unique_ptr<mv::image::gpu_image> clone_gpu(const mv::image::gpu_image& src) {
  auto p = std::make_unique<mv::image::gpu_image>();
  *p = src;
  return p;
}

// docs/design/02 sizes the viewer cache in bytes, not entries: five 45 MP stills and
// five phone JPEGs are the same count and a 10x difference in VRAM. A fixed
// count of 5 also meant the +/-2 prefetch window evicted itself, so every step
// re-decoded neighbours it had just paid for.
constexpr std::size_t lru_byte_budget = 512ull * 1024 * 1024;
constexpr std::size_t lru_min_entries = 3;
constexpr std::size_t lru_max_entries = 12;

std::size_t gpu_bytes(const mv::image::gpu_image& gpu) noexcept {
  // RGBA8; a full mip chain adds a third again.
  const std::size_t top = static_cast<std::size_t>(gpu.width) * gpu.height * 4;
  return gpu.mip_levels > 1 ? top + top / 3 : top;
}

void lru_put(mv_session* session, std::string path, const mv::image::gpu_image& gpu,
             mv_image_info info) {
  // A tiled image is not cached across navigation: its tiles are view-tied
  // and its CPU pyramid is hundreds of MB. A revisit decodes again.
  if (gpu.tiles) return;
  std::lock_guard lock(session->lru_mutex);
  for (auto it = session->lru.begin(); it != session->lru.end(); ++it) {
    if (it->path == path) {
      session->lru.erase(it);
      break;
    }
  }
  mv_session::lru_slot slot;
  slot.path = std::move(path);
  slot.gpu = clone_gpu(gpu);
  slot.info = info;
  session->lru.push_back(std::move(slot));

  std::size_t total = 0;
  for (const auto& s : session->lru) total += s.gpu ? gpu_bytes(*s.gpu) : 0;
  while (session->lru.size() > lru_max_entries ||
         (session->lru.size() > lru_min_entries && total > lru_byte_budget)) {
    total -= session->lru.front().gpu ? gpu_bytes(*session->lru.front().gpu) : 0;
    session->lru.erase(session->lru.begin());
  }
}

bool lru_publish(mv_session* session, const std::string& path) {
  std::unique_ptr<mv::image::gpu_image> gpu;
  mv_image_info info{};
  {
    std::lock_guard lock(session->lru_mutex);
    for (auto it = session->lru.begin(); it != session->lru.end(); ++it) {
      if (it->path != path || !it->gpu) continue;
      gpu = clone_gpu(*it->gpu);
      info = it->info;
      auto slot = std::move(*it);
      session->lru.erase(it);
      session->lru.push_back(std::move(slot));
      break;
    }
  }
  if (!gpu) return false;
  std::lock_guard image_lock(session->image_mutex);
  // The CPU copy belongs to the previous decode, not to this item: keeping it
  // pinned a 400 MB still behind a cached phone JPEG, and a device rebuild
  // would have re-uploaded the wrong picture.
  session->cpu.reset();
  session->cpu_tiles.reset();
  session->cpu_key = 0;
  gpu->quality = mv::image::gpu_quality::full;
  publish_locked(session, key_for(path), info, nullptr, std::move(gpu));
  return true;
}

// #833 sensitive content: ABI 0.51 flag bits of a folder item.
constexpr uint32_t kItemSensitive = 8u;   // blurred now: its tile is blur_path
constexpr uint32_t kItemRevealed = 16u;   // in the set, shown this run ("Show")

uint32_t sensitive_bits(const std::string& path) {
  if (!mv::addon::in_sensitive_set(path)) return 0;
  return mv::addon::is_revealed(path) ? kItemRevealed : kItemSensitive;
}

// The tile the chrome may show: never the picture while it is blurred (""
// until its blurred copy is made, so the chrome draws its placeholder).
const std::string& shown_thumb(const mv_session::folder_item& it, uint32_t bits) {
  if (bits & kItemSensitive) return it.blur_path;
  return it.thumb_path;
}

status copy_utf8(const std::string& s, char* buf, uint32_t cap, uint32_t* out_bytes) {
  const auto need = static_cast<uint32_t>(s.size() + 1);
  if (out_bytes) *out_bytes = need;
  if (buf == nullptr || cap == 0) return status::invalid_arg;
  const uint32_t n = need <= cap ? need : cap;
  std::memcpy(buf, s.c_str(), n - 1);
  buf[n - 1] = '\0';
  return status::ok;
}

// `front`: the tile is on screen (mv_folder_thumbs_visible), so its job goes
// ahead of the folder's backfill instead of behind it.
void submit_thumb_at(mv_session* session, uint32_t index, bool front = false) {
  mv_session::folder_item item;
  std::uint32_t folder_gen = 0;
  std::shared_ptr<std::atomic<mv::generation>> wanted;  // a remote tile's: called off when its cell goes
  {
    std::lock_guard lock(session->folder_mutex);
    if (index >= session->folder_items.size()) return;
    const auto& have = session->folder_items[index];
    if (!have.thumb_path.empty() && (!have.blur_path.empty() || !mv::addon::is_sensitive(have.path))) return;
    item = session->folder_items[index];
    folder_gen = session->folder_generation.load(std::memory_order_relaxed);
    if (mv::remote::is_key(item.path)) {
      // An entry of an earlier listing (another folder at the same index) is not this one.
      for (auto it = session->remote_tiles.begin(); it != session->remote_tiles.end();) {
        if (it->second.first != folder_gen) {
          it->second.second->store(2, std::memory_order_release);
          it = session->remote_tiles.erase(it);
        } else {
          ++it;
        }
      }
      auto& slot = session->remote_tiles[index];
      if (slot.second && slot.second->load(std::memory_order_acquire) == 1) return;  // already asked, not called off
      slot = {folder_gen, std::make_shared<std::atomic<mv::generation>>(1)};
      wanted = slot.second;
    }
  }
  if (!session->thumbs.is_open()) {
    if (auto dir = mv::io::thumb_cache_dir()) {
      (void)session->thumbs.open(dir.value());
    }
  }

  const auto correlation = mv::abi::current_correlation_id();
  auto job = [session, item, index, folder_gen, wanted](const mv::job_context& ctx) -> status {
    if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
      return status::cancelled;
    }
    // Sets the tile's thumbnail, unless a watcher refresh relisted the
    // folder meanwhile: the file is in the cache either way (keyed by
    // path, mtime and size), so the refresh's own job for it is a hit.
    // #833: a picture in the sensitive set gets its blurred copy too (from
    // the tile, on this job thread), cached beside it under its own key.
    auto land = [&](std::string thumb) {
      std::string blur;
      if (mv::addon::is_sensitive(item.path)) {
        auto b = mv::image::blurred_thumb_file(session->thumbs, item.path, item.mtime_unix, item.size,
                                               item.moment_ms, thumb);
        if (b) blur = std::move(b).value();
      }
      std::lock_guard lock(session->folder_mutex);
      if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) return;
      if (index < session->folder_items.size() &&
          session->folder_items[index].path == item.path) {
        session->folder_items[index].thumb_path = std::move(thumb);
        if (!blur.empty()) session->folder_items[index].blur_path = std::move(blur);
      }
    };
    // Already there: a visible tile's job ran ahead of this one (the
    // backfill's), or the other way round. Nothing to do or to report.
    {
      std::lock_guard lock(session->folder_mutex);
      if (index < session->folder_items.size() &&
          session->folder_items[index].path == item.path &&
          !session->folder_items[index].thumb_path.empty() &&
          (!session->folder_items[index].blur_path.empty() || !mv::addon::is_sensitive(item.path))) {
        return status::cancelled;
      }
    }
    // Milestone H: a result list's clip tile shows its matched moment (the
    // pack's `path#t=ms` row, image/thumb.h), made here from that one frame
    // when the pack has not stored it; the poster below if it cannot be.
    // #354: a document's moment is its matched page (page 0 is its own tile).
    if ((item.moment_ms >= 0 && video_path(item.path)) ||
        (item.moment_ms > 0 && mv::io::is_document_name(item.path))) {
      const mv::image::thumb_key mkey =
          mv::image::moment_thumb_key(item.path, item.moment_ms, item.mtime_unix, item.size);
      std::string moment_file;
      if (auto mhit = session->thumbs.lookup(mkey); mhit && !mhit.value().empty()) {
        moment_file = std::move(mhit).value();
      } else if (auto frame = mv::addon::media::encode_moment_thumb(item.path, item.moment_ms)) {
        if (auto mstored = session->thumbs.store(mkey, frame.value())) {
          moment_file = std::move(mstored).value();
        }
      }
      if (!moment_file.empty()) {
        land(std::move(moment_file));
        return status::ok;
      }
    }
    mv::image::thumb_key key{item.path, item.mtime_unix, item.size};
    if (auto hit = session->thumbs.lookup(key)) {
      if (!hit.value().empty()) {
        land(std::move(hit).value());
        return status::ok;
      }
    }
    // A camera dump is photos and clips in one folder. Skipping the clips
    // here is what listed every video as a blank tile: the strip and the
    // gallery both read this path, so "no thumb" is the whole carousel.
    // The poster frame is a one-shot software decode on this pool thread —
    // it never touches the D3D11VA session the playing clip is using.
    std::vector<std::uint8_t> jpeg_bytes;
    if (mv::remote::is_key(item.path)) {
      // 0.44: another computer's file: its tile (whole for a small still,
      // its head for a large one, a clip's poster by range reads).
      // Issue #835: cancelled once its cell leaves the screen (mv_folder_thumbs_visible); the
      // library waits for a turn (two tiles on the network at once) and stops there.
      const mv::job_context tile_ctx = wanted ? mv::job_context(ctx.id(), 1, wanted.get(), ctx.worker_index()) : ctx;
      auto tile = mv::abi::remote_source::tile(item.path, &tile_ctx);
      {
        std::lock_guard lock(session->folder_mutex);
        if (auto it = session->remote_tiles.find(index); it != session->remote_tiles.end() && it->second.second == wanted) {
          session->remote_tiles.erase(it);
        }
      }
      if (!tile) return tile.error();
      jpeg_bytes = std::move(tile).value();
    } else if (video_path(item.path)) {
      auto poster = mv::player::poster_frame(item.path.c_str(), mv::image::kThumbLongEdge, &ctx);
      if (!poster) return poster.error();
      auto encoded = mv::image::encode_thumb_rgba(poster.value().rgba, poster.value().width,
                                                  poster.value().height);
      if (!encoded) return encoded.error();
      jpeg_bytes = std::move(encoded).value();
    } else {
      auto bytes = mv::io::read_all(item.path);
      if (!bytes) return bytes.error();
      if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
        return status::cancelled;
      }
      auto jpeg = mv::image::make_thumb_jpeg(bytes.value(), &ctx);
      if (!jpeg) return jpeg.error();
      jpeg_bytes = std::move(jpeg).value();
    }
    const auto& jpeg = jpeg_bytes;
    auto stored = session->thumbs.store(key, jpeg);
    if (!stored) return stored.error();
    land(std::move(stored).value());
    return status::ok;
  };
  auto done = [session, correlation, index, folder_gen](mv::job_id id, mv::generation, status result) {
    if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) return;
    if (result == status::cancelled) return;
    mv_completion c{};
    c.kind = MV_COMPLETION_THUMB_READY;
    c.status = static_cast<uint32_t>(result);
    c.job_id = id;
    c.correlation_id = correlation;
    c.generation = folder_gen;
    c.payload = static_cast<int64_t>(index);
    session->push_completion(c);
  };
  if (front) {
    (void)session->jobs.submit_front(mv::background_generation, std::move(job), std::move(done));
  } else {
    (void)session->jobs.submit_at(mv::background_generation, std::move(job), std::move(done));
  }
}

// The tiles on screen, ahead of the folder's backfill. Each goes to the front
// of the lane, so walking the range last to first leaves `first` to run first.
// A tile whose job the backfill already ran is skipped at submit; one whose
// backfill job is still queued finds the thumbnail set when it gets there.
void submit_visible_thumbs(mv_session* session, uint32_t first, uint32_t count) {
  uint32_t n = 0;
  {
    std::lock_guard lock(session->folder_mutex);
    n = static_cast<uint32_t>(session->folder_items.size());
  }
  if (first >= n || count == 0) return;
  const uint32_t last = count > n - first ? n : first + count;
  {
    // Issue #835: another computer's tiles whose cells have left the screen are called off
    // (a few cells either side are kept: the strip scrolls back by them often).
    constexpr uint32_t kKeep = 8;
    const uint32_t lo = first > kKeep ? first - kKeep : 0;
    const uint32_t hi = last + kKeep;
    std::lock_guard lock(session->folder_mutex);
    for (auto it = session->remote_tiles.begin(); it != session->remote_tiles.end();) {
      if ((it->first < lo || it->first >= hi) && it->first != session->folder_selected) {
        it->second.second->store(2, std::memory_order_release);
        it = session->remote_tiles.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (uint32_t i = last; i > first; --i) submit_thumb_at(session, i - 1, true);
}

// A cancelled open is navigation, not a failure; only a real error reaches the
// canvas. Wakes an idle render thread so the card replaces the old item now.
void note_open_failure(mv_session* session, mv::generation gen, status result) {
  if (result == status::ok || result == status::cancelled) return;
  session->open_failure.store((static_cast<std::uint64_t>(gen) << 32) |
                                  static_cast<std::uint32_t>(result),
                              std::memory_order_release);
  if (session->image_ready_event) ::SetEvent(session->image_ready_event);
}

void push_image_opened(mv_session* session, std::uint64_t correlation, mv::generation gen,
                       status result) {
  mv_completion c{};
  c.kind = MV_COMPLETION_IMAGE_OPENED;
  c.status = static_cast<uint32_t>(result);
  c.correlation_id = correlation;
  c.generation = gen;
  if (result == status::ok) {
    std::lock_guard lock(session->image_mutex);
    c.payload = (static_cast<int64_t>(session->info.width) << 32) |
                static_cast<int64_t>(session->info.height);
  }
  session->push_completion(c);
}

enum class decode_claim { submit, duplicate, handed_off };

// `out` is the new job's ticket (submit) or the running job's (handed_off).
decode_claim claim_decode(mv_session* session, const std::string& path, mv::generation gen,
                          std::uint32_t folder_gen, std::shared_ptr<mv_session::decode_ticket>& out) {
  std::lock_guard lock(session->lru_mutex);
  for (auto& d : session->decode_inflight) {
    if (d.path != path) continue;
    // Issue #435: a job from an older listing cancels itself at its
    // folder_generation check, so it can neither stand in for this one nor be
    // handed it. A folder or result list opened over a neighbour's prefetch
    // keeps the job generation, and that prefetch used to swallow the decode.
    if (d.folder_gen != folder_gen) continue;
    const mv::generation running = d.ticket->handoff.load(std::memory_order_acquire);
    if (running == gen) return decode_claim::duplicate;
    // An older job is doomed by the navigation that bumped the counter, so it
    // must not suppress the decode of the image the user has landed on -
    // unless it is running and can be handed that navigation instead.
    if (d.handoff_ok && running < gen) {
      d.ticket->handoff.store(gen, std::memory_order_release);
      out = d.ticket;
      return decode_claim::handed_off;
    }
  }
  auto ticket = std::make_shared<mv_session::decode_ticket>();
  ticket->handoff.store(gen, std::memory_order_relaxed);
  session->decode_inflight.push_back({path, folder_gen, false, ticket});
  out = std::move(ticket);
  return decode_claim::submit;
}

void allow_handoff(mv_session* session, const mv_session::decode_ticket* ticket, bool ok) {
  std::lock_guard lock(session->lru_mutex);
  for (auto& d : session->decode_inflight) {
    if (d.ticket.get() == ticket) {
      d.handoff_ok = ok;
      return;
    }
  }
}

// Returns the generation the job finished under: its own, or the one it was
// handed. Read under the lock so no hand-off can land after the release.
mv::generation release_decode(mv_session* session, const mv_session::decode_ticket* ticket) {
  std::lock_guard lock(session->lru_mutex);
  for (auto it = session->decode_inflight.begin(); it != session->decode_inflight.end(); ++it) {
    if (it->ticket.get() == ticket) {
      session->decode_inflight.erase(it);
      break;
    }
  }
  return ticket->handoff.load(std::memory_order_acquire);
}

// [worker] A folder decode's full-quality publish. Marks the ticket shown in
// the same critical section, so a hand-off preview cannot follow it on.
void publish_decoded(mv_session* session, mv_session::decode_ticket& ticket, std::uint64_t key,
                     mv_image_info info, std::shared_ptr<mv::image::display_image> cpu,
                     std::unique_ptr<mv::image::gpu_image> gpu) {
  std::lock_guard lock(session->image_mutex);
  publish_locked(session, key, info, std::move(cpu), std::move(gpu));
  ticket.shown.store(true, std::memory_order_relaxed);
}

// Whether the full decode of `path` is what the session already shows: an
// early open (mv_folder_open) can finish before the listing it raced lands.
bool full_decode_shown(mv_session* session, const std::string& path) {
  std::lock_guard lock(session->image_mutex);
  return session->cpu && session->cpu_key == key_for(path);
}

// A folder decode is view-tied work, not background work. docs/design/02: "Navigating
// away bumps the generation; in-flight decodes check it and abandon. Without
// this, fast arrow-key scrubbing through a folder queues 200 decodes and the
// app feels like it's chewing gum." Submitting these at background_generation
// opted every one of them out of exactly that, so holding an arrow key queued
// five uncancellable full decodes (each with a CPU Mitchell mip pyramid) per
// step and the pool spent a second finishing dead work after the key came up.
// PR 6 animation, only for the item on screen and only after its still is up
// (rule 3: frame 0 is the first pixel). Prefetched neighbours never open one.
// A still (one-frame WebP, PNG without acTL) is refused by open_animation; a
// one-frame GIF is found out by the feed and ends there.
void maybe_publish_animation(mv_session* session, const std::string& path,
                             std::vector<std::uint8_t>&& bytes, const mv::job_context& ctx) {
  if (ctx.cancelled() || !path_is_selected(session, path)) return;
  const auto family = mv::codec::probe(bytes);
  if (family != mv::codec::format_family::gif && family != mv::codec::format_family::webp &&
      family != mv::codec::format_family::png) {
    return;
  }
  auto shared = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
  auto opened = mv::codec::open_animation(std::move(shared));
  if (!opened) return;
  if (ctx.cancelled() || !path_is_selected(session, path)) return;
  session->animation.publish(std::move(opened).value(), ctx.gen());
}

// An item served from the LRU (a revisit) never reaches the decode path, so its
// animation is opened here: a worker probes the magic bytes and only reads the
// whole file for an animated family.
void submit_animation_open(mv_session* session, std::string path, mv::generation gen) {
  (void)session->jobs.submit_at(
      gen, [session, path = std::move(path)](const mv::job_context& ctx) -> status {
        if (ctx.cancelled() || !path_is_selected(session, path)) return status::ok;
        auto head = mv::io::read_prefix(path, 16);
        if (!head) return head.error();
        const auto family = mv::codec::probe(head.value());
        if (family != mv::codec::format_family::gif && family != mv::codec::format_family::webp &&
            family != mv::codec::format_family::png) {
          return status::ok;
        }
        auto bytes = mv::io::read_all(path);
        if (!bytes) return bytes.error();
        maybe_publish_animation(session, path, std::move(bytes).value(), ctx);
        return status::ok;
      });
}

// A first pixel that is the file's own embedded image (a RAW's JPEG, a HEIC's
// thumbnail item), not a DCT-scaled JPEG: the full decode then goes up once,
// with mips, instead of staging a mip-less copy over it.
bool embedded_preview(const mv::image::display_image& preview) noexcept {
  return preview.format == mv::codec::format_family::raw ||
         preview.format == mv::codec::format_family::heic;
}

// The user landed on a path whose prefetch decode is running and was handed
// this navigation (claim_decode). That decode skipped the first-pixel preview,
// which is only made for the image on screen, and rule 3 still owes one: this
// makes it on its own and stands down once the full decode is up.
void submit_handoff_preview(mv_session* session, std::string path, mv::generation gen,
                            std::shared_ptr<mv_session::decode_ticket> ticket) {
  const auto correlation = mv::abi::current_correlation_id();
  (void)session->jobs.submit_at(
      gen, [session, path = std::move(path), ticket = std::move(ticket),
            correlation](const mv::job_context& ctx) -> status {
        const mv::crash_context::correlation_scope crash_cid(correlation);  // docs/design/13
        if (ctx.cancelled() || ticket->shown.load(std::memory_order_relaxed)) return status::ok;
        if (video_path(path)) return status::ok;  // never read a whole clip for a preview
        auto bytes = mv::io::read_all(path);
        if (!bytes) return status::ok;  // the decode it stands in for reports failures
        if (ctx.cancelled() || ticket->shown.load(std::memory_order_relaxed)) return status::ok;
        auto preview = mv::image::decode_first_pixel(bytes.value(), &ctx);
        if (!preview) return status::ok;  // no cheap first pixel for this format
        auto dev = session->copy_device();
        if (!dev) return status::ok;
        auto uploaded = mv::image::upload(dev.Get(), preview.value(), ctx.gen(), &ctx, 1);
        if (!uploaded) return status::ok;
        auto gpu = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
        gpu->quality = mv::image::gpu_quality::preview;
        if (!path_is_selected(session, path)) return status::ok;
        {
          std::lock_guard lock(session->image_mutex);
          if (ticket->shown.load(std::memory_order_relaxed) ||
              ctx.gen() != session->jobs.current_generation()) {
            return status::ok;
          }
          publish_locked(session, key_for(path), info_from(preview.value()), nullptr,
                         std::move(gpu));
        }
        push_image_opened(session, correlation, ctx.gen(), status::ok);
        return status::ok;
      });
}

void submit_decode_to_lru(mv_session* session, std::string path, mv::generation gen) {
  const std::uint32_t folder_gen = session->folder_generation.load(std::memory_order_relaxed);
  std::shared_ptr<mv_session::decode_ticket> ticket;
  switch (claim_decode(session, path, gen, folder_gen, ticket)) {
    case decode_claim::duplicate:
      return;
    case decode_claim::handed_off:
      submit_handoff_preview(session, std::move(path), gen, std::move(ticket));
      return;
    case decode_claim::submit:
      break;
  }
  const auto correlation = mv::abi::current_correlation_id();
  (void)session->jobs.submit_at(
      gen,
      [session, path, folder_gen, correlation, ticket](const mv::job_context& pool_ctx) -> status {
        const mv::crash_context::correlation_scope crash_cid(correlation);  // docs/design/13
        allow_handoff(session, ticket.get(), true);
        const mv::job_context ctx = pool_ctx.handed_off_via(&ticket->handoff);
        if (ctx.cancelled()) return status::cancelled;
        if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
          return status::cancelled;
        }
        // 0.44 (docs/plans/desktop-client.md): another computer's file. Its
        // tile first, on screen at once (rule 3 over the network), then its
        // original fetched into the cache; everything below reads that file.
        const std::string* media = &path;
        std::string fetched;  // a remote item's original, once here
        if (mv::remote::is_key(path)) {
          const bool selected = path_is_selected(session, path);
          if (!selected) {
            // The ±2 prefetch fetches a still of a modest size only; a clip, or
            // anything large, waits to be landed on (the Mac's kRemotePrefetchMax).
            const auto st = mv::abi::remote_source::stamp(path);
            if (video_path(path) || !st || st->first > mv::abi::remote_source::kPrefetchMaxBytes) return status::ok;
          } else {
            std::optional<std::vector<std::uint8_t>> tile = mv::abi::remote_source::cached_tile(path);
            if (!tile) {
              if (auto made = mv::abi::remote_source::tile(path, &ctx)) tile = std::move(made).value();
            }
            if (ctx.cancelled()) return status::cancelled;
            if (tile) {
              if (auto preview = mv::image::decode_first_pixel(*tile, &ctx)) {
                if (auto dev = session->copy_device()) {
                  if (auto up = mv::image::upload(dev.Get(), preview.value(), ctx.gen(), &ctx, 1)) {
                    auto gpu = std::make_unique<mv::image::gpu_image>(std::move(up).value());
                    gpu->quality = mv::image::gpu_quality::preview;
                    if (path_is_selected(session, path)) {
                      publish_ready(session, key_for(path), info_from(preview.value()), nullptr, std::move(gpu));
                      push_image_opened(session, correlation, ctx.gen(), status::ok);
                    }
                  }
                }
              }
            }
          }
          auto local = mv::abi::remote_source::fetch(path, &ctx);
          if (!local) return local.error();
          if (ctx.cancelled()) return status::cancelled;
          fetched = std::move(local).value();
          media = &fetched;
        }
        if (video_path(path)) {
          if (!path_is_selected(session, path)) return status::ok;
          const status opened = open_video_worker(session, path, ctx, media == &path ? nullptr : media);
          if (opened == status::ok) ticket->shown.store(true, std::memory_order_relaxed);
          return opened;
        }
        auto bytes = mv::io::read_all(*media);
        if (!bytes) return bytes.error();
        if (ctx.cancelled()) return status::cancelled;

        // First pixel is the DCT 1/4 preview, and only for the image actually
        // on screen — a prefetched neighbour has nothing to show it on.
        bool embedded_preview_ready = false;
        if (path_is_selected(session, path)) {
          if (auto preview = mv::image::decode_first_pixel(bytes.value(), &ctx)) {
            if (ctx.cancelled()) return status::cancelled;
            if (auto dev = session->copy_device()) {
              auto uploaded = mv::image::upload(dev.Get(), preview.value(), ctx.gen(), &ctx, 1);
              if (uploaded) {
                auto gpu = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
                gpu->quality = mv::image::gpu_quality::preview;
                if (path_is_selected(session, path)) {
                  publish_ready(session, key_for(path), info_from(preview.value()), nullptr,
                                std::move(gpu));
                  embedded_preview_ready = embedded_preview(*preview);
                  push_image_opened(session, correlation, ctx.gen(), status::ok);
                }
              } else if (uploaded.error() == status::cancelled) {
                return status::cancelled;
              }
            }
          } else if (preview.error() == status::cancelled) {
            return status::cancelled;
          }
        }

        // A neighbour's RAW develops on one thread. Landing on it mid-develop
        // is not handed off: a fresh decode at raw_foreground_threads(), with
        // its own preview, finishes first. Closed before the selection is read,
        // so a hand-off can never catch this job on its one-thread path.
        const bool raw = mv::codec::looks_like_raw(bytes.value());
        if (raw) allow_handoff(session, ticket.get(), false);
        const bool foreground = path_is_selected(session, path);
        auto decoded = mv::image::decode_bytes(
            bytes.value(), &ctx, foreground ? mv::codec::raw_foreground_threads() : 1u);
        if (raw) allow_handoff(session, ticket.get(), true);
        if (!decoded) return decoded.error();
        if (ctx.cancelled()) return status::cancelled;
        if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
          return status::cancelled;
        }
        auto cpu = std::make_shared<mv::image::display_image>(std::move(decoded).value());
        const mv_image_info info = info_from(*cpu);
        const bool tiled = mv::image::needs_tiles(cpu->width, cpu->height);
        // A tiled neighbour is not prefetched: it would never enter the LRU
        // (lru_put) and its pyramid is the expensive part. Dropped here.
        if (tiled && !path_is_selected(session, path)) return status::ok;

        // Issue #166: a neighbour's over-budget create waits out a pan or zoom
        // of the image on screen; the selected path never waits.
        neighbour_create_gate gate_state{session, &path, &ctx};
        const mv::image::create_gate gate{&wait_for_still_canvas, &gate_state};
        auto upload_and_publish = [&](std::uint32_t mip_limit) -> status {
          auto dev = session->copy_device();
          if (!dev) {
            if (path_is_selected(session, path)) {
              publish_decoded(session, *ticket, key_for(path), info, cpu, nullptr);
            }
            return status::ok;
          }
          std::unique_ptr<mv::image::gpu_image> gpu;
          const status up = upload_still(session, dev.Get(), cpu, ctx, mip_limit, gpu, &gate);
          if (up != status::ok) return up;
          if (ctx.cancelled()) return status::cancelled;
          lru_put(session, path, *gpu, info);
          if (path_is_selected(session, path)) {
            publish_decoded(session, *ticket, key_for(path), info, cpu, std::move(gpu));
            push_image_opened(session, correlation, ctx.gen(), status::ok);
          }
          return status::ok;
        };

        // The CPU mip pyramid of a large still costs more than the decode did.
        // Get the top level on screen first, then pay for the pyramid - same
        // staging mv_image_open already uses (docs/design/04). A tiled image has no
        // such stage: its overview is small and its tiles come on demand.
        const bool large = !tiled &&
            static_cast<std::uint64_t>(cpu->width) * cpu->height >= 2048ull * 2048ull;
        // A RAW (or a HEIC's thumbnail) already has a usable preview. Publish
        // its full texture once, with mips, avoiding a second large upload
        // during the cross-fade.
        if (large && !embedded_preview_ready && path_is_selected(session, path)) {
          const status first = upload_and_publish(1);
          if (first != status::ok) return first;
          if (ctx.cancelled()) return status::cancelled;
        }
        const status still = upload_and_publish(0);
        if (still != status::ok) return still;
        maybe_publish_animation(session, path, std::move(bytes).value(), ctx);
        return status::ok;
      },
      [session, path, correlation, ticket](mv::job_id, mv::generation submitted, status result) {
        const mv::generation ended = release_decode(session, ticket.get());
        if (result == status::ok || result == status::cancelled) {
          // Handed this navigation just as it gave up on the last one, or as
          // it finished without showing anything (a neighbour clip is only
          // probed, a tiled one dropped): the hand-off promised the image, so
          // decode it now.
          if (ended != submitted && !ticket->shown.load(std::memory_order_relaxed) &&
              ended == session->jobs.current_generation() && path_is_selected(session, path)) {
            submit_decode_to_lru(session, path, ended);
          }
          return;
        }
        // A failure on the visible image still has to clear the host's
        // "loading" state; success already reported at publish time.
        if (result != status::ok && path_is_selected(session, path)) {
          push_image_opened(session, correlation, ended, result);
          note_open_failure(session, ended, result);
        }
      });
}

void submit_prefetch(mv_session* session, uint32_t index, mv::generation gen) {
  std::vector<std::string> paths;
  {
    std::lock_guard lock(session->folder_mutex);
    const auto n = session->folder_items.size();
    if (index >= n) return;
    const int offsets[] = {1, -1, 2, -2};
    for (int off : offsets) {
      const int i = static_cast<int>(index) + off;
      if (i < 0 || static_cast<std::size_t>(i) >= n) continue;
      paths.push_back(session->folder_items[static_cast<std::size_t>(i)].path);
    }
  }
  for (const auto& p : paths) {
    bool hit = false;
    {
      std::lock_guard lock(session->lru_mutex);
      for (const auto& s : session->lru) {
        if (s.path == p) {
          hit = true;
          break;
        }
      }
    }
    if (!hit) submit_decode_to_lru(session, p, gen);
  }
}

void submit_selected_decode(mv_session* session, uint32_t index, mv::generation gen);
void apply_folder_list(mv_session* session, std::vector<mv::io::listed_item> listed,
                       bool changed, std::uint64_t epoch);

// 0.48: the folder's other files, published before the listing's FOLDER_READY
// so a host reading them on that completion sees this pass's set.
void set_folder_files(mv_session* session, std::uint64_t epoch, std::vector<mv::io::dir_entry> files) {
  std::lock_guard lock(session->folder_mutex);
  if (session->folder_epoch != epoch) return;  // closed or replaced meanwhile
  session->folder_files = std::move(files);
}

std::uint64_t folder_epoch_now(mv_session* session) {
  std::lock_guard lock(session->folder_mutex);
  return session->folder_epoch;
}

// Child folders for gallery tiles. Additive: a failed subdir scan leaves the
// previous tiles rather than wiping a listing that still has files.
void refresh_subdirs(mv_session* session, std::uint64_t epoch) {
  std::string dir;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_epoch != epoch) return;
    dir = session->folder_dir;
  }
  if (dir.empty()) return;
  auto scanned = mv::io::list_subfolders(dir);
  if (!scanned) return;
  std::vector<mv::io::subdir_entry> listed = std::move(scanned).value();
  std::lock_guard lock(session->folder_mutex);
  if (session->folder_epoch != epoch) return;
  std::vector<mv_session::folder_card> next;
  next.reserve(listed.size());
  for (auto& e : listed) {
    mv_session::folder_card card;
    card.name = std::move(e.name_utf8);
    card.path = std::move(e.path_utf8);
    for (const auto& old : session->folder_subdirs) {
      if (old.path == card.path) {
        card.media_count = old.media_count;
        card.subdir_count = old.subdir_count;
        card.requested = old.requested;
        card.loaded = old.loaded;
        card.has_other_files = old.has_other_files;
        card.cover_thumbs = old.cover_thumbs;
        break;
      }
    }
    next.push_back(std::move(card));
  }
  session->folder_subdirs = std::move(next);
}

// JPEG-512 for a path that may not be in the current listing (a tile cover
// borrowed from a descendant). Same cache as filmstrip thumbs.
mv::result<std::string> cached_thumb_path(mv_session* session, const std::string& path,
                                          std::int64_t mtime_unix, std::uint64_t size,
                                          const mv::job_context& ctx, std::uint32_t folder_gen) {
  if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
    return mv::err(status::cancelled);
  }
  if (!session->thumbs.is_open()) {
    if (auto dir = mv::io::thumb_cache_dir()) (void)session->thumbs.open(dir.value());
  }
  const mv::image::thumb_key key{path, mtime_unix, size};
  if (auto hit = session->thumbs.lookup(key); hit && !hit.value().empty()) return hit.value();
  std::vector<std::uint8_t> jpeg_bytes;
  if (mv::remote::is_key(path)) {
    // Issue #835: a remote folder's cover: its tile as a cell's (made here already, or the
    // server's small JPEG).
    auto tile = mv::abi::remote_source::tile(path, &ctx);
    if (!tile) return mv::err(tile.error());
    jpeg_bytes = std::move(tile).value();
  } else if (video_path(path)) {
    auto poster = mv::player::poster_frame(path.c_str(), mv::image::kThumbLongEdge, &ctx);
    if (!poster) return mv::err(poster.error());
    if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
      return mv::err(status::cancelled);
    }
    auto encoded = mv::image::encode_thumb_rgba(poster.value().rgba, poster.value().width,
                                                poster.value().height);
    if (!encoded) return mv::err(encoded.error());
    jpeg_bytes = std::move(encoded).value();
  } else {
    auto bytes = mv::io::read_all(path);
    if (!bytes) return mv::err(bytes.error());
    if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
      return mv::err(status::cancelled);
    }
    auto jpeg = mv::image::make_thumb_jpeg(bytes.value(), &ctx);
    if (!jpeg) return mv::err(jpeg.error());
    jpeg_bytes = std::move(jpeg).value();
  }
  return session->thumbs.store(key, jpeg_bytes);
}

void submit_folder_summary(mv_session* session, uint32_t index) {
  std::string path;
  std::uint32_t folder_gen = 0;
  {
    std::lock_guard lock(session->folder_mutex);
    if (index >= session->folder_subdirs.size()) return;
    auto& card = session->folder_subdirs[index];
    if (card.requested || card.loaded) return;
    card.requested = true;
    path = card.path;
    folder_gen = session->folder_generation.load(std::memory_order_relaxed);
  }
  const auto correlation = mv::abi::current_correlation_id();
  (void)session->jobs.submit_at(
      mv::background_generation,
      [session, path, folder_gen, correlation, index](const mv::job_context& ctx) -> status {
        const auto stale = [&] {
          return session->folder_generation.load(std::memory_order_relaxed) != folder_gen;
        };
        if (stale()) {
          std::lock_guard lock(session->folder_mutex);
          for (auto& card : session->folder_subdirs) {
            if (card.path == path) card.requested = false;
          }
          return status::cancelled;
        }
        // Issue #835: another computer's folder, from the listing kept here and the tiles made
        // already; a server that makes small JPEGs lists a folder never listed here once.
        const auto remote_summary = [&]() -> mv::result<mv::io::folder_summary> {
          mv::remote::library* lib = mv::abi::remote_source::library();
          if (!lib) return mv::err(status::not_found);
          auto got = lib->cover(path, /*live=*/true);
          if (!got) return mv::err(got.error());
          if (!got->listed) return mv::err(status::not_found);
          mv::io::folder_summary out;
          out.media_count = got->media;
          out.subdir_count = got->folders;
          for (const auto& f : got->covers) {
            mv::io::dir_entry e;
            e.path_utf8 = f.key;
            e.name_utf8 = f.name;
            e.size = f.size;
            e.mtime_unix = f.mtime;
            out.covers.push_back(std::move(e));
          }
          out.has_cover = !out.covers.empty();
          if (out.has_cover) out.cover = out.covers.front();
          return out;
        };
        auto summary = mv::remote::is_key(path) ? remote_summary() : mv::io::summarize_dir(path);
        if (!summary) {
          std::lock_guard lock(session->folder_mutex);
          for (auto& card : session->folder_subdirs) {
            if (card.path == path) card.requested = false;
          }
          return summary.error();
        }
        const auto value = std::move(summary).value();
        // The big photo publishes as soon as it exists (the tile's first pixel
        // is never behind the small ones); the rest follow, one completion more.
        const auto publish = [&](std::vector<std::string> thumbs) {
          std::lock_guard lock(session->folder_mutex);
          for (auto& card : session->folder_subdirs) {
            if (card.path != path) continue;
            card.media_count = value.media_count;
            card.subdir_count = value.subdir_count;
            card.photos_inside = value.photos_inside;
            card.search_incomplete = value.search_incomplete;
            card.has_other_files = value.has_other_files;
            card.loaded = true;
            card.cover_thumbs = std::move(thumbs);
            break;
          }
        };
        std::vector<std::string> thumbs;
        for (std::size_t i = 0; i < value.covers.size(); ++i) {
          const auto& cover = value.covers[i];
          // #833: a picture in the sensitive set is never a folder's cover,
          // shown this run or not.
          if (mv::addon::in_sensitive_set(cover.path_utf8)) continue;
          auto thumb = cached_thumb_path(session, cover.path_utf8, cover.mtime_unix, cover.size, ctx,
                                         folder_gen);
          if (!thumb && thumb.error() == status::cancelled) break;
          if (thumb) thumbs.push_back(std::move(thumb).value());
          if (i == 0 && thumbs.size() == 1 && value.covers.size() > 1) {
            publish(thumbs);
            mv_completion early{};
            early.kind = MV_COMPLETION_FOLDER_SUMMARY;
            early.status = static_cast<uint32_t>(status::ok);
            early.correlation_id = correlation;
            early.generation = folder_gen;
            early.payload = static_cast<int64_t>(index);
            session->push_completion(early);
          }
        }
        publish(std::move(thumbs));
        return status::ok;
      },
      [session, correlation, index, folder_gen](mv::job_id id, mv::generation, status result) {
        mv_completion c{};
        c.kind = MV_COMPLETION_FOLDER_SUMMARY;
        c.status = static_cast<uint32_t>(result);
        c.job_id = id;
        c.correlation_id = correlation;
        c.generation = folder_gen;
        c.payload = static_cast<int64_t>(index);
        session->push_completion(c);
      });
}

// Orders `listed` by the session's sort. Sorts the primaries with the shared
// comparator and carries each pair along by path. Date taken consults the stamps
// already read; a file without one sorts by its mtime (io/sort_order.h).
void sort_listed(mv_session* session, std::vector<mv::io::listed_item>& listed) {
  const mv::io::sort_order order = mv::io::unpack_sort(session->sort_packed.load());
  std::vector<mv::io::dir_entry> primaries;
  primaries.reserve(listed.size());
  for (const auto& l : listed) primaries.push_back(l.primary);
  const mv::meta::tag_index* tags = session->tags.get();
  mv::io::sort_entries(primaries, order, [tags](const mv::io::dir_entry& e) { return tags->date_key(e); });
  std::unordered_map<std::string, std::size_t> at;
  at.reserve(listed.size());
  for (std::size_t i = 0; i < listed.size(); ++i) at.emplace(listed[i].primary.path_utf8, i);
  std::vector<mv::io::listed_item> sorted;
  sorted.reserve(listed.size());
  for (const auto& e : primaries) sorted.push_back(std::move(listed[at[e.path_utf8]]));
  listed = std::move(sorted);
}

// #291: the folder's tag pass (meta/tag_index.h) reads every file's tags and
// date taken once, in background chunks behind every view job, waiting while
// the viewer is busy. Started when the selected stop's first image is opened,
// or at once when the listing is sorted by date taken (as the date scan always
// was), or by the first tag search. When it ends with date-taken order, the
// listing is re-applied once; a second call with nothing missing reads nothing.
void start_tag_pass(mv_session* session) {
  session->tag_pass_due.store(false, std::memory_order_relaxed);
  std::vector<mv::io::dir_entry> files;
  std::string dir;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_is_list) return;
    dir = session->folder_dir;
    files.reserve(session->folder_listing.size());
    for (const auto& l : session->folder_listing) files.push_back(l.primary);
  }
  if (dir.empty() || files.empty()) return;
  session->tags->scan(
      dir, std::move(files), session->jobs,
      [session, dir] {
        session->tag_generation.fetch_add(1, std::memory_order_relaxed);
        if (session->tags->progress().reading) return;
        std::vector<mv::io::listed_item> again;
        std::uint64_t epoch = 0;
        {
          std::lock_guard lock(session->folder_mutex);
          if (session->folder_dir != dir) return;  // the user moved on
          again = session->folder_listing;
          epoch = session->folder_epoch;
        }
        if (mv::io::unpack_sort(session->sort_packed.load()).key == mv::io::sort_key::date_taken) {
          apply_folder_list(session, std::move(again), true, epoch);
        }
      },
      [] { return mv::abi::present_busy(); });
}

// 0.34 (#612): Settings -> Storage's size cap for the thumbnail cache, in
// bytes; 0 (the default) is no cap: a cap too small brings back cold
// thumbnails. Process-wide; the next sweep applies it.
std::atomic<std::uint64_t> g_thumb_cache_cap{0};

// #612: the thumbnail cache's sweep (image/thumb.h thumb_store::sweep), on a
// worker behind the view, paced like the tag pass. The store is opened there
// if no thumbnail has opened it yet (opening is I/O).
void start_thumb_sweep(mv_session* session) {
  (void)session->jobs.submit_at(mv::background_generation, [session](const mv::job_context&) -> status {
    if (session->closing.load(std::memory_order_acquire)) return status::cancelled;
    if (!session->thumbs.is_open()) {
      auto dir = mv::io::thumb_cache_dir();
      if (!dir) return dir.error();
      if (auto opened = session->thumbs.open(dir.value()); !opened) return opened.error();
    }
    (void)session->thumbs.submit_sweep(
        session->jobs, g_thumb_cache_cap.load(std::memory_order_relaxed),
        [] { return mv::abi::present_busy(); },
        [](mv::result<mv::image::thumb_sweep_stats> r) {
          if (!r) return;
          const mv::image::thumb_sweep_stats& s = r.value();
          // Counts only: never a path or a name (rule 6).
          ::mv::log::write(::mv::log::level::info,
                           "thumb sweep: %llu rows and %llu files (%llu bytes) removed; %llu files "
                           "(%llu bytes) kept",
                           static_cast<unsigned long long>(s.rows_removed),
                           static_cast<unsigned long long>(s.files_removed),
                           static_cast<unsigned long long>(s.bytes_removed),
                           static_cast<unsigned long long>(s.files_kept),
                           static_cast<unsigned long long>(s.bytes_kept));
        });
    return status::ok;
  });
}

// Issue #207: the rating and label of `e` when its stamp is current, else null.
// folder_mutex held.
const mv::io::cull_marks* cull_stamp_of_locked(const mv_session* session,
                                               const mv::io::dir_entry& e) {
  const auto it = session->cull_stamps.find(e.path_utf8);
  if (it == session->cull_stamps.end() || it->second.mtime_unix != e.mtime_unix ||
      it->second.size != e.size) {
    return nullptr;
  }
  return &it->second.marks;
}

// The stops of the current listing with no current cull stamp. folder_mutex held.
std::vector<mv::io::dir_entry> missing_cull_stamps_locked(const mv_session* session) {
  std::vector<mv::io::dir_entry> missing;
  for (const auto& l : session->folder_listing) {
    if (cull_stamp_of_locked(session, l.primary) == nullptr) missing.push_back(l.primary);
  }
  return missing;
}

// Reads the rating and label of each of `missing` (a worker: a bounded head
// read plus the sidecar each). False when the user moved to another folder
// meanwhile. A file the host rewrote while it was read is left unread.
bool read_cull_stamps(mv_session* session, const std::string& dir,
                      const std::vector<mv::io::dir_entry>& missing) {
  for (const auto& e : missing) {
    std::uint64_t started = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      if (session->folder_dir != dir) return false;
      started = session->cull_epoch;
    }
    const mv::io::cull_marks marks = mv::meta::read_cull_marks(e.path_utf8);
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_dir != dir) return false;
    const auto forgot = session->cull_forgotten.find(e.path_utf8);
    if (forgot != session->cull_forgotten.end() && forgot->second > started) continue;
    session->cull_stamps[e.path_utf8] = {e.mtime_unix, e.size, marks};
  }
  return true;
}

// A cull filter on a listing with stamps still missing: one background job
// reads them, then re-applies the listing (the stop on screen stays). One at
// a time; a relist while it runs leaves the rest to the relist it makes, so
// this cannot loop: that relist finds nothing missing.
void resolve_cull_stamps(mv_session* session) {
  std::vector<mv::io::dir_entry> missing;
  std::string dir;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->cull_resolving) return;
    missing = missing_cull_stamps_locked(session);
    if (missing.empty()) return;
    dir = session->folder_dir;
    session->cull_resolving = true;
  }
  const mv::job_id id = session->jobs.submit_at(
      mv::background_generation,
      [session, dir, missing = std::move(missing)](const mv::job_context&) -> status {
        const bool same = read_cull_stamps(session, dir, missing);
        std::vector<mv::io::listed_item> again;
        std::uint64_t epoch = 0;
        {
          std::lock_guard lock(session->folder_mutex);
          session->cull_resolving = false;
          if (!same || session->folder_dir != dir) return status::ok;
          again = session->folder_listing;
          epoch = session->folder_epoch;
        }
        if (!again.empty() && mv::io::needs_cull_marks(session->kind_filter.load())) {
          apply_folder_list(session, std::move(again), true, epoch);
        }
        return status::ok;
      });
  if (id == mv::invalid_job) {
    std::lock_guard lock(session->folder_mutex);
    session->cull_resolving = false;
  }
}

// `listed` is already paired (docs/design/16 speed rule 4: pairing happens at scan,
// never per next), so every folder_items entry is one arrow-key stop. It arrives
// in scan order; this puts it in the session's sort order.
// `epoch`: the folder_epoch the pass began in. A pass that ends after the folder was closed or
// replaced changes nothing and says nothing.
void apply_folder_list(mv_session* session, std::vector<mv::io::listed_item> listed,
                       bool changed, std::uint64_t epoch) {
  bool is_list = false;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_epoch != epoch) return;
    session->folder_listing = listed;
    is_list = session->folder_is_list;
  }
  const std::uint32_t hide = session->hidden_kinds.load();
  const std::uint32_t filter = session->kind_filter.load();
  if (hide != 0 || filter != 0) {
    // Settings left a kind out, or View > Show narrowed the listing
    // (io::keeps_stop, the rule the Mac host applies too). The file the
    // folder was opened on and the stop on screen stay: an explicit open
    // still shows, and a relist never pulls the current item out from under
    // the user. The relist a new filter makes is the exception: it moves on.
    std::string keep_want;
    std::string keep_current;
    bool filter_changed = false;
    std::unordered_set<std::string> kept;
    {
      std::lock_guard lock(session->folder_mutex);
      keep_want = session->folder_select_path;
      if (session->folder_selected < session->folder_items.size()) {
        keep_current = session->folder_items[session->folder_selected].path;
      }
      filter_changed = std::exchange(session->kind_filter_changed, false);
      if ((filter & mv::io::kHideUnmarked) != 0) kept = session->kind_kept;
    }
    auto stays = [&](const std::string& p) {
      return (!keep_want.empty() && p == keep_want) || (!keep_current.empty() && p == keep_current);
    };
    // Issue #207: a cull filter looks up each stop's rating and label (one
    // lock, no file read). A stop not read yet counts as unrated and
    // unlabelled until resolve_cull_stamps' relist; mv_folder_set_kind_filter
    // reads them before the relist that moves the stop on screen.
    const bool cull = mv::io::needs_cull_marks(filter);
    std::vector<mv::io::cull_marks> marks;
    bool marks_missing = false;
    if (cull) {
      marks.resize(listed.size());
      std::lock_guard lock(session->folder_mutex);
      for (std::size_t i = 0; i < listed.size(); ++i) {
        if (const auto* m = cull_stamp_of_locked(session, listed[i].primary)) {
          marks[i] = *m;
        } else {
          marks_missing = true;
        }
      }
    }
    std::vector<mv::io::listed_item> all;
    if (filter != 0) all = listed;  // a filter that leaves nothing falls back to this
    std::size_t out = 0;
    for (std::size_t i = 0; i < listed.size(); ++i) {
      const mv::io::listed_item& e = listed[i];
      const std::string& p = e.primary.path_utf8;
      if (!mv::io::keeps_stop(e.primary.name_utf8, e.secondary.name_utf8, kept.contains(p),
                              stays(p), hide, filter, filter_changed,
                              cull ? marks[i] : mv::io::cull_marks{})) {
        continue;
      }
      if (out != i) listed[out] = std::move(listed[i]);
      ++out;
    }
    listed.resize(out);
    if (marks_missing) resolve_cull_stamps(session);
    if (filter != 0 && listed.empty()) {
      // Nothing of that kind here: the stop on screen stays, so the canvas
      // never goes blank under a menu choice.
      std::erase_if(all, [&](const mv::io::listed_item& e) { return !stays(e.primary.path_utf8); });
      listed = std::move(all);
    }
    if (filter_changed && !keep_want.empty()) {
      // The explicit open is spent once a filter has been chosen over it.
      const bool still = std::any_of(listed.begin(), listed.end(), [&](const mv::io::listed_item& e) {
        return e.primary.path_utf8 == keep_want || e.secondary.path_utf8 == keep_want;
      });
      if (!still) {
        std::lock_guard lock(session->folder_mutex);
        if (session->folder_select_path == keep_want) session->folder_select_path.clear();
      }
    }
  }
  if (!is_list) {
    refresh_subdirs(session, epoch);
    sort_listed(session, listed);
    if (mv::io::unpack_sort(session->sort_packed.load()).key == mv::io::sort_key::date_taken) {
      start_tag_pass(session);
    } else {
      session->tag_pass_due.store(true, std::memory_order_relaxed);
    }
  }
  std::string want;
  std::string previous_path;
  std::string previous_secondary;
  uint32_t previous_index = 0;
  {
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_epoch != epoch) return;  // closed while this pass sorted
    want = session->folder_select_path;
    previous_index = session->folder_selected;
    if (changed && previous_index < session->folder_items.size()) {
      previous_path = session->folder_items[previous_index].path;
      previous_secondary = session->folder_items[previous_index].secondary_path;
    }
    if (!session->renamed_from.empty()) {
      // F2 (0.21): once the listing shows the rename, the stop on screen is
      // the file it was, under its new name.
      bool from_listed = false;
      bool to_listed = false;
      for (const auto& e : listed) {
        from_listed |= e.primary.path_utf8 == session->renamed_from;
        to_listed |= e.primary.path_utf8 == session->renamed_to;
      }
      if (!from_listed && to_listed) {
        if (previous_path == session->renamed_from) {
          previous_path = session->renamed_to;
          previous_secondary.clear();
        }
        if (want == session->renamed_from) want = session->folder_select_path = session->renamed_to;
        session->renamed_from.clear();
        session->renamed_to.clear();
      }
    }
    session->folder_items.clear();
    session->folder_items.reserve(listed.size());
    for (auto& e : listed) {
      mv_session::folder_item it;
      it.primary_raw = mv::io::is_raw_name(e.primary.name_utf8);
      it.clip = mv::io::is_video_name(e.primary.name_utf8);
      it.name = std::move(e.primary.name_utf8);
      it.path = std::move(e.primary.path_utf8);
      it.size = e.primary.size;
      it.mtime_unix = e.primary.mtime_unix;
      it.secondary_path = std::move(e.secondary.path_utf8);
      it.pair = e.kind;
      if (session->folder_is_list) {
        if (auto m = session->folder_list_moments.find(it.path); m != session->folder_list_moments.end()) {
          it.moment_ms = m->second;
        }
      }
      session->folder_items.push_back(std::move(it));
    }
    // A watcher refresh keeps the stop the user is on (or lets the next one
    // slide in if it was removed); only a fresh open goes to `want`. Either
    // half of a pair names its stop, so opening the .NEF selects JPEG+NEF.
    session->folder_selected = mv::abi::reselect_pair(
        session->folder_items,
        [](const mv_session::folder_item& it) -> const std::string& { return it.path; },
        [](const mv_session::folder_item& it) -> const std::string& { return it.secondary_path; },
        changed, previous_path, previous_secondary, previous_index, want);
  }
  mv_completion c{};
  c.kind = changed ? MV_COMPLETION_FOLDER_CHANGED : MV_COMPLETION_FOLDER_READY;
  c.status = MV_OK;
  c.payload = static_cast<int64_t>(listed.size());
  session->push_completion(c);

  uint32_t selected = 0;
  uint32_t n = 0;
  std::string selected_path;
  {
    std::lock_guard lock(session->folder_mutex);
    selected = session->folder_selected;
    n = static_cast<uint32_t>(session->folder_items.size());
    if (selected < n) selected_path = session->folder_items[selected].path;
  }
  // Another computer's files are not backfilled (issue #835): each tile is a fetch over the
  // network, so only the ones on screen are made, as mv_folder_thumbs_visible asks, and the
  // selected one for the viewer.
  std::vector<bool> remote_item;
  {
    std::lock_guard lock(session->folder_mutex);
    remote_item.reserve(session->folder_items.size());
    for (const auto& it : session->folder_items) remote_item.push_back(mv::remote::is_key(it.path));
  }
  submit_thumb_at(session, selected);
  for (uint32_t i = 0; i < n; ++i) {
    if (i != selected && !(i < remote_item.size() && remote_item[i])) submit_thumb_at(session, i);
  }
  bool shown_early = false;
  bool loading = false;
  const mv::generation gen = session->jobs.current_generation();
  if (!selected_path.empty()) {
    // A file appearing beside the current one is not a reason to decode it
    // again: re-publishing would refit the camera under the user. Nor is the
    // file the folder was opened on, if its early decode already finished.
    if (!(changed && selected_path == previous_path)) {
      // #833: a flagged item is never "already shown": its blurred copy opens.
      const bool flagged = mv::addon::is_sensitive(selected_path);
      shown_early = !changed && !flagged && full_decode_shown(session, selected_path);
      if (!shown_early) submit_selected_decode(session, selected, gen);
      loading = true;
    }
    submit_prefetch(session, selected, gen);
  }
  // The host reads FOLDER_SELECTED as "loading" until an IMAGE/VIDEO_OPENED.
  // A folder of only subfolders, or a watcher refresh that keeps the item on
  // screen, opens nothing, so saying it left the pulse running for good
  // (2026-11-14). The reload's item flags carry the selection either way.
  if (loading) push_folder_selected(session, selected);
  // After the selection, which the host reads as "loading": the early decode
  // reported its image before there was a listing to select it in.
  if (shown_early) push_image_opened(session, mv::abi::current_correlation_id(), gen, status::ok);
}

void on_folder_watch(void* user) {
  auto* session = static_cast<mv_session*>(user);
  (void)session->jobs.submit_at(mv::background_generation, [session](const mv::job_context&) -> status {
    std::string dir;
    std::uint64_t epoch = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      dir = session->folder_dir;
      epoch = session->folder_epoch;
    }
    if (dir.empty()) return status::ok;
    session->folder_generation.fetch_add(1, std::memory_order_relaxed);
    std::vector<mv::io::dir_entry> others;
    auto listed = mv::io::list_still_files(dir, &others);
    if (!listed) return listed.error();
    set_folder_files(session, epoch, std::move(others));
    apply_folder_list(session, mv::io::pair_listing(std::move(listed).value()), true, epoch);
    return status::ok;
  });
}

// 0.44 (docs/plans/desktop-client.md): a remote folder opens as a list (no
// watcher, no stat): its files from the server, named and stamped by it.
status open_remote_folder(mv_session* session, std::string key, uint64_t* out_job_id) {
  std::unique_lock watch(session->watcher_mutex);
  session->watcher.stop();
  const std::uint32_t folder_gen = session->folder_generation.fetch_add(1, std::memory_order_relaxed) + 1;
  (void)session->jobs.bump_generation();
  std::uint64_t epoch = 0;
  {
    std::lock_guard lock(session->folder_mutex);
    epoch = ++session->folder_epoch;
    session->folder_dir.clear();
    session->folder_is_list = true;
    session->folder_list_title.clear();
    session->folder_list_moments.clear();
    session->folder_select_path.clear();
    session->renamed_from.clear();
    session->renamed_to.clear();
    session->folder_listing.clear();
    session->folder_items.clear();
    session->folder_subdirs.clear();
    session->folder_files.clear();
    session->folder_selected = 0;
  }
  watch.unlock();
  if (!session->thumbs.is_open()) {
    if (auto cache = mv::io::thumb_cache_dir()) (void)session->thumbs.open(cache.value());
  }
  const auto correlation = mv::abi::current_correlation_id();
  const mv::job_id id = session->jobs.submit_at(
      mv::background_generation,
      [session, key, folder_gen, epoch](const mv::job_context&) -> status {
        auto listed = mv::abi::remote_source::list(key);
        if (!listed) return listed.error();
        // A listing can take a connect timeout: the user may have opened
        // another folder meanwhile, which this must not replace.
        {
          std::lock_guard lock(session->folder_mutex);
          if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) return status::cancelled;
          session->folder_list_title = listed->title;
          // docs/design/16 "Folder navigation": its folders are gallery tiles, as
          // a folder on this disk has (the Folders pane is not the only way in).
          std::vector<mv_session::folder_card> cards;
          cards.reserve(listed->folders.size());
          for (const auto& f : listed->folders) {
            mv_session::folder_card card;
            card.name = f.name;
            card.path = f.key;
            cards.push_back(std::move(card));
          }
          session->folder_subdirs = std::move(cards);
        }
        std::vector<mv::io::listed_item> items;
        items.reserve(listed->files.size());
        for (const auto& f : listed->files) {
          mv::io::listed_item item;
          item.primary.path_utf8 = f.key;
          item.primary.name_utf8 = f.name;
          item.primary.size = f.size;
          item.primary.mtime_unix = f.mtime;
          items.push_back(std::move(item));
        }
        apply_folder_list(session, std::move(items), false, epoch);
        return status::ok;
      },
      [session, correlation](mv::job_id id, mv::generation gen, status result) {
        if (result == status::ok) return;
        mv_completion c{};
        c.kind = MV_COMPLETION_FOLDER_READY;
        c.status = static_cast<uint32_t>(result);
        c.job_id = id;
        c.correlation_id = correlation;
        c.generation = gen;
        session->push_completion(c);
      });
  if (id == mv::invalid_job) return status::internal;
  if (out_job_id) *out_job_id = id;
  return status::ok;
}

}  // namespace

extern "C" {

uint32_t MV_CALL mv_abi_version(void) {
  return (static_cast<uint32_t>(MV_ABI_VERSION_MAJOR) << 16) |
         static_cast<uint32_t>(MV_ABI_VERSION_MINOR);
}

const char* MV_CALL mv_status_name(mv_status s) {
  return mv::status_name(static_cast<mv::status>(s));
}

const char* MV_CALL mv_last_error_message(void) { return mv::abi::last_error_message(); }

uint64_t MV_CALL mv_last_error_correlation_id(void) {
  return mv::abi::last_error_correlation_id();
}

mv_status MV_CALL mv_session_create(const mv_session_config* config, mv_session_t* out_session) {
  return static_cast<mv_status>(guard("mv_session_create", [&]() -> status {
    MV_REQUIRE(out_session != nullptr, "out_session must not be null");
    *out_session = nullptr;

    const uint32_t workers = config ? config->worker_count : 0;
    const bool etw = config ? config->enable_etw != 0 : true;

    if (etw) mv::trace::provider_register();

    auto session = std::make_unique<mv_session>();
    // 0.44: the remote folders' library loads off this thread (servers.json, DPAPI).
    mv::abi::remote_source::start();
    // #291: the first image opened starts the folder's tag pass, on a worker
    // (push_completion may run under another lock; the pass takes folder_mutex).
    {
      mv_session* raw = session.get();
      session->image_shown_hook = [raw] {
        if (raw->thumb_sweep_due.exchange(false, std::memory_order_relaxed)) start_thumb_sweep(raw);
        if (!raw->tag_pass_due.exchange(false, std::memory_order_relaxed)) return;
        (void)raw->jobs.submit_at(mv::background_generation, [raw](const mv::job_context&) -> status {
          start_tag_pass(raw);
          return status::ok;
        });
      };
    }

    session->completion_event = ::CreateEventW(nullptr, TRUE /*manual reset*/,
                                               FALSE /*non-signalled*/, nullptr);
    if (!session->completion_event) return status::internal;
    session->image_ready_event = ::CreateEventW(nullptr, FALSE /*auto-reset*/,
                                                FALSE /*non-signalled*/, nullptr);
    if (!session->image_ready_event) {
      ::CloseHandle(session->completion_event);
      return status::internal;
    }

    session->completions.reserve(256);
    mv_session* raw_session = session.get();
    session->clip = std::make_unique<mv::abi::clip_session>(
        [raw_session](const mv_completion& c) { raw_session->push_completion(c); });

    const status started = session->jobs.start(workers);
    if (started != status::ok) {
      ::CloseHandle(session->image_ready_event);
      ::CloseHandle(session->completion_event);
      return started;
    }

    *out_session = session.release();
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_retain(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_session_retain", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->ref_count.fetch_add(1, std::memory_order_relaxed);
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_release(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_session_release", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    if (session->ref_count.fetch_sub(1, std::memory_order_acq_rel) != 1) return status::ok;

    // Clip jobs first: cancelling one removes its temporary, and its last
    // completion needs the event still open. Then the watcher (its callback
    // submits jobs), then the pool.
    session->clip.reset();
    session->watcher.stop();
    // Issue #166: a neighbour held at its upload gate gives up before the
    // pool joins it.
    session->closing.store(true, std::memory_order_release);
    wake_upload_gates(session);
    // #612: a sweep waiting out a busy viewer would hold a worker the join
    // waits for.
    session->thumbs.stop_sweep();
    session->jobs.shutdown();
    session->thumbs.close();
    delete session->ready.exchange(nullptr, std::memory_order_acq_rel);
    delete session->side_ready.exchange(nullptr, std::memory_order_acq_rel);
    {
      std::lock_guard survey_lock(session->survey_mutex);
      session->survey_ready.clear();
    }
    session->tile_service.reset();  // joins; reads jobs' generation until then
    if (session->completion_event) ::CloseHandle(session->completion_event);
    if (session->image_ready_event) ::CloseHandle(session->image_ready_event);
    delete session;
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_bump_generation(mv_session_t session, uint32_t* out_generation) {
  return static_cast<mv_status>(guard("mv_session_bump_generation", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    const uint32_t gen = session->jobs.bump_generation();
    if (out_generation) *out_generation = gen;
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_current_generation(mv_session_t session, uint32_t* out_generation) {
  return static_cast<mv_status>(guard("mv_session_current_generation", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_generation != nullptr, "out_generation must not be null");
    *out_generation = session->jobs.current_generation();
    return status::ok;
  }));
}

// These two return a handle and a count, not a status, but are guarded all the
// same (issue #236): a failure gets a correlation id and a last-error, and
// nothing escapes into P/Invoke.
void* MV_CALL mv_completion_wait_handle(mv_session_t session) {
  void* handle = nullptr;
  (void)guard("mv_completion_wait_handle", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    handle = session->completion_event;
    return status::ok;
  });
  return handle;
}

uint32_t MV_CALL mv_completion_drain(mv_session_t session, mv_completion* out, uint32_t capacity) {
  uint32_t count = 0;
  (void)guard("mv_completion_drain", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out != nullptr && capacity != 0, "out must hold at least one completion");

    std::lock_guard lock(session->completion_mutex);
    const auto available = static_cast<uint32_t>(session->completions.size());
    count = available < capacity ? available : capacity;
    if (count == 0) {
      ::ResetEvent(session->completion_event);
      return status::ok;
    }

    std::memcpy(out, session->completions.data(), count * sizeof(mv_completion));
    session->completions.erase(session->completions.begin(),
                               session->completions.begin() + static_cast<std::ptrdiff_t>(count));
    // Reset only when the queue is genuinely empty, so a partial drain leaves the
    // caller a reason to come back.
    if (session->completions.empty()) ::ResetEvent(session->completion_event);
    return status::ok;
  });
  return count;
}

mv_status MV_CALL mv_session_echo(mv_session_t session, const char* utf8_text,
                                  uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_session_echo", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_text != nullptr, "utf8_text must not be null");

    // The caller owns the string. Copy it before returning; never retain the
    // pointer past this call (docs/design/14, ownership table).
    std::string owned(utf8_text);
    const auto correlation = mv::abi::current_correlation_id();

    const auto payload = static_cast<std::int64_t>(owned.size());
    const mv::job_id id = session->jobs.submit(
        [text = std::move(owned)](const mv::job_context& ctx) -> status {
          if (ctx.cancelled()) return status::cancelled;
          // Real work goes here in later PRs. In PR 1 the point is the shape:
          // the answer is produced on a worker and delivered as a completion.
          return text.empty() ? status::invalid_arg : status::ok;
        },
        [session, correlation, payload](mv::job_id id, mv::generation gen, status result) {
          mv_completion c{};
          c.kind = MV_COMPLETION_ECHO;
          c.status = static_cast<uint32_t>(result);
          c.job_id = id;
          c.correlation_id = correlation;
          c.generation = gen;
          c.payload = payload;
          session->push_completion(c);
        });

    if (id == mv::invalid_job) return status::internal;
    if (out_job_id) *out_job_id = id;
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_job_stats(mv_session_t session, mv_job_stats* out_stats) {
  return static_cast<mv_status>(guard("mv_session_job_stats", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_stats != nullptr, "out_stats must not be null");
    out_stats->submitted = session->jobs.submitted();
    out_stats->completed = session->jobs.completed();
    out_stats->cancelled = session->jobs.cancelled();
    out_stats->queue_depth = session->jobs.queue_depth();
    out_stats->worker_count = session->jobs.worker_count();
    out_stats->generation = session->jobs.current_generation();
    return status::ok;
  }));
}

mv_status MV_CALL mv_image_open(mv_session_t session, const char* utf8_path, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_image_open", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_path != nullptr, "utf8_path must not be null");
    MV_REQUIRE(utf8_path[0] != '\0', "utf8_path must not be empty");

    std::string owned(utf8_path);
    const auto correlation = mv::abi::current_correlation_id();
    // Opening is submitted at the caller's current view generation. The host
    // bumps first when this is a new view intent (docs/design/14); doing it again here
    // made the managed OpenImage wrapper advance twice.
    const mv::generation gen = session->jobs.current_generation();

    const mv::job_id id = session->jobs.submit_at(
        gen,
        [session, path = std::move(owned), correlation](const mv::job_context& ctx) -> status {
          const mv::crash_context::correlation_scope crash_cid(correlation);  // docs/design/13
          if (ctx.cancelled()) return status::cancelled;

          if (video_path(path)) return open_video_worker(session, path, ctx);
          auto bytes = mv::io::read_all(path);
          if (!bytes) return bytes.error();
          if (ctx.cancelled()) return status::cancelled;

          // First pixel: JPEG DCT 1/4. Fit-to-window of the preview fills the
          // same rect as the full image; 100 % during load is briefly small.
          bool embedded_preview_ready = false;
          if (auto preview = mv::image::decode_first_pixel(bytes.value(), &ctx)) {
            if (ctx.cancelled()) return status::cancelled;
            std::unique_ptr<mv::image::gpu_image> gpu;
            if (auto dev = session->copy_device()) {
              auto uploaded = mv::image::upload(dev.Get(), preview.value(), ctx.gen(), &ctx);
              if (uploaded) {
                gpu = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
                gpu->quality = mv::image::gpu_quality::preview;
              } else if (uploaded.error() == status::cancelled) {
                return status::cancelled;
              }
            }
            if (gpu) {
              embedded_preview_ready = publish_view(session, ctx, key_for(path),
                  info_from(preview.value()), nullptr, std::move(gpu)) &&
                  embedded_preview(*preview);
            }
          } else if (preview.error() == status::cancelled) {
            return status::cancelled;
          }

          auto decoded = mv::image::decode_bytes(bytes.value(), &ctx,
                                                 mv::codec::raw_foreground_threads());
          if (!decoded) return decoded.error();
          if (ctx.cancelled()) return status::cancelled;

          auto cpu = std::make_shared<mv::image::display_image>(std::move(decoded).value());
          const mv_image_info info = info_from(*cpu);
          // CPU cache first so a device rebuild can re-upload if CreateTexture2D
          // is still in flight against the old device (docs/design/12).
          if (!publish_view(session, ctx, key_for(path), info, cpu, nullptr)) {
            return status::cancelled;
          }

          const bool large = !mv::image::needs_tiles(cpu->width, cpu->height) &&
              static_cast<std::uint64_t>(cpu->width) * cpu->height >= 2048ull * 2048ull;
          auto upload_and_publish = [&](std::uint32_t mip_limit) -> status {
            auto dev = session->copy_device();
            if (!dev) return status::ok;
            std::unique_ptr<mv::image::gpu_image> gpu;
            const status up = upload_still(session, dev.Get(), cpu, ctx, mip_limit, gpu);
            if (up != status::ok) return up;
            if (ctx.cancelled()) return status::cancelled;
            lru_put(session, path, *gpu, info);
            if (!publish_view(session, ctx, key_for(path), info, nullptr, std::move(gpu))) {
              return status::cancelled;
            }
            return status::ok;
          };

          if (large && !embedded_preview_ready) {
            const status first = upload_and_publish(1);
            if (first != status::ok) return first;
            if (ctx.cancelled()) return status::cancelled;
          }
          return upload_and_publish(0);
        },
        [session, correlation](mv::job_id id, mv::generation gen, status result) {
          note_open_failure(session, gen, result);
          int64_t payload = 0;
          if (result == status::ok) {
            std::lock_guard lock(session->image_mutex);
            payload = (static_cast<int64_t>(session->info.width) << 32) |
                      static_cast<int64_t>(session->info.height);
          }
          mv_completion c{};
          c.kind = MV_COMPLETION_IMAGE_OPENED;
          c.status = static_cast<uint32_t>(result);
          c.job_id = id;
          c.correlation_id = correlation;
          c.generation = gen;
          c.payload = payload;
          session->push_completion(c);
        });

    if (id == mv::invalid_job) return status::internal;
    if (out_job_id) *out_job_id = id;
    return status::ok;
  }));
}

mv_status MV_CALL mv_session_image_info(mv_session_t session, mv_image_info* out_info) {
  return static_cast<mv_status>(guard("mv_session_image_info", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_info != nullptr, "out_info must not be null");
    std::lock_guard lock(session->image_mutex);
    *out_info = session->info;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_open(mv_session_t session, const char* utf8_dir,
                                 const char* utf8_select_path, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_folder_open", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_dir != nullptr && utf8_dir[0] != '\0', "utf8_dir must not be empty");

    std::string dir(utf8_dir);
    std::string select = utf8_select_path ? std::string(utf8_select_path) : std::string{};
    if (mv::remote::is_key(dir)) return open_remote_folder(session, std::move(dir), out_job_id);
    std::unique_lock watch(session->watcher_mutex);
    session->watcher.stop();
    session->folder_generation.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t epoch = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      epoch = ++session->folder_epoch;
      session->folder_dir = dir;
      session->folder_is_list = false;
      session->folder_list_title.clear();
      session->folder_list_moments.clear();
      session->folder_select_path = select;
      session->renamed_from.clear();  // 0.21: a rename follows within one folder
      session->renamed_to.clear();
      session->folder_listing.clear();
      session->folder_items.clear();
      session->folder_subdirs.clear();
      session->folder_files.clear();
      session->folder_selected = 0;
    }
    watch.unlock();
    if (!session->thumbs.is_open()) {
      if (auto cache = mv::io::thumb_cache_dir()) (void)session->thumbs.open(cache.value());
    }

    const auto correlation = mv::abi::current_correlation_id();
    const mv::job_id id = session->jobs.submit_at(
        mv::background_generation,
        [session, dir, epoch](const mv::job_context&) -> status {
          // Arm the watcher before listing: FOLDER_READY is pushed from inside
          // apply_folder_list, and a file that landed between that completion
          // and a later start() was never seen. A change during the scan now
          // costs one extra refresh instead. Not once the folder was closed or
          // replaced: that left a watcher running on a folder nobody showed.
          {
            std::lock_guard watching(session->watcher_mutex);
            if (folder_epoch_now(session) != epoch) return status::ok;
            (void)session->watcher.start(dir, &on_folder_watch, session);
          }
          std::vector<mv::io::dir_entry> others;
          auto listed = mv::io::list_still_files(dir, &others);
          if (!listed) return listed.error();
          set_folder_files(session, epoch, std::move(others));
          apply_folder_list(session, mv::io::pair_listing(std::move(listed).value()), false, epoch);
          return status::ok;
        },
        [session, correlation](mv::job_id id, mv::generation gen, status result) {
          if (result == status::ok) return;
          mv_completion c{};
          c.kind = MV_COMPLETION_FOLDER_READY;
          c.status = static_cast<uint32_t>(result);
          c.job_id = id;
          c.correlation_id = correlation;
          c.generation = gen;
          session->push_completion(c);
        });
    if (id == mv::invalid_job) return status::internal;
    // The file the folder was opened on starts decoding now, beside the scan,
    // not once a listing of a few thousand files has been read and sorted.
    // Until the listing lands, path_is_selected() treats it as the selection;
    // when it lands, apply_folder_list finds the decode running (claim_decode)
    // or already on screen. A clip is left to the listing: this job only
    // probes, so a clip never opens before there is a folder to play it in.
    if (!select.empty()) {
      const mv::generation gen = session->jobs.current_generation();
      (void)session->jobs.submit_at(
          gen, [session, select, gen](const mv::job_context& ctx) -> status {
            if (ctx.cancelled() || !path_is_selected(session, select)) return status::ok;
            // #833: a flagged file is never decoded as itself before the
            // listing lands; the listing opens its blurred copy.
            if (mv::addon::is_sensitive(select)) return status::ok;
            auto head = mv::io::read_prefix(select, mv::player::probe_bytes);
            if (!head) return status::ok;  // not a readable file: the listing decides
            if (mv::player::is_video(mv::player::probe(head.value()))) return status::ok;
            submit_decode_to_lru(session, select, gen);
            return status::ok;
          });
    }
    if (out_job_id) *out_job_id = id;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_open_list(mv_session_t session, const char* title_utf8,
                                      const char* const* paths_utf8, const int64_t* moments_ms,
                                      uint32_t count, uint32_t select_index, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_folder_open_list", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(paths_utf8 != nullptr || count == 0, "paths must not be null");
    std::vector<std::string> paths;
    paths.reserve(count);
    std::unordered_map<std::string, std::int64_t> moments;
    for (uint32_t i = 0; i < count; ++i) {
      MV_REQUIRE(paths_utf8[i] != nullptr && paths_utf8[i][0] != '\0', "a path is empty");
      paths.emplace_back(paths_utf8[i]);
      moments.emplace(paths.back(), moments_ms ? moments_ms[i] : -1);
    }
    std::string select = select_index < count ? paths[select_index] : std::string{};
    std::unique_lock watch(session->watcher_mutex);
    session->watcher.stop();
    session->folder_generation.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t epoch = 0;
    // A result list is navigation: the clip on screen when the search ran is
    // retired at the next tick. Without the bump video_session kept it as
    // current (same generation), so a clip opened from the results stayed
    // pending behind it until an arrow key bumped the generation.
    (void)session->jobs.bump_generation();
    {
      std::lock_guard lock(session->folder_mutex);
      epoch = ++session->folder_epoch;
      session->folder_dir.clear();
      session->folder_is_list = true;
      session->folder_list_title = title_utf8 ? title_utf8 : "";
      session->folder_list_moments = std::move(moments);
      session->folder_select_path = select;
      session->renamed_from.clear();  // 0.21: a rename follows within one folder
      session->renamed_to.clear();
      session->folder_listing.clear();
      session->folder_items.clear();
      session->folder_subdirs.clear();
      session->folder_files.clear();
      session->folder_selected = 0;
    }
    watch.unlock();
    if (!session->thumbs.is_open()) {
      if (auto cache = mv::io::thumb_cache_dir()) (void)session->thumbs.open(cache.value());
    }
    const auto correlation = mv::abi::current_correlation_id();
    const mv::job_id id = session->jobs.submit_at(
        mv::background_generation,
        [session, epoch, paths = std::move(paths)](const mv::job_context&) -> status {
          // One stat per result (size and mtime key the thumbnail cache); a
          // file deleted since it was indexed simply drops out.
          std::vector<mv::io::listed_item> listed;
          listed.reserve(paths.size());
          for (const std::string& p : paths) {
            auto st = mv::io::stat_path(p);
            if (!st || st->is_directory) continue;
            mv::io::listed_item item;
            item.primary.path_utf8 = p;
            item.primary.name_utf8 = std::string(mv::io::file_name_of(p));
            item.primary.size = st->size;
            item.primary.mtime_unix = st->mtime_unix;
            listed.push_back(std::move(item));
          }
          apply_folder_list(session, std::move(listed), false, epoch);
          return status::ok;
        },
        [session, correlation](mv::job_id id, mv::generation gen, status result) {
          if (result == status::ok) return;
          mv_completion c{};
          c.kind = MV_COMPLETION_FOLDER_READY;
          c.status = static_cast<uint32_t>(result);
          c.job_id = id;
          c.correlation_id = correlation;
          c.generation = gen;
          session->push_completion(c);
        });
    if (id == mv::invalid_job) return status::internal;
    if (out_job_id) *out_job_id = id;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_list_title(mv_session_t session, char* utf8, uint32_t cap,
                                       uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_list_title", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    return copy_utf8(session->folder_is_list ? session->folder_list_title : std::string{}, utf8,
                     cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_item_moment(mv_session_t session, uint32_t index, int64_t* out_ms) {
  return static_cast<mv_status>(guard("mv_folder_item_moment", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_ms != nullptr, "out_ms must not be null");
    std::lock_guard lock(session->folder_mutex);
    if (index >= session->folder_items.size()) return status::invalid_arg;
    *out_ms = session->folder_items[index].moment_ms;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_entries(mv_session_t session, mv_folder_entry* entries,
                                    uint32_t entry_cap, char* strings, uint32_t string_cap,
                                    uint32_t* out_count, uint32_t* out_string_bytes) {
  return static_cast<mv_status>(guard("mv_folder_entries", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_count != nullptr, "out_count must not be null");
    MV_REQUIRE(out_string_bytes != nullptr, "out_string_bytes must not be null");
    std::lock_guard lock(session->folder_mutex);
    const auto& items = session->folder_items;
    std::uint64_t bytes = 0;
    for (const auto& it : items) {
      bytes += it.name.size() + it.path.size() + std::max(it.thumb_path.size(), it.blur_path.size()) +
               it.secondary_path.size() + 4;
    }
    MV_REQUIRE(bytes <= UINT32_MAX && items.size() <= UINT32_MAX, "listing too large");
    *out_count = static_cast<uint32_t>(items.size());
    *out_string_bytes = static_cast<uint32_t>(bytes);
    if (items.size() > entry_cap || bytes > string_cap) return status::invalid_arg;
    if (!items.empty() && (entries == nullptr || strings == nullptr)) return status::invalid_arg;
    uint32_t at = 0;
    const auto put = [&](const std::string& s) {
      const uint32_t offset = at;
      std::memcpy(strings + at, s.c_str(), s.size() + 1);
      at += static_cast<uint32_t>(s.size() + 1);
      return offset;
    };
    for (std::size_t i = 0; i < items.size(); ++i) {
      const auto& it = items[i];
      mv_folder_entry e{};
      e.item.index = static_cast<uint32_t>(i);
      const uint32_t bits = sensitive_bits(it.path);
      e.item.flags = (i == session->folder_selected ? 1u : 0u) | (it.primary_raw ? 2u : 0u) |
                     (it.clip ? 4u : 0u) | bits;
      e.item.size_bytes = it.size;
      e.item.mtime_unix = it.mtime_unix;
      e.item.pair_kind = static_cast<uint32_t>(it.pair);
      e.moment_ms = it.moment_ms;
      e.name_offset = put(it.name);
      e.path_offset = put(it.path);
      e.thumb_offset = put(shown_thumb(it, bits));
      e.pair_offset = put(it.secondary_path);
      entries[i] = e;
    }
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_set_sort(mv_session_t session, int32_t packed) {
  return static_cast<mv_status>(guard("mv_folder_set_sort", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    // Normalise so a stray bit cannot be stored: unknown key -> name.
    const auto order = mv::io::unpack_sort(packed);
    const std::int32_t next = mv::io::pack_sort(order);
    if (session->sort_packed.exchange(next) == next) return status::ok;
    bool have = false;
    {
      std::lock_guard lock(session->folder_mutex);
      have = !session->folder_listing.empty();
    }
    if (!have) return status::ok;  // applies to the next open
    const mv::job_id id = session->jobs.submit_at(
        mv::background_generation, [session](const mv::job_context&) -> status {
          std::vector<mv::io::listed_item> again;
          std::uint64_t epoch = 0;
          {
            std::lock_guard lock(session->folder_mutex);
            again = session->folder_listing;
            epoch = session->folder_epoch;
          }
          if (again.empty()) return status::ok;
          apply_folder_list(session, std::move(again), true, epoch);
          return status::ok;
        });
    return id == mv::invalid_job ? status::internal : status::ok;
  }));
}

mv_status MV_CALL mv_folder_set_hidden_kinds(mv_session_t session, uint32_t mask) {
  return static_cast<mv_status>(guard("mv_folder_set_hidden_kinds", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    static_assert(MV_FOLDER_HIDE_AUDIO == mv::io::kHideAudio);
    static_assert(MV_FOLDER_HIDE_DOCUMENTS == mv::io::kHideDocuments);
    const std::uint32_t next = mask & (mv::io::kHideAudio | mv::io::kHideDocuments);
    if (session->hidden_kinds.exchange(next) == next) return status::ok;
    bool have = false;
    {
      std::lock_guard lock(session->folder_mutex);
      have = !session->folder_listing.empty();
    }
    if (!have) return status::ok;  // applies to the next open
    const mv::job_id id = session->jobs.submit_at(
        mv::background_generation, [session](const mv::job_context&) -> status {
          std::vector<mv::io::listed_item> again;
          std::uint64_t epoch = 0;
          {
            std::lock_guard lock(session->folder_mutex);
            again = session->folder_listing;
            epoch = session->folder_epoch;
          }
          if (again.empty()) return status::ok;
          apply_folder_list(session, std::move(again), true, epoch);
          return status::ok;
        });
    return id == mv::invalid_job ? status::internal : status::ok;
  }));
}

mv_status MV_CALL mv_folder_set_kind_filter(mv_session_t session, uint32_t mask,
                                            const char* const* kept, uint32_t kept_count) {
  return static_cast<mv_status>(guard("mv_folder_set_kind_filter", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(kept != nullptr || kept_count == 0, "kept must not be null when kept_count > 0");
    static_assert(MV_FOLDER_HIDE_STILLS == mv::io::kHideStills);
    static_assert(MV_FOLDER_HIDE_CLIPS == mv::io::kHideClips);
    static_assert(MV_FOLDER_HIDE_RAW == mv::io::kHideRaw);
    static_assert(MV_FOLDER_HIDE_UNMARKED == mv::io::kHideUnmarked);
    static_assert(MV_FOLDER_HIDE_REJECTED == mv::io::kHideRejected);
    static_assert(MV_FOLDER_HIDE_UNPICKED == mv::io::kHideUnpicked);
    static_assert(MV_FOLDER_LABEL_SHIFT == mv::io::kHideLabelShift);
    static_assert(MV_FOLDER_HIDE_OTHER_LABELS == mv::io::kHideOtherLabels);
    const std::uint32_t next = mask & mv::io::kHideKnown;
    // Issue #207: a cull filter (rating, label) is chosen again to re-apply it,
    // and it takes effect once the job below has read the ratings and labels
    // still missing, so the relist that moves off the stop on screen sees them
    // all: until then the listing stays as it was.
    const bool cull = mv::io::needs_cull_marks(next);
    std::unordered_set<std::string> paths;
    if ((next & mv::io::kHideUnmarked) != 0) {
      paths.reserve(kept_count);
      for (uint32_t i = 0; i < kept_count; ++i) {
        if (kept[i] != nullptr && kept[i][0] != '\0') paths.emplace(kept[i]);
      }
    }
    bool have = false;
    std::string dir;
    {
      std::lock_guard lock(session->folder_mutex);
      if (!cull && session->kind_filter.load() == next && session->kind_kept == paths) return status::ok;
      have = !session->folder_listing.empty();
      dir = session->folder_dir;
      if (!cull || !have) {
        session->kind_kept = std::move(paths);
        session->kind_filter.store(next);
        session->kind_filter_changed = have;
      }
    }
    if (!have) return status::ok;  // applies to the next open
    const mv::job_id id = session->jobs.submit_at(
        mv::background_generation,
        [session, cull, next, dir, paths = std::move(paths)](const mv::job_context&) mutable -> status {
          if (cull) {
            std::vector<mv::io::dir_entry> missing;
            {
              std::lock_guard lock(session->folder_mutex);
              missing = missing_cull_stamps_locked(session);
            }
            const bool same = missing.empty() || read_cull_stamps(session, dir, missing);
            std::lock_guard lock(session->folder_mutex);
            session->kind_kept = std::move(paths);
            session->kind_filter.store(next);
            // Another folder opened meanwhile: its own listing applies it.
            session->kind_filter_changed = same && !session->folder_listing.empty();
          }
          std::vector<mv::io::listed_item> again;
          std::uint64_t epoch = 0;
          {
            std::lock_guard lock(session->folder_mutex);
            again = session->folder_listing;
            epoch = session->folder_epoch;
          }
          if (again.empty()) return status::ok;
          apply_folder_list(session, std::move(again), true, epoch);
          return status::ok;
        });
    return id == mv::invalid_job ? status::internal : status::ok;
  }));
}

mv_status MV_CALL mv_folder_note_metadata_written(mv_session_t session, const char* utf8_path) {
  return static_cast<mv_status>(guard("mv_folder_note_metadata_written", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_path != nullptr && utf8_path[0] != '\0', "utf8_path must not be empty");
    const std::string path(utf8_path);
    std::lock_guard lock(session->folder_mutex);
    session->cull_stamps.erase(path);
    if (session->cull_forgotten.size() > 256) session->cull_forgotten.clear();
    session->cull_forgotten[path] = ++session->cull_epoch;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_renamed(mv_session_t session, const char* old_utf8,
                                    const char* new_utf8) {
  return static_cast<mv_status>(guard("mv_folder_renamed", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(old_utf8 != nullptr && new_utf8 != nullptr, "paths must not be null");
    std::lock_guard lock(session->folder_mutex);
    if (session->folder_dir.empty() || session->folder_is_list) return status::ok;
    // The folder watcher's relist of the rename applies it (apply_folder_list).
    session->renamed_from = old_utf8;
    session->renamed_to = new_utf8;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_get_sort(mv_session_t session, int32_t* out_packed) {
  return static_cast<mv_status>(guard("mv_folder_get_sort", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_packed != nullptr, "out_packed must not be null");
    *out_packed = session->sort_packed.load();
    return status::ok;
  }));
}

// 0.28 (#291): tag search over the open folder, from the tag pass's memory.
mv_status MV_CALL mv_folder_tag_search(mv_session_t session, const char* query_utf8, char* utf8, uint32_t cap,
                                       uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_tag_search", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(query_utf8 != nullptr, "query_utf8 must not be null");
    // A clip or a document on screen opens no image: the first search starts
    // the pass instead, on a worker.
    if (session->tag_pass_due.exchange(false, std::memory_order_relaxed)) {
      (void)session->jobs.submit_at(mv::background_generation, [session](const mv::job_context&) -> status {
        start_tag_pass(session);
        return status::ok;
      });
    }
    const auto hits = session->tags->match(query_utf8);
    std::unordered_map<std::string, std::size_t> index_of;
    bool is_list = false;
    {
      std::lock_guard lock(session->folder_mutex);
      is_list = session->folder_is_list;
      if (!hits.empty() && !is_list) {
        index_of.reserve(session->folder_items.size());
        for (std::size_t i = 0; i < session->folder_items.size(); ++i) {
          index_of.emplace(session->folder_items[i].path, i);
        }
      }
    }
    const auto p = session->tags->progress();
    mv::json::writer w;
    w.begin_object();
    w.key("done").integer(p.done);
    w.key("total").integer(p.total);
    w.key("reading").boolean(p.reading || session->tag_pass_due.load(std::memory_order_relaxed));
    w.key("hits").begin_array();
    for (const auto& h : hits) {
      const auto it = index_of.find(h.path);
      if (it == index_of.end()) continue;
      w.begin_array();
      w.integer(static_cast<std::int64_t>(it->second));
      w.string(h.why);
      w.end_array();
    }
    w.end_array();
    w.end_object();
    return copy_utf8(w.take(), utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_tag_generation(mv_session_t session, uint64_t* out_generation) {
  return static_cast<mv_status>(guard("mv_folder_tag_generation", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_generation != nullptr, "out_generation must not be null");
    *out_generation = session->tag_generation.load(std::memory_order_relaxed);
    return status::ok;
  }));
}

// 0.48 (#814): each stop's capture day for the gallery's date groups. The stamps are
// copied under the folder lock and looked up after it, as the sort does (sort_listed):
// the tag index takes its own lock.
mv_status MV_CALL mv_folder_item_days(mv_session_t session, int32_t* out_days, uint32_t cap,
                                      uint32_t* out_count) {
  return static_cast<mv_status>(guard("mv_folder_item_days", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_count != nullptr, "out_count must not be null");
    MV_REQUIRE(out_days != nullptr || cap == 0, "out_days must not be null");
    std::vector<mv::io::dir_entry> stamps;
    bool is_list = false;
    {
      std::lock_guard lock(session->folder_mutex);
      is_list = session->folder_is_list;
      *out_count = static_cast<uint32_t>(session->folder_items.size());
      const std::size_t n = std::min<std::size_t>(cap, session->folder_items.size());
      if (!is_list) {
        stamps.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
          const auto& it = session->folder_items[i];
          stamps.push_back(mv::io::dir_entry{it.name, it.path, it.size, it.mtime_unix});
        }
      } else {
        stamps.resize(n);
      }
    }
    for (std::size_t i = 0; i < stamps.size(); ++i) {
      out_days[i] = is_list ? 0
                            : mv::calendar::capture_day(session->tags->date_key(stamps[i])).value_or(0);
    }
    return status::ok;
  }));
}

// 0.34 (#612): Settings -> Storage.
mv_status MV_CALL mv_storage_report_json(const char* extra_utf8, char* utf8, uint32_t cap,
                                         uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_storage_report_json", [&]() -> status {
    // Host-only places, one "id\tpath" a line (the crash database, the
    // telemetry spool: the shell knows those, the core does not).
    std::vector<mv::io::storage_place> extra;
    if (extra_utf8 != nullptr) {
      std::string_view rest(extra_utf8);
      while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos || tab == 0 || tab + 1 >= line.size()) continue;
        extra.push_back({std::string(line.substr(0, tab)), std::string(line.substr(tab + 1))});
      }
    }
    return copy_utf8(mv::io::storage_json(mv::io::measure_storage(extra)), utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_thumb_cache_clear(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_thumb_cache_clear", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    if (!session->thumbs.is_open()) {
      auto dir = mv::io::thumb_cache_dir();
      if (!dir) return dir.error();
      if (auto opened = session->thumbs.open(dir.value()); !opened) return opened.error();
    }
    if (auto cleared = session->thumbs.clear(); !cleared) return cleared.error();
    // The open folder's tiles name files that are gone: forgotten, so the
    // chrome's next request regenerates them rather than loading nothing.
    std::lock_guard lock(session->folder_mutex);
    for (auto& item : session->folder_items) {
      item.thumb_path.clear();
      item.blur_path.clear();
    }
    for (auto& card : session->folder_subdirs) card.cover_thumbs.clear();
    return status::ok;
  }));
}

mv_status MV_CALL mv_thumb_cache_sweep(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_thumb_cache_sweep", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->thumb_sweep_due.store(false, std::memory_order_relaxed);
    start_thumb_sweep(session);
    return status::ok;
  }));
}

mv_status MV_CALL mv_thumb_cache_set_cap(uint64_t cap_bytes) {
  return static_cast<mv_status>(guard("mv_thumb_cache_set_cap", [&]() -> status {
    g_thumb_cache_cap.store(cap_bytes, std::memory_order_relaxed);
    return status::ok;
  }));
}

mv_status MV_CALL mv_list_subdirectories(const char* utf8_dir, char* utf8, uint32_t cap,
                                         uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_list_subdirectories", [&]() -> status {
    MV_REQUIRE(utf8_dir != nullptr && utf8_dir[0] != '\0', "utf8_dir must not be empty");
    const auto flat = [](std::string v) {
      for (char& c : v) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
      }
      return v;
    };
    std::string out;
    if (mv::remote::is_key(utf8_dir)) {
      // 0.44: a remote folder's folders, from its server (a worker: the tree's own task).
      auto listed = mv::abi::remote_source::list(utf8_dir);
      if (!listed) return listed.error();
      for (const auto& f : listed->folders) out += flat(f.name) + "\t" + f.key + "\n";
      return copy_utf8(out, utf8, cap, out_bytes);
    }
    auto dirs = mv::io::list_subdirectories(utf8_dir);
    if (!dirs) return dirs.error();
    for (const auto& d : dirs.value()) out += flat(d.name_utf8) + "\t" + d.path_utf8 + "\n";
    return copy_utf8(out, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_forget(mv_session_t session, const char* utf8_path) {
  return static_cast<mv_status>(guard("mv_folder_forget", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_path != nullptr && utf8_path[0] != '\0', "utf8_path must not be empty");
    const std::string path(utf8_path);
    std::lock_guard lock(session->lru_mutex);
    std::erase_if(session->lru, [&](const mv_session::lru_slot& s) { return s.path == path; });
    return status::ok;
  }));
}

// 0.28 (#291): a metadata write landed (maybe only in the sidecar, so the
// file's stamp cannot tell): the tag pass reads the file again.
mv_status MV_CALL mv_folder_forget_tags(mv_session_t session, const char* utf8_path) {
  return static_cast<mv_status>(guard("mv_folder_forget_tags", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(utf8_path != nullptr && utf8_path[0] != '\0', "utf8_path must not be empty");
    session->tags->invalidate(utf8_path);
    (void)session->jobs.submit_at(mv::background_generation, [session](const mv::job_context&) -> status {
      start_tag_pass(session);
      return status::ok;
    });
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_count(mv_session_t session, uint32_t* out_count) {
  return static_cast<mv_status>(guard("mv_folder_count", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_count != nullptr, "out_count must not be null");
    std::lock_guard lock(session->folder_mutex);
    *out_count = static_cast<uint32_t>(session->folder_items.size());
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_item_at(mv_session_t session, uint32_t index, mv_folder_item* out_item) {
  return static_cast<mv_status>(guard("mv_folder_item_at", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_item != nullptr, "out_item must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_items.size(), "index out of range");
    const auto& it = session->folder_items[index];
    mv_folder_item item{};
    item.index = index;
    item.flags = (index == session->folder_selected ? 1u : 0u) | (it.primary_raw ? 2u : 0u) |
                 (it.clip ? 4u : 0u) | sensitive_bits(it.path);
    item.size_bytes = it.size;
    item.mtime_unix = it.mtime_unix;
    item.pair_kind = static_cast<uint32_t>(it.pair);
    *out_item = item;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_item_name(mv_session_t session, uint32_t index, char* utf8,
                                      uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_item_name", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_items.size(), "index out of range");
    return copy_utf8(session->folder_items[index].name, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_item_path(mv_session_t session, uint32_t index, char* utf8,
                                      uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_item_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_items.size(), "index out of range");
    return copy_utf8(session->folder_items[index].path, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_item_thumb_path(mv_session_t session, uint32_t index, char* utf8,
                                            uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_item_thumb_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_items.size(), "index out of range");
    const auto& it = session->folder_items[index];
    return copy_utf8(shown_thumb(it, sensitive_bits(it.path)), utf8, cap, out_bytes);
  }));
}

// ---- #833 sensitive content ------------------------------------------------------

mv_status MV_CALL mv_folder_item_reveal(mv_session_t session, uint32_t index, int32_t reveal) {
  return static_cast<mv_status>(guard("mv_folder_item_reveal", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::string path;
    bool selected = false;
    {
      std::lock_guard lock(session->folder_mutex);
      MV_REQUIRE(index < session->folder_items.size(), "index out of range");
      path = session->folder_items[index].path;
      selected = index == session->folder_selected;
    }
    mv::addon::reveal_sensitive(path, reveal != 0);
    // The item on screen opens again: as itself, or as its blurred copy.
    if (selected) (void)mv_folder_select(session, index, nullptr);
    session->sensitive_seen.store(mv::addon::sensitive_generation());
    // Hiding again needs the blurred copy, which a reveal never removed; a
    // tile that never had one gets it from its job.
    if (reveal == 0) submit_thumb_at(session, index, true);
    mv_completion c{};
    c.kind = MV_COMPLETION_THUMB_READY;
    c.status = MV_OK;
    c.correlation_id = mv::abi::current_correlation_id();
    c.generation = session->folder_generation.load(std::memory_order_relaxed);
    c.payload = static_cast<int64_t>(index);
    session->push_completion(c);
    return status::ok;
  }));
}

mv_status MV_CALL mv_sensitive_refresh(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_sensitive_refresh", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    const std::uint64_t now = mv::addon::sensitive_generation();
    if (session->sensitive_seen.exchange(now) == now) return status::ok;
    std::vector<uint32_t> need;
    uint32_t count = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      count = static_cast<uint32_t>(session->folder_items.size());
      for (uint32_t i = 0; i < count; ++i) {
        const auto& it = session->folder_items[i];
        if (it.blur_path.empty() && mv::addon::is_sensitive(it.path)) need.push_back(i);
      }
    }
    for (const uint32_t i : need) submit_thumb_at(session, i, true);
    // The item on screen flagged or cleared meanwhile ("Blur this one", the
    // setting turned on or off): it opens again, as itself or blurred.
    bool reopen = false;
    uint32_t selected = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      selected = session->folder_selected;
      reopen = selected < session->folder_items.size() &&
               mv::addon::is_sensitive(session->folder_items[selected].path) != session->selected_blurred;
    }
    if (reopen) (void)mv_folder_select(session, selected, nullptr);
    mv_completion c{};
    c.kind = MV_COMPLETION_FOLDER_CHANGED;
    c.status = MV_OK;
    c.correlation_id = mv::abi::current_correlation_id();
    c.generation = session->folder_generation.load(std::memory_order_relaxed);
    c.payload = static_cast<int64_t>(count);
    session->push_completion(c);
    return status::ok;
  }));
}

mv_status MV_CALL mv_path_sensitive(const char* utf8_path, int32_t* out_state) {
  return static_cast<mv_status>(guard("mv_path_sensitive", [&]() -> status {
    MV_REQUIRE(utf8_path != nullptr, "utf8_path must not be null");
    MV_REQUIRE(out_state != nullptr, "out_state must not be null");
    *out_state = !mv::addon::in_sensitive_set(utf8_path) ? 0 : (mv::addon::is_revealed(utf8_path) ? 2 : 1);
    return status::ok;
  }));
}

mv_status MV_CALL mv_sensitive_enabled(int32_t* out_on) {
  return static_cast<mv_status>(guard("mv_sensitive_enabled", [&]() -> status {
    MV_REQUIRE(out_on != nullptr, "out_on must not be null");
    *out_on = mv::addon::sensitive_enabled() ? 1 : 0;
    return status::ok;
  }));
}

mv_status MV_CALL mv_path_reveal(const char* utf8_path, int32_t reveal) {
  return static_cast<mv_status>(guard("mv_path_reveal", [&]() -> status {
    MV_REQUIRE(utf8_path != nullptr && utf8_path[0] != '\0', "utf8_path must not be empty");
    mv::addon::reveal_sensitive(utf8_path, reveal != 0);
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_item_pair_path(mv_session_t session, uint32_t index, char* utf8,
                                           uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_item_pair_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_items.size(), "index out of range");
    return copy_utf8(session->folder_items[index].secondary_path, utf8, cap, out_bytes);
  }));
}

}  // extern "C"

// Outside the extern "C" block: declared above (in the file's anonymous
// namespace) with C++ linkage, and MSVC refuses a second linkage (C2732).
namespace {
// #833: decodes the selected item for the canvas: itself, or while it is in
// the sensitive set and not shown, its blurred copy (made first when the tile
// has not made it yet; nothing at all when it cannot be made). Records which,
// so mv_sensitive_refresh can open it again when that changes.
void submit_selected_decode(mv_session* session, uint32_t index, mv::generation gen) {
  mv_session::folder_item item;
  bool blurred = false;
  {
    std::lock_guard lock(session->folder_mutex);
    if (index >= session->folder_items.size()) return;
    item = session->folder_items[index];
    blurred = mv::addon::is_sensitive(item.path);
    if (index == session->folder_selected) session->selected_blurred = blurred;
  }
  if (!blurred) {
    submit_decode_to_lru(session, std::move(item.path), gen);
    return;
  }
  if (!item.blur_path.empty()) {
    submit_decode_to_lru(session, item.blur_path, gen);
    return;
  }
  const std::uint32_t folder_gen = session->folder_generation.load(std::memory_order_relaxed);
  (void)session->jobs.submit_at(gen, [session, item = std::move(item), index, gen,
                                      folder_gen](const mv::job_context& ctx) -> status {
    auto thumb = cached_thumb_path(session, item.path, item.mtime_unix, item.size, ctx, folder_gen);
    if (!thumb) return thumb.error();
    auto blur = mv::image::blurred_thumb_file(session->thumbs, item.path, item.mtime_unix, item.size, item.moment_ms,
                                              thumb.value());
    if (!blur) return blur.error();
    {
      std::lock_guard lock(session->folder_mutex);
      if (index < session->folder_items.size() && session->folder_items[index].path == item.path) {
        session->folder_items[index].thumb_path = thumb.value();
        session->folder_items[index].blur_path = blur.value();
      }
    }
    if (ctx.cancelled()) return status::cancelled;
    submit_decode_to_lru(session, blur.value(), gen);
    return status::ok;
  });
}
}  // namespace

extern "C" {

mv_status MV_CALL mv_folder_select(mv_session_t session, uint32_t index, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_folder_select", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::string path;
    bool sensitive = false;
    {
      std::lock_guard lock(session->folder_mutex);
      MV_REQUIRE(index < session->folder_items.size(), "index out of range");
      session->folder_selected = index;
      path = session->folder_items[index].path;
      sensitive = mv::addon::is_sensitive(path);
      session->selected_blurred = sensitive;
    }
    const mv::generation gen = session->jobs.bump_generation();
    const auto correlation = mv::abi::current_correlation_id();
    push_folder_selected(session, index);
    if (sensitive) {
      if (out_job_id) *out_job_id = 0;
      submit_selected_decode(session, index, gen);
      wake_upload_gates(session);
      submit_prefetch(session, index, gen);
      return status::ok;
    }
    if (lru_publish(session, path)) {
      mv_completion c{};
      c.kind = MV_COMPLETION_IMAGE_OPENED;
      c.status = MV_OK;
      c.correlation_id = correlation;
      c.generation = session->jobs.current_generation();
      {
        std::lock_guard lock(session->image_mutex);
        c.payload = (static_cast<int64_t>(session->info.width) << 32) |
                    static_cast<int64_t>(session->info.height);
      }
      session->push_completion(c);
      if (out_job_id) *out_job_id = 0;
      submit_animation_open(session, path, gen);
      submit_prefetch(session, index, gen);
      return status::ok;
    }
    if (out_job_id) *out_job_id = 0;
    submit_selected_decode(session, index, gen);
    // Issue #166: after the hand-off above, so a neighbour waiting at its
    // upload gate wakes as the selected path (not as a cancelled job between
    // the bump and the hand-off) and creates at once.
    wake_upload_gates(session);
    submit_prefetch(session, index, gen);
    return status::ok;
  }));
}

// 0.16: one page of the selected stop (docs/plans/audio-and-documents.md §2.3).
// No LRU, no hand-off, no prefetch: a page turn decodes the page asked for at
// the generation the turn set, and publishes it under the page's own key so
// the render thread treats it as navigation (fit, not a refinement).
mv_status MV_CALL mv_folder_select_page(mv_session_t session, uint32_t page, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_folder_select_page", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    if (page == 0) {
      std::uint32_t index = 0;
      {
        std::lock_guard lock(session->folder_mutex);
        MV_REQUIRE(session->folder_selected < session->folder_items.size(), "nothing selected");
        index = session->folder_selected;
      }
      return static_cast<status>(mv_folder_select(session, index, out_job_id));
    }
    std::string path;
    std::int64_t mtime_unix = 0;
    std::uint64_t size = 0;
    {
      std::lock_guard lock(session->folder_mutex);
      MV_REQUIRE(session->folder_selected < session->folder_items.size(), "nothing selected");
      const auto& item = session->folder_items[session->folder_selected];
      path = item.path;
      mtime_unix = item.mtime_unix;
      size = item.size;
    }
    MV_REQUIRE(!video_path(path), "a clip has no pages");
    const mv::generation gen = session->jobs.bump_generation();
    const auto correlation = mv::abi::current_correlation_id();
    const std::uint32_t folder_gen = session->folder_generation.load(std::memory_order_relaxed);
    if (out_job_id) *out_job_id = 0;
    (void)session->jobs.submit_at(
        gen,
        [session, path, page, mtime_unix, size, folder_gen,
         correlation](const mv::job_context& ctx) -> status {
          const mv::crash_context::correlation_scope crash_cid(correlation);
          if (ctx.cancelled()) return status::cancelled;
          if (session->folder_generation.load(std::memory_order_relaxed) != folder_gen) {
            return status::cancelled;
          }
          // The page's own key, so the canvas fits it like a new stop.
          const std::uint64_t key = key_for(path + "\x1Fpage" + std::to_string(page));
          // Issue #429, rule 3: the page sidebar's cached thumbnail of this
          // page first (a lookup and a small JPEG decode), refined below by
          // the page itself under the same key. In this job, so it can never
          // land after the full page.
          if (session->thumbs.is_open()) {
            const auto thumb = session->thumbs.lookup_unverified(
                mv::image::page_thumb_key(path, page, mtime_unix, size));
            if (thumb && !thumb.value().empty()) {
              if (auto jpeg = mv::io::read_all(thumb.value())) {
                if (auto first = mv::image::decode_bytes(jpeg.value(), &ctx)) {
                  if (ctx.cancelled()) return status::cancelled;
                  if (auto dev = session->copy_device()) {
                    auto up = mv::image::upload(dev.Get(), first.value(), ctx.gen(), &ctx, 1);
                    if (up && path_is_selected(session, path)) {
                      auto gpu = std::make_unique<mv::image::gpu_image>(std::move(up).value());
                      gpu->quality = mv::image::gpu_quality::preview;
                      publish_ready(session, key, info_from(first.value()), nullptr, std::move(gpu));
                    }
                  }
                }
              }
            }
          }
          if (ctx.cancelled()) return status::cancelled;
          auto bytes = mv::io::read_all(path);
          if (!bytes) return bytes.error();
          auto decoded = mv::image::decode_bytes(bytes.value(), &ctx,
                                                 mv::codec::raw_foreground_threads(), page);
          if (!decoded) {
            // A page past the end (a turn raced the file's own decode) leaves
            // the page on screen as it is; anything else is a failed open.
            if (decoded.error() != status::cancelled && decoded.error() != status::invalid_arg &&
                path_is_selected(session, path)) {
              push_image_opened(session, correlation, ctx.gen(), decoded.error());
            }
            return decoded.error();
          }
          if (ctx.cancelled()) return status::cancelled;
          auto cpu = std::make_shared<mv::image::display_image>(std::move(decoded).value());
          const mv_image_info info = info_from(*cpu);
          std::unique_ptr<mv::image::gpu_image> gpu;
          if (auto dev = session->copy_device()) {
            const status up = upload_still(session, dev.Get(), cpu, ctx, 0, gpu);
            if (up != status::ok) return up;
          }
          if (ctx.cancelled() || !path_is_selected(session, path)) return status::cancelled;
          publish_ready(session, key, info, cpu, std::move(gpu));
          push_image_opened(session, correlation, ctx.gen(), status::ok);
          return status::ok;
        });
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_selected(mv_session_t session, uint32_t* out_index) {
  return static_cast<mv_status>(guard("mv_folder_selected", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_index != nullptr, "out_index must not be null");
    std::lock_guard lock(session->folder_mutex);
    *out_index = session->folder_selected;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_thumbs_visible(mv_session_t session, uint32_t first, uint32_t count) {
  return static_cast<mv_status>(guard("mv_folder_thumbs_visible", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    submit_visible_thumbs(session, first, count);
    return status::ok;
  }));
}

namespace {

struct page_thumb_job {
  mv_session* session = nullptr;
  std::uint32_t serial = 0;
  std::uint64_t correlation = 0;
};

bool page_thumb_landed(void* user, std::uint32_t page, std::string_view jpeg_path) {
  const auto& job = *static_cast<const page_thumb_job*>(user);
  if (!job.session->page_thumbs.landed(job.serial, page, jpeg_path)) return false;  // another stop
  mv_completion c{};
  c.kind = MV_COMPLETION_PAGE_THUMB_READY;
  c.status = MV_OK;
  c.correlation_id = job.correlation;
  c.generation = job.serial;
  c.payload = static_cast<int64_t>(page);
  job.session->push_completion(c);
  return true;
}

}  // namespace

mv_status MV_CALL mv_folder_page_thumbs(mv_session_t session, uint32_t first, uint32_t count,
                                        uint32_t* out_serial) {
  return static_cast<mv_status>(guard("mv_folder_page_thumbs", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    mv_session::folder_item item;
    {
      std::lock_guard lock(session->folder_mutex);
      MV_REQUIRE(session->folder_selected < session->folder_items.size(), "nothing selected");
      item = session->folder_items[session->folder_selected];
    }
    MV_REQUIRE(!video_path(item.path), "a clip has no pages");
    auto want = session->page_thumbs.want(item.path, first, count);
    if (out_serial) *out_serial = want.serial;
    if (want.pages.empty()) return status::ok;
    if (!session->thumbs.is_open()) {
      if (auto dir = mv::io::thumb_cache_dir()) {
        (void)session->thumbs.open(dir.value());
      }
    }
    const auto correlation = mv::abi::current_correlation_id();
    (void)session->jobs.submit_at(
        mv::background_generation,
        [session, item, correlation, serial = want.serial,
         pages = std::move(want.pages)](const mv::job_context& ctx) -> status {
          const mv::crash_context::correlation_scope crash_cid(correlation);
          // Pages flung past before this job ran are not rendered.
          const std::vector<std::uint32_t> still = session->page_thumbs.still_wanted(serial, pages);
          if (still.empty()) return status::cancelled;
          page_thumb_job job{session, serial, correlation};
          const mv::image::thumb_key file{item.path, item.mtime_unix, item.size};
          const status made = mv::image::make_page_thumbs(session->thumbs, file, still, &ctx, &job,
                                                          page_thumb_landed);
          // Whatever did not land (a broken page, past the end, a failure)
          // is no longer in flight: asking again retries it.
          session->page_thumbs.finished(serial, still);
          return made;
        });
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_page_thumb_path(mv_session_t session, uint32_t page, char* utf8,
                                            uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_page_thumb_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    const std::string path = session->page_thumbs.path(page);
    if (path.empty()) return status::not_found;
    return copy_utf8(path, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_close(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_folder_close", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::unique_lock watch(session->watcher_mutex);
    session->watcher.stop();
    session->folder_generation.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard lock(session->folder_mutex);
      ++session->folder_epoch;  // a pass still listing the folder publishes nothing
      session->folder_dir.clear();
      session->folder_is_list = false;
      session->folder_list_title.clear();
      session->folder_list_moments.clear();
      session->folder_select_path.clear();
      session->folder_listing.clear();  // or a sort or filter relist brought the stops back
      session->folder_items.clear();
      session->folder_subdirs.clear();
      session->folder_files.clear();
      session->folder_selected = 0;
    }
    watch.unlock();
    // A host showing the listing learns it is empty (a result list closed
    // back to the empty window), the same way it learns of any listing.
    mv_completion c{};
    c.kind = MV_COMPLETION_FOLDER_READY;
    c.status = MV_OK;
    c.payload = 0;
    session->push_completion(c);
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_directory(mv_session_t session, char* utf8, uint32_t cap,
                                      uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_directory", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    return copy_utf8(session->folder_dir, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_subfolder_count(mv_session_t session, uint32_t* out_count) {
  return static_cast<mv_status>(guard("mv_folder_subfolder_count", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_count != nullptr, "out_count must not be null");
    std::lock_guard lock(session->folder_mutex);
    *out_count = static_cast<uint32_t>(session->folder_subdirs.size());
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_subfolder_name(mv_session_t session, uint32_t index, char* utf8,
                                           uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_subfolder_name", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_subdirs.size(), "index out of range");
    return copy_utf8(session->folder_subdirs[index].name, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_subfolder_path(mv_session_t session, uint32_t index, char* utf8,
                                           uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_subfolder_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_subdirs.size(), "index out of range");
    return copy_utf8(session->folder_subdirs[index].path, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_file_count(mv_session_t session, uint32_t* out_count) {
  return static_cast<mv_status>(guard("mv_folder_file_count", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_count != nullptr, "out_count must not be null");
    std::lock_guard lock(session->folder_mutex);
    *out_count = static_cast<uint32_t>(session->folder_files.size());
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_file_at(mv_session_t session, uint32_t index, mv_folder_file* out_file) {
  return static_cast<mv_status>(guard("mv_folder_file_at", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_file != nullptr, "out_file must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_files.size(), "index out of range");
    const auto& e = session->folder_files[index];
    out_file->size = e.size;
    out_file->mtime_unix = e.mtime_unix;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_file_name(mv_session_t session, uint32_t index, char* utf8,
                                      uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_file_name", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_files.size(), "index out of range");
    return copy_utf8(session->folder_files[index].name_utf8, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_file_path(mv_session_t session, uint32_t index, char* utf8,
                                      uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_file_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_files.size(), "index out of range");
    return copy_utf8(session->folder_files[index].path_utf8, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_summary_at(mv_session_t session, uint32_t index,
                                       mv_folder_summary* out_summary) {
  return static_cast<mv_status>(guard("mv_folder_summary_at", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(out_summary != nullptr, "out_summary must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_subdirs.size(), "index out of range");
    const auto& card = session->folder_subdirs[index];
    mv_folder_summary s{};
    s.media_count = card.media_count;
    s.subdir_count = card.subdir_count;
    if (card.loaded) s.flags |= 1u;
    if (!card.cover_thumbs.empty()) s.flags |= 2u;
    if (card.photos_inside) s.flags |= 4u;
    if (card.search_incomplete) s.flags |= 8u;
    if (card.has_other_files) s.flags |= 16u;
    s.cover_count = static_cast<uint32_t>(card.cover_thumbs.size());
    *out_summary = s;
    return status::ok;
  }));
}

mv_status MV_CALL mv_folder_summary_cover_thumb_path(mv_session_t session, uint32_t index,
                                                     char* utf8, uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_summary_cover_thumb_path", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_subdirs.size(), "index out of range");
    const auto& thumbs = session->folder_subdirs[index].cover_thumbs;
    return copy_utf8(thumbs.empty() ? std::string{} : thumbs.front(), utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_summary_cover_thumb_path_at(mv_session_t session, uint32_t index,
                                                        uint32_t slot, char* utf8, uint32_t cap,
                                                        uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_folder_summary_cover_thumb_path_at", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    std::lock_guard lock(session->folder_mutex);
    MV_REQUIRE(index < session->folder_subdirs.size(), "index out of range");
    const auto& thumbs = session->folder_subdirs[index].cover_thumbs;
    MV_REQUIRE(slot < thumbs.size(), "slot out of range");
    return copy_utf8(thumbs[slot], utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_folder_request_summary(mv_session_t session, uint32_t index) {
  return static_cast<mv_status>(guard("mv_folder_request_summary", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    submit_folder_summary(session, index);
    return status::ok;
  }));
}

mv_status MV_CALL mv_video_open(mv_session_t session, const char* path, uint64_t* job) {
  return static_cast<mv_status>(guard("mv_video_open", [&]() -> status {
    // Unlike mv_image_open, the legacy video entry point owns the view-intent
    // bump (its public contract promises that it does).
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(path != nullptr && path[0] != '\0', "path must not be empty");
    const mv_status bumped = mv_session_bump_generation(session, nullptr);
    if (bumped != MV_OK) return static_cast<status>(bumped);
    return static_cast<status>(mv_image_open(session, path, job));
  }));
}
mv_status MV_CALL mv_video_close(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_video_close", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->jobs.bump_generation();
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_play(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_video_play", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.user_transport();
    session->video.command([=](mv::player::media_source& s) { s.play(); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_pause(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_video_pause", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.user_transport();
    session->video.command([=](mv::player::media_source& s) { s.pause(); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_hold(mv_session_t session, int32_t hold, int32_t resume) {
  return static_cast<mv_status>(guard("mv_video_set_hold", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.set_hold(hold != 0, resume != 0);
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_seek(mv_session_t session, int64_t position, int32_t exact) {
  return static_cast<mv_status>(guard("mv_video_seek", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.seek(position, exact != 0); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_step(mv_session_t session, int32_t frames) {
  return static_cast<mv_status>(guard("mv_video_step", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.step(frames); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_rate(mv_session_t session, double rate) {
  return static_cast<mv_status>(guard("mv_video_set_rate", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.set_rate(rate); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_volume(mv_session_t session, float volume) {
  return static_cast<mv_status>(guard("mv_video_set_volume", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.set_volume(volume); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_muted(mv_session_t session, int32_t muted) {
  return static_cast<mv_status>(guard("mv_video_set_muted", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.set_muted(muted != 0); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_sound_look(mv_session_t session, const int64_t* ranges_ns, uint32_t range_count,
                                          float volume, int32_t fade_in_ms, int32_t fade_out_ms) {
  return static_cast<mv_status>(guard("mv_video_set_sound_look", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    MV_REQUIRE(range_count == 0 || ranges_ns != nullptr, "ranges must not be null");
    MV_REQUIRE(range_count <= mv::edit::clip::kMaxRanges, "too many ranges");
    mv::sound_envelope e;
    if (!e.set(std::span<const std::int64_t>(ranges_ns, static_cast<std::size_t>(range_count) * 2), volume,
               static_cast<std::int64_t>(std::max(0, fade_in_ms)) * 1'000'000,
               static_cast<std::int64_t>(std::max(0, fade_out_ms)) * 1'000'000)) {
      return status::invalid_arg;
    }
    session->video.command([e](mv::player::media_source& s) { s.set_sound_envelope(e); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_select_audio_track(mv_session_t session, uint32_t index) {
  return static_cast<mv_status>(guard("mv_video_select_audio_track", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.select_audio_track(index); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_set_loop(mv_session_t session, int64_t a, int64_t b) {
  return static_cast<mv_status>(guard("mv_video_set_loop", [&]() -> status {
    MV_REQUIRE(valid(session), "session must not be null");
    session->video.command([=](mv::player::media_source& s) { s.set_loop(a, b); });
    if (session->image_ready_event) ::SetEvent(session->image_ready_event);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_position(mv_session_t session, int64_t* out) {
  return static_cast<mv_status>(guard("mv_video_position", [&]() -> status {
    MV_REQUIRE(valid(session) && out != nullptr, "session and out must not be null");
    mv::player::media_info info; mv::player::clock_stats stats; mv::player::play_state state;
    session->video.snapshot(info, stats, *out, state); return status::ok;
  }));
}
mv_status MV_CALL mv_video_state(mv_session_t session, uint32_t* out) {
  return static_cast<mv_status>(guard("mv_video_state", [&]() -> status {
    MV_REQUIRE(valid(session) && out != nullptr, "session and out must not be null");
    mv::player::media_info info; mv::player::clock_stats stats;
    mv::player::play_state state; mv::player::time_ns position;
    session->video.snapshot(info, stats, position, state); *out = static_cast<uint32_t>(state);
    return status::ok;
  }));
}
mv_status MV_CALL mv_video_get_info(mv_session_t session, mv_video_info* out) {
  return static_cast<mv_status>(guard("mv_video_get_info", [&]() -> status {
    MV_REQUIRE(valid(session) && out != nullptr, "session and out must not be null");
    mv::player::media_info info; mv::player::clock_stats stats;
    mv::player::play_state state; mv::player::time_ns position;
    session->video.snapshot(info, stats, position, state);
    *out = {}; out->duration_ns = info.duration_ns; out->width = info.video.width; out->height = info.video.height;
    out->frame_rate = info.video.frame_rate; out->audio_tracks = info.audio_tracks; out->video_tracks = info.video_tracks;
    out->decoder = static_cast<uint32_t>(info.video.decoder);
    out->flags = (info.has_audio ? 1u : 0u) | (info.video.ten_bit ? 2u : 0u);
    std::memcpy(out->codec_name, info.video.codec_name, sizeof(out->codec_name)); return status::ok;
  }));
}
mv_status MV_CALL mv_video_get_stats(mv_session_t session, mv_video_stats* out) {
  return static_cast<mv_status>(guard("mv_video_get_stats", [&]() -> status {
    MV_REQUIRE(valid(session) && out != nullptr, "session and out must not be null");
    mv::player::media_info info; mv::player::clock_stats stats;
    mv::player::play_state state; mv::player::time_ns position;
    session->video.snapshot(info, stats, position, state);
    *out = {}; out->position_ns = position; out->audio_clock_ns = stats.audio_clock_ns;
    out->err_ms_p50 = stats.err_ms_p50; out->err_ms_p99 = stats.err_ms_p99;
    out->drift_slope_ms_per_min = stats.drift_slope_ms_per_min; out->playback_rate = stats.playback_rate;
    out->frames_presented = stats.counters.presented; out->frames_dropped_late = stats.counters.dropped_late;
    out->holds_cadence = stats.counters.held_cadence; out->holds_starved = stats.counters.held_starved;
    out->device_rebuilds = stats.counters.device_rebuilds; out->position_discontinuities = stats.position_discontinuities;
    out->audio_master = stats.audio_master ? 1u : 0u; out->fallback_reason = static_cast<uint32_t>(stats.fallback);
    return status::ok;
  }));
}
mv_status MV_CALL mv_probe_is_video(mv_session_t session, const char* path, int32_t* out) {
  return static_cast<mv_status>(guard("mv_probe_is_video", [&]() -> status {
    MV_REQUIRE(session && path && out, "session, path and output required");
    auto head = mv::io::read_prefix(path, mv::player::probe_bytes);
    if (!head) return head.error();
    *out = mv::player::is_video(mv::player::probe(head.value())) ? 1 : 0; return status::ok;
  }));
}

}  // extern "C"

namespace mv::abi {

status attach_device(mv_session_t session, ID3D11Device* device) {
  if (!session || !device) return status::invalid_arg;
  {
    std::lock_guard lock(session->device_mutex);
    session->device = device;
  }
  delete session->ready.exchange(nullptr, std::memory_order_acq_rel);

  const generation gen = session->jobs.current_generation();
  gfx::com_ptr<ID3D11Device> dev = session->copy_device();
  if (!dev) return status::ok;

  // Re-upload from the CPU cache on a worker, never on the render thread.
  const job_id id = session->jobs.submit_at(
      gen,
      [session, dev](const job_context& ctx) -> status {
        if (ctx.cancelled()) return status::cancelled;
        std::shared_ptr<image::display_image> cpu;
        std::uint64_t key = 0;
        {
          std::lock_guard lock(session->image_mutex);
          cpu = session->cpu;
          key = session->cpu_key;
        }
        if (!cpu || cpu->width == 0) return status::ok;
        std::unique_ptr<image::gpu_image> gpu;
        const status up = upload_still(session, dev.Get(), cpu, ctx, 0, gpu);
        if (up != status::ok) return up;
        if (ctx.cancelled()) return status::cancelled;
        {
          std::lock_guard lock(session->image_mutex);
          if (ctx.gen() != session->jobs.current_generation()) return status::cancelled;
          if (session->cpu != cpu) return status::cancelled;
          publish_locked(session, key, session->info, nullptr, std::move(gpu));
        }
        // Review note 37: the device rebuild bumped the generation, which
        // retired the animation. The still is back; bring the animation back
        // with it (a probe job, animated families only). Not under
        // image_mutex: the folder lock is taken on its own.
        std::string selected;
        {
          std::lock_guard folder_lock(session->folder_mutex);
          if (session->folder_selected < session->folder_items.size()) {
            selected = session->folder_items[session->folder_selected].path;
          }
        }
        if (!selected.empty()) submit_animation_open(session, std::move(selected), ctx.gen());
        return status::ok;
      });
  (void)id;
  return status::ok;
}

void detach_device(mv_session_t session) {
  if (!session) return;
  // In-flight CreateTexture2D against this device must not publish onto the
  // next one (docs/design/12). CPU cache is kept; attach_device re-uploads.
  session->jobs.bump_generation();
  delete session->ready.exchange(nullptr, std::memory_order_acq_rel);
  delete session->side_ready.exchange(nullptr, std::memory_order_acq_rel);
  {
    // Issue #579: survey textures belong to this device; the host asks again.
    session->survey_token.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard survey_lock(session->survey_mutex);
    session->survey_ready.clear();
  }
  std::lock_guard lock(session->device_mutex);
  session->device.Reset();
}

namespace {
void post_side_still(mv_session* session, std::unique_ptr<mv::image::gpu_image> gpu, std::uint64_t token) {
  auto* side = new (std::nothrow) mv_session::side_still{std::move(gpu), token};
  if (!side) return;
  delete session->side_ready.exchange(side, std::memory_order_acq_rel);
  if (session->image_ready_event) ::SetEvent(session->image_ready_event);
}
}  // namespace

void request_side_still(mv_session_t session, const char* utf8_path, std::uint64_t token) noexcept {
  if (!session || !utf8_path || !*utf8_path) return;
  try {
    std::string path(utf8_path);
    // The viewer LRU first: the source is usually the photo just left.
    std::unique_ptr<mv::image::gpu_image> hit;
    {
      std::lock_guard lock(session->lru_mutex);
      for (const auto& slot : session->lru) {
        if (slot.path != path || !slot.gpu) continue;
        hit = clone_gpu(*slot.gpu);
        break;
      }
    }
    if (hit) {
      hit->quality = mv::image::gpu_quality::full;
      post_side_still(session, std::move(hit), token);
      return;
    }
    // Else one decode at the current view generation: a navigation abandons
    // it, as it does a neighbour's.
    (void)session->jobs.submit([session, path = std::move(path), token](const mv::job_context& ctx) -> status {
      if (ctx.cancelled()) return status::cancelled;
      auto bytes = mv::io::read_all(path);
      if (!bytes) return bytes.error();
      if (ctx.cancelled()) return status::cancelled;
      auto decoded = mv::image::decode_bytes(bytes.value(), &ctx, mv::codec::raw_foreground_threads());
      if (!decoded) return decoded.error();
      if (ctx.cancelled()) return status::cancelled;
      auto cpu = std::make_shared<mv::image::display_image>(std::move(decoded).value());
      // One texture: a tiled pyramid belongs to the item on screen.
      if (mv::image::needs_tiles(cpu->width, cpu->height)) return status::unsupported_format;
      auto dev = session->copy_device();
      if (!dev) return status::device_lost;
      std::unique_ptr<mv::image::gpu_image> gpu;
      const status up = upload_still(session, dev.Get(), cpu, ctx, 0, gpu);
      if (up != status::ok) return up;
      if (ctx.cancelled()) return status::cancelled;
      lru_put(session, path, *gpu, info_from(*cpu));
      post_side_still(session, std::move(gpu), token);
      return status::ok;
    });
  } catch (...) {
    // No memory for the request: the split shows no before.
  }
}

namespace {
void post_survey_cell(mv_session* session, std::unique_ptr<mv::image::gpu_image> gpu, std::uint64_t token,
                      std::uint32_t slot) {
  if (session->survey_token.load(std::memory_order_acquire) != token) return;
  try {
    std::lock_guard lock(session->survey_mutex);
    session->survey_ready.push_back({std::move(gpu), token, slot});
  } catch (...) {
    return;  // no memory: the cell stays as it was
  }
  if (session->image_ready_event) ::SetEvent(session->image_ready_event);
}

// Pixels already decoded (the cached JPEG-512, or the cell-sized decode) up
// as one texture with its mips, for slot `slot` of request `token`.
status upload_survey_cell(mv_session* session, mv::image::display_image&& cpu, std::uint64_t token,
                          std::uint32_t slot, mv::image::gpu_quality quality, const mv::job_context& ctx) {
  auto dev = session->copy_device();
  if (!dev) return status::device_lost;
  auto uploaded = mv::image::upload(dev.Get(), cpu, mv::background_generation, &ctx, 0);
  if (!uploaded) return uploaded.error();
  auto gpu = std::make_unique<mv::image::gpu_image>(std::move(uploaded).value());
  gpu->quality = quality;
  post_survey_cell(session, std::move(gpu), token, slot);
  return status::ok;
}
}  // namespace

void request_survey(mv_session_t session, const char* const* utf8_paths, std::uint32_t count,
                    std::uint32_t cell_edge, std::uint64_t token) noexcept {
  if (!session) return;
  session->survey_token.store(token, std::memory_order_release);
  {
    std::lock_guard lock(session->survey_mutex);
    session->survey_ready.clear();
  }
  if (!utf8_paths || count == 0) return;
  cell_edge = std::clamp<std::uint32_t>(cell_edge, mv::image::kThumbLongEdge, 4096);
  try {
    for (std::uint32_t slot = 0; slot < count && slot < 9; ++slot) {
      if (!utf8_paths[slot] || !*utf8_paths[slot]) continue;
      std::string path(utf8_paths[slot]);
      // Resident in the viewer LRU: the full texture, shared, at once. The
      // clone holds the texture for survey's life whatever the LRU evicts
      // (issue #579 "hold refs for the mode's duration"); the LRU's own
      // budget is unchanged.
      std::unique_ptr<mv::image::gpu_image> hit;
      {
        std::lock_guard lock(session->lru_mutex);
        for (const auto& s : session->lru) {
          if (s.path != path || !s.gpu) continue;
          hit = clone_gpu(*s.gpu);
          hit->tiles.reset();
          break;
        }
      }
      if (hit) {
        hit->quality = mv::image::gpu_quality::full;
        post_survey_cell(session, std::move(hit), token, slot);
        continue;
      }
      // Else, in the background (a focus move navigates, and must not cancel
      // the grid): the cached JPEG-512 first, then a decode at the cell's size
      // (a RAW's embedded preview, a JPEG at the coarsest DCT scale). Neither
      // goes into the LRU, so prefetch never has to make room for them.
      (void)session->jobs.submit_front(
          mv::background_generation,
          [session, path = std::move(path), token, slot, cell_edge](const mv::job_context& ctx) -> status {
            auto live = [&] { return session->survey_token.load(std::memory_order_acquire) == token &&
                                     !session->closing.load(std::memory_order_acquire); };
            if (!live()) return status::cancelled;
            if (session->thumbs.is_open()) {
              if (auto st = mv::io::stat_path(path)) {
                const mv::image::thumb_key key{path, st.value().mtime_unix, st.value().size};
                auto hit = session->thumbs.lookup_unverified(key);
                if (hit && !hit.value().empty()) {
                  if (auto bytes = mv::io::read_all(hit.value())) {
                    if (auto decoded = mv::image::decode_bytes(bytes.value(), &ctx, 1)) {
                      if (!live()) return status::cancelled;
                      (void)upload_survey_cell(session, std::move(decoded).value(), token, slot,
                                               mv::image::gpu_quality::preview, ctx);
                    }
                  } else {
                    session->thumbs.forget(key);
                  }
                }
              }
            }
            if (!live()) return status::cancelled;
            auto bytes = mv::io::read_all(path);
            if (!bytes) return bytes.error();
            if (!live()) return status::cancelled;
            auto px = mv::image::make_thumb_rgba(bytes.value(), cell_edge, &ctx);
            if (!px) return px.error();
            if (!live()) return status::cancelled;
            mv::image::display_image cpu;
            cpu.width = px.value().width;
            cpu.height = px.value().height;
            cpu.rgba = std::move(px.value().rgba);
            return upload_survey_cell(session, std::move(cpu), token, slot, mv::image::gpu_quality::full, ctx);
          });
    }
  } catch (...) {
    // No memory for the request: the cells that did not post stay empty.
  }
}

image::gpu_image* take_survey_cell(mv_session_t session, std::uint64_t* token, std::uint32_t* slot) noexcept {
  if (!session) return nullptr;
  std::lock_guard lock(session->survey_mutex);
  if (session->survey_ready.empty()) return nullptr;
  auto cell = std::move(session->survey_ready.front());
  session->survey_ready.erase(session->survey_ready.begin());
  if (token) *token = cell.token;
  if (slot) *slot = cell.slot;
  return cell.gpu.release();
}

image::gpu_image* take_side_still(mv_session_t session, std::uint64_t* token) noexcept {
  if (!session) return nullptr;
  std::unique_ptr<mv_session::side_still> side(session->side_ready.exchange(nullptr, std::memory_order_acq_rel));
  if (!side) return nullptr;
  if (token) *token = side->token;
  return side->gpu.release();
}

image::gpu_image* take_ready_image(mv_session_t session) {
  if (!session) return nullptr;
  return session->ready.exchange(nullptr, std::memory_order_acq_rel);
}

void* image_ready_wait_handle(mv_session_t session) {
  if (!session) return nullptr;
  return session->image_ready_event;
}

void release_gpu_image(image::gpu_image* image) {
  // A tiled image's set is freed by its service thread, not here. Dropping the
  // last outside handle pokes the service (image/tiles.cpp upload_tiled).
  delete image;
}

image::gpu_image* share_gpu_image(const image::gpu_image* image) {
  if (!image) return nullptr;
  auto copy = clone_gpu(*image);
  copy->tiles.reset();
  return copy.release();
}

std::span<const gfx::tile_quad> tiles_frame(const image::gpu_image& image,
                                            const image::tile_view& view) noexcept {
  if (!image.tiles) return {};
  return image.tiles->frame(view);
}

image::tile_stats tiles_stats(const image::gpu_image& image) noexcept {
  return image.tiles ? image.tiles->stats() : image::tile_stats{};
}

image::texture_upload_stats texture_upload_stats() noexcept {
  return image::texture_upload_stats_now();
}

void set_canvas_moving(mv_session_t session, bool moving) noexcept {
  if (!session) return;
  // One exchange per frame. Stopping wakes the neighbours' gated creates
  // (issue #166); the render thread never takes the gate's mutex, and a wake
  // lost to that is caught by the gate's poll.
  if (session->canvas_moving.exchange(moving, std::memory_order_acq_rel) && !moving) {
    wake_upload_gates(session);
  }
}

bool take_animation_frame(mv_session_t session, std::uint32_t generation,
                          image::gpu_image*& texture, std::uint32_t& delay_ms,
                          std::uint32_t& index) noexcept {
  if (!session) return false;
  mv::abi::animation_frame<image::gpu_image> frame;
  if (!session->animation.take(generation, frame)) return false;
  texture = frame.texture;
  delay_ms = frame.delay_ms;
  index = frame.index;
  return true;
}

bool animation_open(mv_session_t session, std::uint32_t generation) noexcept {
  return session && session->animation.open(generation);
}

bool animation_finished(mv_session_t session, std::uint32_t generation) noexcept {
  return session && session->animation.finished(generation);
}

bool animation_loops_forever(mv_session_t session) noexcept {
  return session && session->animation.loops_forever();
}

void animation_retire(mv_session_t session, std::uint32_t generation) noexcept {
  if (session) session->animation.retire(generation);
}

void animation_seek(mv_session_t session, std::uint32_t index) noexcept {
  if (session) session->animation.seek(index);
}

animation_stats animation_stats_now(mv_session_t session) noexcept {
  animation_stats stats{};
  if (!session) return stats;
  stats.depth = session->animation.depth();
  stats.queued = session->animation.queued();
  stats.last_upload_us = session->animation.last_upload_us();
  stats.last_icc_us = session->anim_icc_us.load(std::memory_order_relaxed);
  stats.frames_made = session->animation.frames_made();
  return stats;
}
bool poll_video(mv_session_t session, player::time_ns vblank, player::video_frame& frame, bool& active) {
  if (!session) { active = false; return false; }
  const bool changed =
      session->video.tick(session->jobs.current_generation(), vblank, frame, active);

  // MV_COMPLETION_VIDEO_STATE / _VIDEO_ENDED have been declared since ABI 0.4
  // and were never pushed, so the chrome had no way to learn about a state the
  // core changes on its own — reaching the end of a clip, most of all — and
  // could only find out on its next poll. docs/design/14: the ABI is designed, not
  // retrofitted, and declared surface that nothing sends is not a design.
  //
  // Every transition is pushed, not only the self-initiated ones: telling the
  // host about a change it asked for is redundant, never wrong, and the
  // alternative is threading "who caused this" through the command queue for
  // no gain. The host must therefore treat these as notifications, not as
  // acknowledgements of its own calls.
  // The payload is documented as an mv_play_state, so the two enums have to
  // agree rung for rung — the cast below is the whole contract.
  static_assert(static_cast<int>(player::play_state::stopped) == MV_PLAY_STOPPED);
  static_assert(static_cast<int>(player::play_state::playing) == MV_PLAY_PLAYING);
  static_assert(static_cast<int>(player::play_state::paused) == MV_PLAY_PAUSED);
  static_assert(static_cast<int>(player::play_state::ended) == MV_PLAY_ENDED);
  const auto state = session->video.play_state_now();
  if (state != session->reported_video_state) {
    session->reported_video_state = state;
    mv_completion c{};
    c.kind = MV_COMPLETION_VIDEO_STATE;
    c.status = MV_OK;
    c.generation = session->jobs.current_generation();
    c.payload = static_cast<int64_t>(state);
    session->push_completion(c);
    if (state == player::play_state::ended) {
      mv_completion ended{};
      ended.kind = MV_COMPLETION_VIDEO_ENDED;
      ended.status = MV_OK;
      ended.generation = c.generation;
      session->push_completion(ended);
    }
  }
  return changed;
}
bool video_open(mv_session_t session) noexcept {
  return session != nullptr && session->video.open();
}
bool open_failed(mv_session_t session, std::uint32_t generation, status& why) noexcept {
  if (session == nullptr) return false;
  const std::uint64_t f = session->open_failure.load(std::memory_order_acquire);
  if (f == 0 || static_cast<std::uint32_t>(f >> 32) != generation) return false;
  why = static_cast<status>(static_cast<std::uint32_t>(f));
  return true;
}
player::video_frame* take_ready_video_frame(mv_session_t session, std::uint32_t generation) {
  (void)generation;
  player::video_frame frame; bool active = false;
  if (!poll_video(session, 16'666'667, frame, active)) return nullptr;
  return new player::video_frame(std::move(frame));
}
void release_video_frame(player::video_frame* frame) { delete frame; }


// Milestone G: add-on events ride the session's completion queue
// (abi/addon_abi.cpp, mediaviewer_addon.h).
void push_addon_completion(mv_session_t session, const mv_completion& c) noexcept {
  if (session) session->push_completion(c);
}

}  // namespace mv::abi

// ---------------------------------------------------------------------------
// PR 13 / 14 -- clip editing (mediaviewer_clip.h). abi/clip_session does the
// work; these check arguments and translate.
// ---------------------------------------------------------------------------
extern "C" {

mv_status MV_CALL mv_clip_set_helper(mv_session_t session, const char* utf8_helper_path) {
  return static_cast<mv_status>(guard("mv_clip_set_helper", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(utf8_helper_path != nullptr && utf8_helper_path[0] != '\0', "utf8_helper_path must not be empty");
    session->clip->set_helper(utf8_helper_path);
    return status::ok;
  }));
}

mv_status MV_CALL mv_clip_index_request(mv_session_t session, const char* utf8_path,
                                        uint64_t* out_request_id) {
  return static_cast<mv_status>(guard("mv_clip_index_request", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(utf8_path != nullptr && utf8_path[0] != '\0', "utf8_path must not be empty");
    MV_REQUIRE(out_request_id != nullptr, "out_request_id must not be null");
    return session->clip->request_index(utf8_path, *out_request_id);
  }));
}

mv_status MV_CALL mv_clip_index_get(mv_session_t session, uint64_t request_id, int64_t* keyframes_ns,
                                    uint32_t cap, uint32_t* out_count, int64_t* out_duration_ns) {
  return static_cast<mv_status>(guard("mv_clip_index_get", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(keyframes_ns != nullptr || cap == 0, "keyframes_ns is null with a capacity");
    return session->clip->index_get(request_id, keyframes_ns, cap, out_count, out_duration_ns);
  }));
}

mv_status MV_CALL mv_clip_submit(mv_session_t session, const char* utf8_source, const mv_clip_request* request,
                                 uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_clip_submit", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(utf8_source != nullptr && utf8_source[0] != '\0', "utf8_source must not be empty");
    MV_REQUIRE(request != nullptr, "request must not be null");
    MV_REQUIRE(out_job_id != nullptr, "out_job_id must not be null");
    return session->clip->submit(utf8_source, *request, *out_job_id);
  }));
}

mv_status MV_CALL mv_clip_cancel(mv_session_t session, uint64_t job_id) {
  return static_cast<mv_status>(guard("mv_clip_cancel", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    return session->clip->cancel(job_id);
  }));
}

mv_status MV_CALL mv_clip_retry(mv_session_t session, uint64_t job_id, uint64_t* out_job_id) {
  return static_cast<mv_status>(guard("mv_clip_retry", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(out_job_id != nullptr, "out_job_id must not be null");
    return session->clip->retry(job_id, *out_job_id);
  }));
}

mv_status MV_CALL mv_clip_jobs(mv_session_t session, uint64_t* ids, uint32_t cap, uint32_t* out_count) {
  return static_cast<mv_status>(guard("mv_clip_jobs", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(ids != nullptr || cap == 0, "ids is null with a capacity");
    return session->clip->jobs(ids, cap, out_count);
  }));
}

mv_status MV_CALL mv_clip_job_progress(mv_session_t session, uint64_t job_id, mv_clip_progress* out_progress) {
  return static_cast<mv_status>(guard("mv_clip_job_progress", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    MV_REQUIRE(out_progress != nullptr, "out_progress must not be null");
    return session->clip->progress(job_id, *out_progress);
  }));
}

mv_status MV_CALL mv_clip_job_output(mv_session_t session, uint64_t job_id, uint32_t index, char* utf8,
                                     uint32_t cap, uint32_t* out_bytes) {
  return static_cast<mv_status>(guard("mv_clip_job_output", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    return session->clip->output(job_id, index, utf8, cap, out_bytes);
  }));
}

mv_status MV_CALL mv_clip_clear_finished(mv_session_t session) {
  return static_cast<mv_status>(guard("mv_clip_clear_finished", [&]() -> status {
    MV_REQUIRE(valid(session) && session->clip, "session must not be null");
    session->clip->clear_finished();
    return status::ok;
  }));
}

}  // extern "C"
