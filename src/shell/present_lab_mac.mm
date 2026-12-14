// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/present_lab_mac.h"
#include "shell/present_busy.h"
#include "shell/video_report.h"
#include "shell/tool_overlay.h"
#include "shell/edit_view.h"
#include "shell/af_focus.h"
#include "shell/compare.h"
#include "shell/cull_hud_draw.h"
#include "shell/survey.h"
#include "image/thumb.h"
#include "shell/survey_draw.h"
#include "shell/compare_overlay.h"
#include "shell/loupe.h"
#include "shell/dino_draw.h"
#include "shell/home_ground.h"
#include "shell/welcome_screen.h"

#include "image/pipeline.h"
#include "shell/media_kind.h"
#include "image/colour.h"
#include "codec/decode.h"
#include "player/transport.h"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalDisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>

#include <limits.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <pthread/qos.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_impl_metal.h>

#include "core/boot_timeline.h"
#include "core/crash_context.h"
#include "core/trace.h"
#include "gfx/pace_json.h"
#include "gfx/view_aids.h"
#include "image/pipeline_mac.h"
#include "image/upload_mac.h"
#include "io/file.h"

using mv::gfx::k_input_tail_seconds;
using mv::gfx::k_occlusion_poll_ms;
using mv::gfx::k_warmup_seconds;

namespace {

double monotonic_seconds() noexcept {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

double process_cpu_seconds() noexcept {
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
  return static_cast<double>(ru.ru_utime.tv_sec) + static_cast<double>(ru.ru_utime.tv_usec) * 1e-6 +
         static_cast<double>(ru.ru_stime.tv_sec) + static_cast<double>(ru.ru_stime.tv_usec) * 1e-6;
}

// PR 18: the height of the canvas rect between the SwiftUI command bar and
// the filmstrip strip. The swapchain itself still spans the full backing
// size (main_mac.mm's MvMetalView is never resized) — only fit/pan and the
// blit's origin_y see this, same as Windows' chrome_height_px/chrome_bottom_px
// (gfx/blit.h). chrome_bottom_px is 0 when the filmstrip is hidden (`T`),
// same "canvas reclaims the space" behaviour Windows' filmstrip toggle has.
float usable_window_h(const mv::shell::input_snapshot& s) noexcept {
  return std::max(1.0f, static_cast<float>(s.height) - static_cast<float>(s.chrome_height_px) -
                            static_cast<float>(s.chrome_bottom_px));
}

// PR 29 (docs/design/20): the same for width. A docked pane (chrome_right_px, the
// Edit workspace) narrows the rect the picture is framed in; the swapchain
// still spans the window and the blit's origin_x moves the frame, so docking
// is a refit, never a resize.
float usable_window_w(const mv::shell::input_snapshot& s) noexcept {
  return std::max(1.0f, static_cast<float>(s.width) - static_cast<float>(s.chrome_left_px) -
                            static_cast<float>(s.chrome_right_px));
}
float canvas_origin_x(const mv::shell::input_snapshot& s) noexcept {
  return static_cast<float>(s.chrome_left_px);
}

void feed_imgui(const mv::shell::input_snapshot& s, float delta_seconds, float wheel) noexcept {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(static_cast<float>(s.width), static_cast<float>(s.height));
  io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
  io.DeltaTime = delta_seconds > 0.0f ? delta_seconds : 1.0f / 60.0f;
  if (s.mouse_in_client) {
    io.AddMousePosEvent(s.mouse_x, s.mouse_y);
  } else {
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
  }
  for (int i = 0; i < 3; ++i) io.AddMouseButtonEvent(i, s.mouse_down[i]);
  if (wheel != 0.0f) io.AddMouseWheelEvent(0.0f, wheel);
}

void try_load_font() noexcept {
  char exe[PATH_MAX]{};
  std::uint32_t size = sizeof(exe);
  if (_NSGetExecutablePath(exe, &size) != 0) return;
  char resolved[PATH_MAX]{};
  if (!realpath(exe, resolved)) return;
  char* slash = std::strrchr(resolved, '/');
  if (!slash) return;
  *slash = '\0';
  // MediaViewer.app keeps the font in Contents/Resources (codesign refuses
  // data files in Contents/MacOS); the bare lab keeps it beside the binary.
  for (const char* rel : {"/../Resources/CozetteVector.ttf", "/CozetteVector.ttf"}) {
    char font_path[PATH_MAX]{};
    if (std::snprintf(font_path, sizeof(font_path), "%s%s", resolved, rel) <= 0) continue;
    if (::access(font_path, R_OK) != 0) continue;
    if (ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(font_path, 16.0f)) {
      ImGui::GetIO().FontDefault = font;
    }
    return;
  }
}

}  // namespace

@interface MvMetalLinkTarget : NSObject <CAMetalDisplayLinkDelegate> {
  std::atomic<void*>* _slot;
  std::condition_variable* _cv;
}
- (instancetype)initWithSlot:(std::atomic<void*>*)slot cv:(std::condition_variable*)cv;
@end

// The display-link callback is the waitable object: it fires when a drawable
// is ready, and only then does the lab encode. Sleep is not used.
@implementation MvMetalLinkTarget
- (instancetype)initWithSlot:(std::atomic<void*>*)slot cv:(std::condition_variable*)cv {
  self = [super init];
  if (self) {
    _slot = slot;
    _cv = cv;
  }
  return self;
}
- (void)metalDisplayLink:(CAMetalDisplayLink*)link
             needsUpdate:(CAMetalDisplayLinkUpdate*)update {
  (void)link;
  void* previous = _slot->exchange((__bridge_retained void*)update);
  if (previous) (void)(__bridge_transfer CAMetalDisplayLinkUpdate*)previous;
  _cv->notify_one();
}
@end

namespace mv::shell {

namespace {
std::mutex g_wait_mutex;
std::condition_variable g_wait_cv;
std::atomic<void*> g_pending_update{nullptr};

CAMetalDisplayLinkUpdate* take_link_update() noexcept {
  void* p = g_pending_update.exchange(nullptr);
  return p ? (__bridge_transfer CAMetalDisplayLinkUpdate*)p : nil;
}
}  // namespace

present_lab_mac::~present_lab_mac() { stop(); }

namespace {

// The worker's own look at the file, for the cache key (never on the UI thread).
bool stat_stamp(const std::string& path, std::int64_t* mtime, std::uint64_t* size) noexcept {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) return false;
  *mtime = static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
  *size = static_cast<std::uint64_t>(st.st_size);
  return true;
}

// GIF, WebP and PNG may be animated: their first frame is not the whole item,
// and the animation feed wants the file's bytes. They always load.
bool cacheable_still(const std::string& path) noexcept {
  if (is_video_name(path)) return false;
  const std::size_t dot = path.find_last_of('.');
  if (dot == std::string::npos) return false;
  std::string ext = path.substr(dot + 1);
  for (char& c : ext) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  return ext != "gif" && ext != "webp" && ext != "png" && ext != "apng";
}

// A sixteenth of memory, 256 MB to 1 GB: the item on screen and about four
// 24 MP neighbours on a 16 GB Mac. Metal textures are unified memory.
std::uint64_t still_cache_budget() noexcept {
  std::uint64_t mem = 0;
  std::size_t len = sizeof mem;
  if (::sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) != 0 || mem == 0) mem = 8ull << 30;
  return std::clamp<std::uint64_t>(mem / 16, 256ull << 20, 1ull << 30);
}

constexpr std::size_t kStillCacheMax = 8;

}  // namespace

std::uint64_t present_lab_mac::mark_navigation() noexcept {
  const std::uint64_t seq = nav_seq_.load(std::memory_order_relaxed) + 1;
  if (seq > 64) return 0;
  nav_mark_seconds_.store(monotonic_seconds(), std::memory_order_relaxed);
  nav_full_ms_[seq - 1].store(-1.0, std::memory_order_relaxed);
  nav_seq_.store(seq, std::memory_order_release);
  return seq;
}

double present_lab_mac::navigation_full_ms(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64) return -1.0;
  return nav_full_ms_[seq - 1].load(std::memory_order_acquire);
}

bool present_lab_mac::navigation_done(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64) return false;
  return nav_done_seq_.load(std::memory_order_acquire) >= seq && nav_samples_[seq - 1].valid != 0;
}

present_lab_mac::nav_sample present_lab_mac::navigation_sample(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64 || nav_done_seq_.load(std::memory_order_acquire) < seq) return {};
  return nav_samples_[seq - 1];
}

void present_lab_mac::note_nav_image(const image::gpu_image_mac& ready) noexcept {
  const std::uint64_t seq = nav_seq_.load(std::memory_order_acquire);
  if (seq == 0 || seq > 64 || nav_latched_seq_ == seq) return;
  nav_latched_seq_ = seq;
  nav_latch_seconds_ = nav_mark_seconds_.load(std::memory_order_relaxed);
  nav_ready_ms_ = (monotonic_seconds() - nav_latch_seconds_) * 1000.0;
  nav_cached_ = ready.preview ? 0 : 1;
  nav_item_ = ready.item_id;
  if (!ready.preview) nav_full_ms_[seq - 1].store(nav_ready_ms_, std::memory_order_release);
  nav_have_ready_ = true;
}

void present_lab_mac::commit_nav_present() noexcept {
  if (!nav_have_ready_ || nav_latched_seq_ == 0 || nav_latched_seq_ > 64) return;
  if (!current_image_ || current_image_->item_id != nav_item_) return;
  nav_sample& sample = nav_samples_[nav_latched_seq_ - 1];
  sample.ready_ms = nav_ready_ms_;
  sample.present_ms = (monotonic_seconds() - nav_latch_seconds_) * 1000.0;
  sample.refresh_ms = layer_.refresh_interval_seconds() * 1000.0;
  sample.cached = nav_cached_;
  sample.valid = 1;
  nav_have_ready_ = false;
  nav_done_seq_.store(nav_latched_seq_, std::memory_order_release);
}

bool present_lab_mac::cache_has(const std::string& path) const noexcept {
  std::lock_guard lock(still_cache_mutex_);
  for (const auto& c : still_cache_) {
    if (c.path == path) return true;
  }
  return false;
}

bool present_lab_mac::cache_publish(const std::string& path, std::int64_t mtime,
                                    std::uint64_t size, std::uint64_t item_id) noexcept {
  if (mtime == kNoStamp) return false;
  image::gpu_image_mac* hit = nullptr;
  {
    std::lock_guard lock(still_cache_mutex_);
    for (std::size_t i = 0; i < still_cache_.size(); ++i) {
      cached_still& c = still_cache_[i];
      if (c.path != path) continue;
      if (c.mtime != mtime || c.size != size) return false;  // changed on disk: reload
      hit = new (std::nothrow) image::gpu_image_mac(c.image.share());
      std::rotate(still_cache_.begin() + static_cast<std::ptrdiff_t>(i),
                  still_cache_.begin() + static_cast<std::ptrdiff_t>(i) + 1, still_cache_.end());
      break;
    }
  }
  if (!hit) return false;
  hit->item_id = item_id;
  hit->preview = false;
  pages_count_.store(hit->page_count, std::memory_order_release);
  pages_item_.store(item_id, std::memory_order_release);
  if (options_.page_count_known) options_.page_count_known(item_id, hit->page_count);
  delete pending_image_.exchange(hit);
  wake();
  return true;
}

void present_lab_mac::cache_put(const std::string& path, std::int64_t mtime, std::uint64_t size,
                                const image::gpu_image_mac& image) noexcept {
  if (!image.valid() || image.preview) return;
  const std::uint64_t budget = still_cache_budget();
  const std::uint64_t bytes = image.approx_bytes();
  if (bytes > budget / 2) return;  // one huge still would evict everything else
  try {
    std::lock_guard lock(still_cache_mutex_);
    for (auto it = still_cache_.begin(); it != still_cache_.end(); ++it) {
      if (it->path != path) continue;
      still_cache_bytes_ -= it->image.approx_bytes();
      still_cache_.erase(it);
      break;
    }
    while (!still_cache_.empty() &&
           (still_cache_.size() >= kStillCacheMax || still_cache_bytes_ + bytes > budget)) {
      still_cache_bytes_ -= still_cache_.front().image.approx_bytes();
      still_cache_.erase(still_cache_.begin());
    }
    still_cache_.push_back(cached_still{path, mtime, size, image.share()});
    still_cache_bytes_ += bytes;
  } catch (...) {
    // No room for the entry: the still is simply not cached.
  }
}

void present_lab_mac::prefetch(const std::vector<std::string>& paths_utf8) noexcept {
  const std::uint64_t current = item_counter_.load(std::memory_order_acquire);
  {
    std::lock_guard lock(prefetch_mutex_);
    if (loading_item_.load(std::memory_order_acquire) == current) {
      try {
        prefetch_parked_ = paths_utf8;
        prefetch_parked_for_ = current;
      } catch (...) {
      }
      return;
    }
  }
  submit_prefetch(paths_utf8);
}

void present_lab_mac::release_prefetch(std::uint64_t item_id) noexcept {
  loading_item_.compare_exchange_strong(item_id, 0, std::memory_order_acq_rel);
  std::vector<std::string> parked;
  {
    std::lock_guard lock(prefetch_mutex_);
    if (prefetch_parked_for_ != item_id) return;
    parked.swap(prefetch_parked_);
    prefetch_parked_for_ = 0;
  }
  submit_prefetch(parked);
}

void present_lab_mac::submit_prefetch(const std::vector<std::string>& paths_utf8) noexcept {
  if (!options_.jobs) return;
  void* mtl_device = device_.native_device();
  for (const std::string& path : paths_utf8) {
    if (!cacheable_still(path) || cache_has(path)) continue;
    // Current generation: queued behind the open that bumped it (FIFO), and
    // abandoned by the next navigation, as Windows' neighbour decodes are.
    options_.jobs->submit([this, path, mtl_device](const job_context& ctx) -> status {
      std::int64_t mtime = 0;
      std::uint64_t size = 0;
      if (!stat_stamp(path, &mtime, &size)) return status::io;
      auto bytes = io::read_all(path);
      if (!bytes) return bytes.error();
      if (ctx.cancelled()) return status::cancelled;
      // One LibRaw thread: the item on screen keeps the cores (Windows does the same).
      auto decoded = image::decode_bytes_mac(bytes.value(), &ctx, 1);
      if (!decoded) return decoded.error();
      if (ctx.cancelled()) return status::cancelled;
      auto uploaded = image::upload(mtl_device, decoded.value(), &ctx);
      if (!uploaded) return uploaded.error();
      cache_put(path, mtime, size, uploaded.value());
      return status::ok;
    });
  }
}

// docs/design/20 "Compare": the before of an Enhance result's split. The still
// cache's entry when it holds this file at its current stamp (the source is
// usually the photo just left), else a decode on the pool like a neighbour's,
// at the current view generation. The render thread takes it by exchange.
std::uint64_t present_lab_mac::load_side_still(std::string path_utf8) noexcept {
  const std::uint64_t token = side_counter_.fetch_add(1, std::memory_order_relaxed) + 1;
  if (path_utf8.empty() || !options_.jobs) return token;
  void* mtl_device = device_.native_device();
  options_.jobs->submit([this, path = std::move(path_utf8), mtl_device, token](const job_context& ctx) -> status {
    std::int64_t mtime = 0;
    std::uint64_t size = 0;
    if (!stat_stamp(path, &mtime, &size)) return status::io;
    side_still_mac* side = nullptr;
    {
      std::lock_guard lock(still_cache_mutex_);
      for (const cached_still& c : still_cache_) {
        if (c.path != path || c.mtime != mtime || c.size != size) continue;
        side = new (std::nothrow) side_still_mac{c.image.share(), token};
        break;
      }
    }
    if (!side) {
      auto bytes = io::read_all(path);
      if (!bytes) return bytes.error();
      if (ctx.cancelled()) return status::cancelled;
      auto decoded = image::decode_bytes_mac(bytes.value(), &ctx, 0);
      if (!decoded) return decoded.error();
      if (ctx.cancelled()) return status::cancelled;
      auto uploaded = image::upload(mtl_device, decoded.value(), &ctx);
      if (!uploaded) return uploaded.error();
      if (cacheable_still(path)) cache_put(path, mtime, size, uploaded.value());
      side = new (std::nothrow) side_still_mac{std::move(uploaded).value(), token};
    }
    if (!side) return status::out_of_memory;
    if (ctx.cancelled()) {
      delete side;
      return status::cancelled;
    }
    delete pending_side_.exchange(side, std::memory_order_acq_rel);
    wake();
    return status::ok;
  });
  return token;
}

std::uint64_t present_lab_mac::load_survey(std::vector<std::string> paths, std::uint32_t cell_edge) noexcept {
  const std::uint64_t token = survey_counter_.fetch_add(1, std::memory_order_relaxed) + 1;
  survey_live_.store(token, std::memory_order_release);
  {
    std::lock_guard lock(survey_mutex_);
    survey_ready_.clear();
  }
  if (paths.empty() || !options_.jobs) return token;
  cell_edge = std::clamp<std::uint32_t>(cell_edge, image::kThumbLongEdge, 4096);
  void* mtl_device = device_.native_device();
  for (std::uint32_t slot = 0; slot < paths.size() && slot < 9; ++slot) {
    std::string path = std::move(paths[slot]);
    if (path.empty()) continue;
    try {
      (void)options_.jobs->submit_front(
          background_generation,
          [this, path = std::move(path), token, slot, cell_edge, mtl_device](const job_context& ctx) -> status {
            const auto live = [&] { return survey_live_.load(std::memory_order_acquire) == token; };
            if (!live()) return status::cancelled;
            std::int64_t mtime = 0;
            std::uint64_t size = 0;
            if (!stat_stamp(path, &mtime, &size)) return status::io;
            // Resident in the still cache: that texture, shared, and done.
            {
              std::lock_guard lock(still_cache_mutex_);
              for (const cached_still& c : still_cache_) {
                if (c.path != path || c.mtime != mtime || c.size != size) continue;
                post_survey({std::make_unique<image::gpu_image_mac>(c.image.share()), token, slot, true});
                return status::ok;
              }
            }
            // Its JPEG-512 from the gallery's cache first: a cell is never blank long.
            if (options_.clip_thumb) {
              const std::string jpeg = options_.clip_thumb(path, mtime, size, -1);
              if (!jpeg.empty()) {
                if (auto bytes = io::read_all(jpeg)) {
                  if (auto decoded = image::decode_bytes_mac(bytes.value(), &ctx, 1)) {
                    if (auto up = image::upload(mtl_device, decoded.value(), &ctx); up && live()) {
                      post_survey({std::make_unique<image::gpu_image_mac>(std::move(up).value()), token, slot, false});
                    }
                  }
                }
              }
            }
            if (!live()) return status::cancelled;
            // Then the cell's own size: a RAW's embedded preview, a JPEG at the
            // coarsest DCT scale that still covers the cell.
            auto bytes = io::read_all(path);
            if (!bytes) return bytes.error();
            if (!live()) return status::cancelled;
            auto px = image::make_thumb_rgba(bytes.value(), cell_edge, &ctx);
            if (!px) return px.error();
            if (!live()) return status::cancelled;
            image::display_image cpu;
            cpu.width = px.value().width;
            cpu.height = px.value().height;
            cpu.rgba = std::move(px.value().rgba);
            auto up = image::upload(mtl_device, cpu, &ctx);
            if (!up) return up.error();
            post_survey({std::make_unique<image::gpu_image_mac>(std::move(up).value()), token, slot, true});
            return status::ok;
          });
    } catch (...) {
      // No memory for the job: the cell stays empty.
    }
  }
  return token;
}

void present_lab_mac::post_survey(survey_post p) noexcept {
  if (!p.image || survey_live_.load(std::memory_order_acquire) != p.token) return;
  try {
    std::lock_guard lock(survey_mutex_);
    survey_ready_.push_back(std::move(p));
  } catch (...) {
    return;
  }
  wake();
}

bool present_lab_mac::take_survey(const input_snapshot& snapshot) noexcept {
  bool changed = false;
  if (snapshot.survey_token != survey_token_ || (!snapshot.survey && survey_cells_[0])) {
    for (auto& c : survey_cells_) c.reset();
    survey_full_.fill(false);
    survey_token_ = snapshot.survey_token;
    changed = true;
  }
  std::vector<survey_post> landed;
  {
    std::lock_guard lock(survey_mutex_);
    landed.swap(survey_ready_);
  }
  for (survey_post& p : landed) {
    if (!snapshot.survey || p.token != survey_token_ || p.slot >= survey_cells_.size()) continue;
    // A thumbnail never replaces a full picture already in its cell.
    if (survey_cells_[p.slot] && survey_full_[p.slot] && !p.full) continue;
    survey_cells_[p.slot] = std::move(p.image);
    survey_full_[p.slot] = p.full;
    changed = true;
  }
  return changed;
}

// The focused cell is the item the host keeps current, so until its own
// texture lands the one on screen stands in.
const image::gpu_image_mac* present_lab_mac::survey_cell_image(const input_snapshot& snapshot, int i) const noexcept {
  if (i < 0 || i >= static_cast<int>(survey_cells_.size())) return nullptr;
  const auto& c = survey_cells_[static_cast<std::size_t>(i)];
  if (c && c->texture) return c.get();
  if (i == snapshot.survey_focus && current_image_ && current_image_->texture) return current_image_.get();
  return nullptr;
}

bool present_lab_mac::take_side_still() noexcept {
  side_still_mac* p = pending_side_.exchange(nullptr, std::memory_order_acq_rel);
  if (!p) return false;
  side_.reset(p);
  return true;
}

bool present_lab_mac::before_changed(const input_snapshot& s) noexcept {
  before_seen now;
  now.mode = s.before_after;
  now.layout = s.before_layout;
  now.whole = s.before_whole;
  now.hot = s.before_hot;
  now.split = s.before_split;
  now.token = s.before_token;
  for (int i = 0; i < 4; ++i) now.rect[i] = s.before_rect[i];
  const bool same = now.mode == seen_before_.mode && now.layout == seen_before_.layout &&
                    now.whole == seen_before_.whole && now.hot == seen_before_.hot &&
                    now.split == seen_before_.split && now.token == seen_before_.token &&
                    std::equal(std::begin(now.rect), std::end(now.rect), std::begin(seen_before_.rect));
  seen_before_ = now;
  return !same;
}

compare_frame present_lab_mac::before_frame(const input_snapshot& s) const noexcept {
  if (s.before_after == 0 || !current_image_ || video_frame_ || anim_frame_ || s.blackout ||
      compare_split_.valid || s.edit[0].crop_overlay) {
    return {};
  }
  if (s.before_after == 2 && (!side_ || side_->token != s.before_token || !side_->image.valid())) return {};
  float pw = 0.0f, ph = 0.0f;
  if (!picture_size(&pw, &ph)) return {};
  const float vx = canvas_origin_x(s);
  const float vy = static_cast<float>(s.chrome_height_px);
  const float vw = usable_window_w(s);
  const float vh = usable_window_h(s);
  const float z = camera_.zoom();
  const float cx = vx + vw * 0.5f - camera_.pan_x() * z;
  const float cy = vy + vh * 0.5f - camera_.pan_y() * z;
  return compare_frame_of(vx, vy, vw, vh, cx, cy, cx + pw * z, cy + ph * z,
                          s.before_whole ? 1.0f : s.before_split);
}

// [any-thread]. Runs on the job pool: reads and decodes a file, then uploads
// an immutable MTLTexture. Never on the render thread (rule 1, CLAUDE.md /
// docs/design/02) -- device_.native_device() is safe to use from any thread. The
// file read is a plain blocking std::ifstream on the worker rather than
// io/file.h's async path: this is one folder-navigation stop, not the
// directory scan itself (folder_model_mac already uses io/file.h for that).
//
// Called only from open_item(), which has already bumped job_system's view
// generation, so `ctx` carries that new generation. If a newer open_item()
// call bumps it again before this finishes -- the user arrowed past this
// item before it loaded -- ctx.cancelled() catches it below and the result
// is discarded instead of clobbering the newer selection.
void present_lab_mac::submit_image_load(std::string path_utf8, std::uint64_t item_id,
                                        std::uint32_t page, std::int64_t mtime_unix,
                                        std::uint64_t size) noexcept {
  if (path_utf8.empty() || !options_.jobs) return;

  void* mtl_device = device_.native_device();
  std::atomic<image::gpu_image_mac*>* pending = &pending_image_;
  // PR 11 (docs/design/13): the decode carries the id of the call that opened it, so a
  // crash in it names that call in its mv_decode_N slot (Windows: the ABI).
  const std::uint64_t cid = *crash_context::last_call_address();

  options_.jobs->submit(
      [this, path = std::move(path_utf8), mtl_device, pending, item_id, page, mtime_unix,
       stamp_size = size, cid](const job_context& ctx) -> status {
        const crash_context::correlation_scope correlation(cid);
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return status::io;
        // One sized read: a byte-at-a-time istreambuf_iterator copy of a
        // 40 MB RAW cost over a second before decoding even started.
        const std::streamoff size = f.tellg();
        if (size <= 0) return status::io;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(bytes.data()), size)) return status::io;

        // Rule 3: first pixel is never the full decode. A JPEG's DCT 1/4, a
        // RAW's embedded JPEG or a HEIC's thumbnail item goes up first; the full decode then replaces it
        // as a refinement of the same item (item_id), keeping the view.
        const double t_start = monotonic_seconds();
        // A page past the first: the file's preview would be page 0. Its own
        // first pixel is the page sidebar's thumbnail when one is cached
        // (issue #429), a lookup and a small JPEG decode; else none.
        if (page != 0) {
          if (publish_page_thumb(path, mtime_unix, stamp_size, page, item_id, mtl_device, ctx) ==
              status::cancelled) {
            return status::cancelled;
          }
        } else if (auto preview = image::decode_first_pixel(bytes, &ctx)) {
          if (ctx.cancelled()) return status::cancelled;
          if (auto up = image::upload(mtl_device, preview.value(), &ctx)) {
            auto* first = new image::gpu_image_mac(std::move(up).value());
            first->item_id = item_id;
            first->preview = true;
            delete pending->exchange(first);
            // The render thread parks when idle (0 % GPU on a still); a load
            // that outlasts the post-navigation activity window would
            // otherwise sit in `pending` until the next input.
            wake();
            MV_LOG_INFO("open: preview %ux%u ready in %.0f ms", preview.value().width,
                        preview.value().height, (monotonic_seconds() - t_start) * 1000.0);
          } else if (up.error() == status::cancelled) {
            return status::cancelled;
          } else {
            MV_LOG_WARN("open: preview upload failed (%s)", status_name(up.error()));
          }
        } else if (preview.error() == status::cancelled) {
          return status::cancelled;
        } else {
          // Expected for formats with no cheap first pixel (PNG, HEIC, ...).
        }

        auto decoded = image::decode_bytes_mac(bytes, &ctx, 0, page);
        if (!decoded) {
          if (decoded.error() != status::cancelled)
            MV_LOG_WARN("open: decode failed (%s)", status_name(decoded.error()));
          return decoded.error();
        }
        auto uploaded = image::upload(mtl_device, decoded.value(), &ctx);
        if (!uploaded) return uploaded.error();
        MV_LOG_INFO("open: full %ux%u ready in %.0f ms", decoded.value().width,
                    decoded.value().height, (monotonic_seconds() - t_start) * 1000.0);

        if (ctx.cancelled()) return status::cancelled;
        pages_count_.store(decoded.value().page_count, std::memory_order_release);
        pages_item_.store(item_id, std::memory_order_release);
        if (options_.page_count_known) {
          options_.page_count_known(item_id, decoded.value().page_count);
        }

        if (page == 0 && cacheable_still(path)) {
          std::int64_t mtime = 0;
          std::uint64_t size = 0;
          if (stat_stamp(path, &mtime, &size)) cache_put(path, mtime, size, uploaded.value());
        }
        auto* img = new image::gpu_image_mac(std::move(uploaded).value());
        img->item_id = item_id;
        image::gpu_image_mac* old = pending->exchange(img);
        delete old;  // a load superseded before the render thread took it over
        wake();
        // The full image is up: its neighbours may have the cores now. Still
        // the current generation, so a navigation since abandons them.
        release_prefetch(item_id);

        // Animated GIF/APNG/WebP (docs/design/04, folded into PR 18): frame 0 is
        // already up via the still path above (rule 3); if the file turns out
        // to have more frames, start the feed for frame 1 onward. `bytes` is
        // free to move now -- nothing above referenced it after decode_bytes_mac.
        // A still (one-frame WebP, PNG without acTL) is refused by
        // open_animation; a one-frame GIF is found out by the feed itself.
        const auto family = codec::probe(bytes);
        if (this->anim_session_ &&
            (family == codec::format_family::gif || family == codec::format_family::webp ||
             family == codec::format_family::png)) {
          auto shared = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
          if (auto opened = codec::open_animation(std::move(shared))) {
            this->anim_session_->publish(std::move(opened).value(), ctx.gen());
            wake();
          }
        }
        return status::ok;
      });
}

// PR 19. open_media() blocks on I/O and probing, so it runs here on a worker;
// the render thread only ever sees the finished media_source. A clip the user
// navigated away from before it opened is closed here, never posted.
void present_lab_mac::submit_video_open(std::string path_utf8, std::uint64_t item_id,
                                        std::int64_t moment_ms) noexcept {
  if (path_utf8.empty() || !options_.jobs) return;
  void* mtl_device = device_.native_device();
  video_opening_.store(item_id, std::memory_order_release);
  wake();  // present at vblank while it loads (present_request::video_loading)

  options_.jobs->submit(
      [this, path = std::move(path_utf8), mtl_device, item_id, moment_ms](const job_context& ctx) -> status {
        const double t0 = monotonic_seconds();
        auto opened = player::open_media(path.c_str(), mtl_device);
        std::uint64_t expected = item_id;
        video_opening_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
        if (!opened) {
          MV_LOG_WARN("open: video open failed (%s)", status_name(opened.error()));
          wake();
          return opened.error();
        }
        if (ctx.cancelled()) {
          player::close_media(opened.value());
          return status::cancelled;
        }
        MV_LOG_INFO("open: video ready in %.0f ms", (monotonic_seconds() - t0) * 1000.0);
        auto* pm = new pending_media{opened.value(), item_id, moment_ms};
        if (pending_media* old = pending_media_.exchange(pm)) {
          player::close_media(old->source);  // a clip superseded before it was shown
          delete old;
        }
        wake();
        return status::ok;
      });
}

// Issue #429: page `page`'s cached sidebar thumbnail up as the first pixel of a
// page turn, inside the page's own load job (so the full page, which follows
// in the same job, can never be overtaken by it). Anything missing is quiet.
status present_lab_mac::publish_page_thumb(const std::string& path, std::int64_t mtime_unix,
                                           std::uint64_t size, std::uint32_t page,
                                           std::uint64_t item_id, void* mtl_device,
                                           const job_context& ctx) noexcept {
  if (!options_.page_thumb || mtime_unix == kNoStamp) return status::ok;
  const std::string jpeg = options_.page_thumb(path, mtime_unix, size, page);
  if (jpeg.empty()) return status::ok;
  std::ifstream f(jpeg, std::ios::binary | std::ios::ate);
  if (!f) return status::ok;
  const std::streamoff bytes_size = f.tellg();
  if (bytes_size <= 0) return status::ok;
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(bytes_size));
  f.seekg(0);
  if (!f.read(reinterpret_cast<char*>(bytes.data()), bytes_size)) return status::ok;
  if (ctx.cancelled()) return status::cancelled;
  auto decoded = image::decode_bytes_mac(bytes, &ctx);
  if (!decoded) return decoded.error() == status::cancelled ? status::cancelled : status::ok;
  auto uploaded = image::upload(mtl_device, decoded.value(), &ctx);
  if (!uploaded) return uploaded.error() == status::cancelled ? status::cancelled : status::ok;
  if (ctx.cancelled()) return status::cancelled;
  auto* img = new image::gpu_image_mac(std::move(uploaded).value());
  img->item_id = item_id;
  img->preview = true;
  delete pending_image_.exchange(img);
  wake();
  return status::ok;
}

// A lookup and a 512-px JPEG decode on a worker, at the view generation
// open_item() just set: navigating on abandons it like any open.
void present_lab_mac::submit_clip_placeholder(std::string path_utf8, std::int64_t mtime_unix,
                                              std::uint64_t size, std::int64_t moment_ms,
                                              std::uint64_t item_id) noexcept {
  if (!options_.jobs || !options_.clip_thumb) return;
  void* mtl_device = device_.native_device();
  options_.jobs->submit(
      [this, path = std::move(path_utf8), mtime_unix, size, moment_ms, item_id,
       mtl_device](const job_context& ctx) -> status {
        const std::string jpeg = options_.clip_thumb(path, mtime_unix, size, moment_ms);
        if (jpeg.empty()) return status::ok;  // nothing cached: the sought frame is first
        if (ctx.cancelled()) return status::cancelled;
        std::ifstream f(jpeg, std::ios::binary | std::ios::ate);
        if (!f) return status::ok;
        const std::streamoff bytes_size = f.tellg();
        if (bytes_size <= 0) return status::ok;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(bytes_size));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(bytes.data()), bytes_size)) return status::ok;
        auto decoded = image::decode_bytes_mac(bytes, &ctx);
        if (!decoded) return decoded.error() == status::cancelled ? status::cancelled : status::ok;
        auto uploaded = image::upload(mtl_device, decoded.value(), &ctx);
        if (!uploaded) return uploaded.error() == status::cancelled ? status::cancelled : status::ok;
        if (ctx.cancelled()) return status::cancelled;
        auto* img = new image::gpu_image_mac(std::move(uploaded).value());
        img->item_id = item_id;
        img->preview = true;
        delete pending_image_.exchange(img);
        wake();
        return status::ok;
      });
}

void present_lab_mac::update_video_status() noexcept {
  if (!media_) {
    vs_active_.store(false, std::memory_order_release);
    return;
  }
  static constexpr int kRateX100[] = {25, 50, 100, 150, 200, 400};
  {
    const player::time_ns pos = media_->position_ns();
    vs_pos_ms_.store(pos / 1'000'000, std::memory_order_relaxed);
    vs_pos_ns_.store(pos, std::memory_order_relaxed);
  }
  vs_dur_ms_.store(media_->info().duration_ns / 1'000'000, std::memory_order_relaxed);
  vs_playing_.store(media_->state() == player::play_state::playing, std::memory_order_relaxed);
  vs_muted_.store(video_muted_, std::memory_order_relaxed);
  vs_rate_x100_.store(kRateX100[std::clamp(speed_rung_, 0, 5)], std::memory_order_relaxed);
  vs_volume_.store(video_volume_, std::memory_order_relaxed);
  vs_item_.store(media_item_, std::memory_order_relaxed);
  vs_active_.store(true, std::memory_order_release);
}

bool present_lab_mac::apply_compare_split(input_snapshot& snapshot,
                                          std::uint32_t host_chrome_left) noexcept {
  snapshot.chrome_left_px = host_chrome_left;
  compare_split split;
  // Stills only, as on Windows: a clip, crop mode and a blackout stay one-up.
  const bool still = current_image_ && !video_frame_;
  if (snapshot.compare && still && !snapshot.blackout && !snapshot.edit[0].crop_overlay) {
    split = split_compare(canvas_origin_x(snapshot), usable_window_w(snapshot), snapshot.dpi_scale);
    if (split.valid) snapshot.chrome_left_px = static_cast<std::uint32_t>(split.right_x);
  }
  const bool changed = split.valid != compare_split_.valid ||
                       (split.valid && (split.right_x != compare_split_.right_x ||
                                        split.right_w != compare_split_.right_w));
  compare_split_ = split;
  if (!changed) return false;
  if (float pw = 0, ph = 0; picture_size(&pw, &ph)) {
    // A fitted (or filled) view stays fitted in its new frame at once, as a
    // resize does; a zoomed one keeps its zoom and pan.
    if (camera_.fit_mode()) {
      camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), /*immediate=*/true);
    } else if (camera_.fill_mode()) {
      camera_.fill(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), /*immediate=*/true);
    }
  }
  return true;
}

edit::clip::frame_geometry present_lab_mac::video_geometry() const noexcept {
  if (!video_frame_) return {};
  return edit::clip::geometry_of(video_frame_->width, video_frame_->height,
                                 static_cast<int>(video_frame_->rotation & 3u) * 90, video_look_);
}

bool present_lab_mac::apply_video_look(const input_snapshot& snapshot) noexcept {
  const edit::clip::look l = canvas_look_of(snapshot);
  if (l == video_look_) return false;
  const bool geometry = l.turns != video_look_.turns || l.crop != video_look_.crop;
  video_look_ = l;
  video_light_ = edit::uniforms_of(l.light);
  if (float pw = 0, ph = 0; geometry && video_frame_ && picture_size(&pw, &ph)) {
    // A fitted (or filled) clip stays fitted as it turns or its crop changes.
    if (camera_.fit_mode()) {
      camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), /*immediate=*/true);
    } else if (camera_.fill_mode()) {
      camera_.fill(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), /*immediate=*/true);
    }
  }
  return true;
}

bool present_lab_mac::picture_size(float* w, float* h) const noexcept {
  if (video_frame_) {
    // The picture as displayed: a clip with a 90 / 270 degree matrix is
    // coded landscape and shown portrait (video_source.h rotation).
    // The Video Editor's look turns, mirrors and crops it further.
    const edit::clip::frame_geometry g = video_geometry();
    *w = static_cast<float>(g.out_w);
    *h = static_cast<float>(g.out_h);
    return true;
  }
  if (current_image_) {
    // PR 10: the camera frames the *edited* picture (a quarter turn swaps it,
    // a crop shrinks it).
    const edit::placement p = place_image(*current_image_);
    *w = static_cast<float>(p.cropped.w);
    *h = static_cast<float>(p.cropped.h);
    return true;
  }
  return false;
}

const edit_view* present_lab_mac::edit_for(std::uint64_t item) const noexcept {
  return match_edit(edit_slots_, item, 0);
}

edit::placement present_lab_mac::place_image(const image::gpu_image_mac& img) const noexcept {
  return place_through(edit_for(img.item_id), img.width, img.height);
}

// Crop mode (docs/design/16): the frame outside the draft rect is dimmed, the rect
// has a border and thirds. ImGui draws in the same present as the picture.
void present_lab_mac::draw_crop_overlay(const input_snapshot& snapshot) noexcept {
  if (!current_image_ || video_frame_) return;
  const edit_view* v = edit_for(current_image_->item_id);
  // docs/plans/edit-refresh.md S3: the canvas tools (tool_overlay.h).
  if (v && tool_overlay_wanted(*v)) {
    float pw = 0.0f, ph = 0.0f;
    if (!picture_size(&pw, &ph)) return;
    const float win_w = usable_window_w(snapshot), win_h = usable_window_h(snapshot);
    const float origin_x = canvas_origin_x(snapshot);
    const float origin_y = static_cast<float>(snapshot.chrome_height_px);
    const float zoom = camera_.zoom();
    // S4a: the brush's tint, when it was built for this view.
    ImTextureID mask = 0;
    if (brush_mask_ && brush_mask_->image.valid() && brush_mask_->item == v->item &&
        brush_mask_->epoch == v->brush_mask_epoch) {
      mask = static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(brush_mask_->image.texture));
    }
    draw_tool_overlay(*v, pw, ph, zoom, snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f,
                      snapshot.home.accent, steady_ms(), mask,
                      [&](float ix, float iy) {
                        return ImVec2(origin_x + win_w * 0.5f + (ix - camera_.pan_x()) * zoom,
                                      origin_y + win_h * 0.5f + (iy - camera_.pan_y()) * zoom);
                      },
                      ImVec4(origin_x, origin_y, origin_x + win_w, origin_y + win_h), snapshot.reduce_motion);
    return;
  }
  if (!v || !v->crop_overlay) return;
  float pw = 0.0f, ph = 0.0f;
  if (!picture_size(&pw, &ph)) return;
  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
  const float win_w = usable_window_w(snapshot);
  const float win_h = usable_window_h(snapshot);
  const float origin_x = canvas_origin_x(snapshot);
  const float origin_y = static_cast<float>(snapshot.chrome_height_px);
  const float zoom = camera_.zoom();
  const auto to_screen = [&](float ix, float iy) {
    return ImVec2(origin_x + win_w * 0.5f + (ix - camera_.pan_x()) * zoom,
                  origin_y + win_h * 0.5f + (iy - camera_.pan_y()) * zoom);
  };
  const ImVec2 f0 = to_screen(0.0f, 0.0f);
  const ImVec2 f1 = to_screen(pw, ph);
  const ImVec2 a = to_screen(v->overlay[0] * pw, v->overlay[1] * ph);
  const ImVec2 b = to_screen((v->overlay[0] + v->overlay[2]) * pw, (v->overlay[1] + v->overlay[3]) * ph);
  ImDrawList* fg = ImGui::GetForegroundDrawList();
  const ImU32 shade = IM_COL32(0, 0, 0, 140);
  fg->AddRectFilled(f0, ImVec2(f1.x, a.y), shade);
  fg->AddRectFilled(ImVec2(f0.x, b.y), f1, shade);
  fg->AddRectFilled(ImVec2(f0.x, a.y), ImVec2(a.x, b.y), shade);
  fg->AddRectFilled(ImVec2(b.x, a.y), ImVec2(f1.x, b.y), shade);
  const ImU32 line = IM_COL32(255, 255, 255, 110);
  for (int i = 1; i < 3; ++i) {
    const float x = a.x + (b.x - a.x) * static_cast<float>(i) / 3.0f;
    const float y = a.y + (b.y - a.y) * static_cast<float>(i) / 3.0f;
    fg->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), line, scale);
    fg->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), line, scale);
  }
  fg->AddRect(a, b, IM_COL32(255, 255, 255, 235), 0.0f, 0, 1.5f * scale);
  // docs/design/20 Behaviour 4: handles at the corners and the middles of the
  // edges, as Extend's frame draws them (a drag there resizes, inside moves).
  {
    const float k = 4.0f * scale;
    const float mx = (a.x + b.x) * 0.5f, my = (a.y + b.y) * 0.5f;
    for (const ImVec2 c : {a, ImVec2(mx, a.y), ImVec2(b.x, a.y), ImVec2(b.x, my), b, ImVec2(mx, b.y),
                           ImVec2(a.x, b.y), ImVec2(a.x, my)}) {
      fg->AddRectFilled(ImVec2(c.x - k - scale, c.y - k - scale), ImVec2(c.x + k + scale, c.y + k + scale),
                        IM_COL32(0, 0, 0, 170));
      fg->AddRectFilled(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), IM_COL32(255, 255, 255, 235));
    }
  }
  char label[96];
  std::snprintf(label, sizeof(label), "%u x %u   %+.1f\xC2\xB0   Enter apply   Esc cancel",
                static_cast<unsigned>(std::lround(v->overlay[2] * pw)),
                static_cast<unsigned>(std::lround(v->overlay[3] * ph)),
                static_cast<double>(v->straighten));
  const float fs = 16.0f * scale;
  fg->AddText(ImGui::GetFont(), fs, ImVec2(a.x + scale, a.y - fs - 4.0f * scale + scale),
              IM_COL32(0, 0, 0, 200), label);
  fg->AddText(ImGui::GetFont(), fs, ImVec2(a.x, a.y - fs - 4.0f * scale),
              IM_COL32(235, 235, 240, 255), label);
}

void present_lab_mac::retire_media() noexcept {
  player::media_source* m = media_;
  if (m) {
    for (auto*& f : retired_frames_) {
      if (f) m->release_frame(f);
      f = nullptr;
    }
    if (video_frame_) m->release_frame(video_frame_);
  }
  video_frame_ = nullptr;
  media_ = nullptr;
  media_item_ = 0;
  media_fitted_ = false;
  if (!m) return;
  // close_media() stops and joins the demux/decode/audio threads: never on the
  // render thread (rule 1). The shared_ptr's deleter is what guarantees the
  // close runs exactly once even if the job is dropped by a shutdown.
  auto holder = std::shared_ptr<player::media_source>(
      m, [](player::media_source* p) { player::close_media(p); });
  if (!options_.jobs ||
      options_.jobs->submit_at(background_generation,
                               [holder](const job_context&) -> status { return status::ok; }) ==
          invalid_job) {
    holder.reset();  // pool gone (shutting down): close here, we are exiting
  }
}

// Latched transport from the UI thread (docs/design/16 "Video"). Space/,/. are
// shared between a real clip and an animated still (key_router.cpp maps both
// item_kind::clip and item_kind::animation to mode::video on Windows for the
// same reason); everything else here only ever applies to a clip. Returns
// true when it changed what should be on screen, so the caller redraws.
void present_lab_mac::apply_sound_envelope(bool force) noexcept {
  const std::uint32_t seq = envelope_seq_.load(std::memory_order_acquire);
  if (!media_ || (!force && seq == seen_envelope_)) return;
  // try_lock: the render thread never waits on the UI thread; a miss is
  // picked up on the next frame.
  std::unique_lock lock(envelope_mu_, std::try_to_lock);
  if (!lock.owns_lock()) return;
  media_->set_sound_envelope(envelope_);
  seen_envelope_ = seq;
}

bool present_lab_mac::apply_playback_input(const input_snapshot& s) noexcept {
  static constexpr double kLadder[] = {0.25, 0.5, 1.0, 1.5, 2.0, 4.0};
  constexpr int kRungs = 6;

  // Navigation retires the previous item's animation feed exactly the way it
  // already retires a superseded still/clip load: compare against the live
  // job_system generation, same signal open_item()'s bump_generation() drives
  // everywhere else (docs/design/02).
  const std::uint32_t live_gen =
      options_.jobs ? options_.jobs->current_generation() : anim_generation_;
  if (live_gen != anim_generation_) {
    if (anim_session_) anim_session_->retire(live_gen);
    anim_generation_ = live_gen;
    anim_frame_.reset();
    anim_schedule_.reset();
    anim_finished_ = false;
    anim_seeking_ = false;
  }
  const bool anim_open = current_image_ && !video_frame_ && anim_session_ &&
                         anim_session_->open(anim_generation_);
  const auto now_ms = static_cast<std::uint64_t>(monotonic_seconds() * 1000.0);
  // A frame more than two refreshes late restarts the cadence (and counts as
  // late), the same slack the D3D11 lab gives itself.
  const auto slack_ms =
      static_cast<std::uint32_t>(layer_.refresh_interval_seconds() * 2000.0) + 1;

  bool changed = false;
  if (s.anim_toggle_seq != seen_anim_toggle_) {
    seen_anim_toggle_ = s.anim_toggle_seq;
    if (anim_open) {
      if (anim_finished_) {
        // Space on a played-out animation plays it again from the start.
        anim_session_->seek(0);
        anim_schedule_.reset();
        anim_finished_ = false;
      } else if (anim_schedule_.paused()) {
        anim_schedule_.resume(now_ms);
      } else {
        anim_schedule_.pause(now_ms);
      }
      changed = true;
    } else if (media_) {
      if (media_->state() == player::play_state::playing) media_->pause();
      else media_->play();
      hold_.user_transport();
      changed = true;
    }
  }
  if (s.anim_steps != seen_anim_steps_) {
    const std::int64_t d = s.anim_steps - seen_anim_steps_;
    seen_anim_steps_ = s.anim_steps;
    if (anim_open) {
      anim_schedule_.pause(now_ms);
      if (d < 0) {
        anim_session_->seek(anim_index_ > 0 ? anim_index_ - 1 : 0);
      } else if (anim_finished_) {
        anim_session_->seek(0);
      }
      anim_finished_ = false;
      anim_seeking_ = true;
      changed = true;
    } else if (media_) {
      const int n = static_cast<int>(std::min<std::int64_t>(std::llabs(d), 8));
      for (int i = 0; i < n; ++i) media_->step(d > 0 ? 1 : -1);
      changed = true;
    }
  }

  // A ready frame, if one is due. Checked every tick regardless of whether
  // toggle/step just fired, the same as the D3D11 lab: cadence is timer-driven,
  // not input-driven.
  if (anim_open && (anim_seeking_ || anim_schedule_.due(now_ms))) {
    mv::abi::animation_frame<image::gpu_image_mac> frame;
    if (anim_session_->take(anim_generation_, frame)) {
      anim_frame_.reset(frame.texture);
      anim_index_ = frame.index;
      if (anim_seeking_) {
        anim_schedule_.stepped(frame.delay_ms);
        anim_seeking_ = false;
      } else {
        anim_schedule_.shown(frame.delay_ms, now_ms, slack_ms);
      }
      changed = true;
    }
  }
  if (anim_open && !anim_seeking_) anim_finished_ = anim_session_->finished(anim_generation_);
  // Presents while it plays (or while a step is on its way); paused or played
  // out, the canvas idles like any still (docs/design/03 rule 4).
  anim_live_ = anim_open && (anim_seeking_ || (!anim_schedule_.paused() && !anim_finished_));
  anim_active_.store(anim_open, std::memory_order_release);

  if (!media_) {
    // No clip open: consume the video-only edges anyway, so a key pressed
    // before one opens is not replayed onto it later.
    seen_video_skip_ = s.video_skip_ms;
    seen_video_speed_ = s.video_speed_steps;
    seen_video_mute_ = s.video_mute_seq;
    seen_video_volume_ = s.video_volume_steps;
    seen_video_volume_set_ = s.video_volume_set_seq;
    seen_video_seek_ = s.video_seek_seq;
    seen_video_loop_ = s.video_loop_seq;
    return changed;
  }
  if (s.video_skip_ms != seen_video_skip_) {
    const std::int64_t d = s.video_skip_ms - seen_video_skip_;
    seen_video_skip_ = s.video_skip_ms;
    const player::time_ns duration = media_->info().duration_ns;
    player::time_ns target = media_->position_ns() + d * 1'000'000;
    target = std::max<player::time_ns>(0, duration > 0 ? std::min(target, duration - 1) : target);
    media_->seek(target, /*exact=*/true);
    changed = true;
  }
  if (s.video_speed_steps != seen_video_speed_) {
    const int d = s.video_speed_steps - seen_video_speed_;
    seen_video_speed_ = s.video_speed_steps;
    speed_rung_ = std::clamp(speed_rung_ + d, 0, kRungs - 1);
    media_->set_rate(kLadder[speed_rung_]);
    changed = true;
  }
  if (s.video_seek_seq != seen_video_seek_) {
    seen_video_seek_ = s.video_seek_seq;
    const player::time_ns duration = media_->info().duration_ns;
    player::time_ns target = s.video_seek_ns >= 0 ? s.video_seek_ns : s.video_seek_ms * 1'000'000;
    target = std::max<player::time_ns>(0, duration > 0 ? std::min(target, duration - 1) : target);
    // The transport strip seeks in milliseconds (video_seek_ns stays -1). A
    // track click reports the minimum before the time under the pointer;
    // seeking it shows the opening frame (issue #362). Editor and trim set
    // video_seek_ns and are not part of that report.
    // video_seek_seq is consumed above, so a dropped minimum is not applied
    // again on the next tick.
    const bool chrome_scrub = s.video_seek_ns < 0;
    if (!chrome_scrub ||
        !player::scrub_origin_is_spurious(media_->position_ns(), target, s.video_seek_exact)) {
      media_->seek(target, s.video_seek_exact);
      changed = true;
    }
  }
  // PR 13: trim's A-B preview (b < 0 clears), the Windows mv_video_set_loop twin.
  if (s.video_loop_seq != seen_video_loop_) {
    seen_video_loop_ = s.video_loop_seq;
    media_->set_loop(s.video_loop_a_ns, s.video_loop_b_ns);
    changed = true;
  }
  apply_sound_envelope(false);
  if (s.video_mute_seq != seen_video_mute_) {
    if ((s.video_mute_seq - seen_video_mute_) & 1u) {
      video_muted_ = !video_muted_;
      media_->set_muted(video_muted_);
    }
    seen_video_mute_ = s.video_mute_seq;
  }
  if (s.video_volume_steps != seen_video_volume_) {
    const int d = s.video_volume_steps - seen_video_volume_;
    seen_video_volume_ = s.video_volume_steps;
    video_volume_ = std::clamp(video_volume_ + 0.1f * static_cast<float>(d), 0.0f, 1.0f);
    media_->set_volume(video_volume_);
  }
  if (s.video_volume_set_seq != seen_video_volume_set_) {
    seen_video_volume_set_ = s.video_volume_set_seq;
    video_volume_ = std::clamp(s.video_volume_set_value, 0.0f, 1.0f);
    media_->set_volume(video_volume_);
  }
  return changed;
}

std::uint64_t present_lab_mac::open_item(std::string path_utf8, std::int64_t mtime_unix,
                                         std::uint64_t size, std::int64_t moment_ms,
                                         std::uint32_t page) noexcept {
  if (path_utf8.empty() || !options_.jobs) return 0;
  // Abandons whatever the previous open_item() call had in flight (folder
  // navigation is a new view intent) without touching folder_model_mac's own
  // relist/thumb jobs, which stay pinned to background_generation and are
  // never cancelled by this.
  options_.jobs->bump_generation();
  const std::uint64_t item = ++item_counter_;
  if (is_video_name(path_utf8)) {
    clip_item_.store(item, std::memory_order_release);
    // Rule 3 for a clip landing on a moment: its cached thumbnail goes up
    // while the clip opens and decodes forward to the sought frame.
    if (moment_ms >= 0 && mtime_unix != kNoStamp && options_.clip_thumb) {
      submit_clip_placeholder(path_utf8, mtime_unix, size, moment_ms, item);
    }
    submit_video_open(std::move(path_utf8), item, moment_ms);
    return item;
  }
  clip_item_.store(0, std::memory_order_release);
  if (page != 0 || !cacheable_still(path_utf8) ||
      !cache_publish(path_utf8, mtime_unix, size, item)) {
    loading_item_.store(item, std::memory_order_release);
    submit_image_load(std::move(path_utf8), item, page, mtime_unix, size);
  }
  return item;
}

void present_lab_mac::close_item() noexcept {
  if (options_.jobs) options_.jobs->bump_generation();  // abandons a load in flight
  const std::uint64_t item = ++item_counter_;
  clip_item_.store(0, std::memory_order_release);
  loading_item_.store(0, std::memory_order_release);
  video_opening_.store(0, std::memory_order_release);
  cleared_through_.store(item, std::memory_order_release);
  wake();
}

expected present_lab_mac::start(void* nsview, const mac_lab_options& options) noexcept {
  if (!nsview) return err(status::invalid_arg);
  view_ = nsview;
  options_ = options;
  overlay_visible_ = options.overlay_visible;
  animating_ = options.start_animating;
  sweep_mode_ = options.soak_seconds > 0.0;
  if (options.pane_drag_soak) drag_log_.arm();

  running_.store(true, std::memory_order_release);
  render_thread_ = std::thread([this] { render_thread_main(); });
  while (running_.load(std::memory_order_acquire) &&
         start_error_.load(std::memory_order_acquire) == 0 &&
         !ready_.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (start_error_.load(std::memory_order_acquire) != 0) return err(status::internal);
  return {};
}

void present_lab_mac::stop() noexcept {
  running_.store(false, std::memory_order_release);
  wake();
  if (render_thread_.joinable()) render_thread_.join();
}

void present_lab_mac::wake() noexcept {
  // Set the flag under the wait mutex: the idle wait checks it under that
  // mutex, so a store between its check and its block cannot be missed (the
  // idle timeout is an hour; a lost wake left a finished load off screen).
  {
    std::lock_guard lock(g_wait_mutex);
    wake_flag_.store(true, std::memory_order_release);
  }
  g_wait_cv.notify_all();
}

bool present_lab_mac::upload_working(const image::linear_image& img, std::uint64_t item) noexcept {
  if (item == 0 || !img.valid()) return false;
  void* mtl_device = device_.native_device();
  if (!mtl_device) return false;
  auto up = image::upload_linear(mtl_device, img);
  if (!up) return false;
  auto* made = new (std::nothrow) working_texture_mac{};
  if (!made) return false;
  made->image = std::move(up).value();
  made->item = item;
  delete pending_working_.exchange(made);
  wake();
  return true;
}

void present_lab_mac::drop_working() noexcept {
  delete pending_working_.exchange(nullptr);
  drop_working_.store(true, std::memory_order_release);
  wake();
}

bool present_lab_mac::take_working() noexcept {
  bool changed = false;
  if (drop_working_.exchange(false, std::memory_order_acq_rel)) {
    changed = working_ != nullptr;
    working_.reset();
  }
  if (working_texture_mac* w = pending_working_.exchange(nullptr)) {
    working_.reset(w);
    changed = true;
  }
  return changed;
}

bool present_lab_mac::upload_brush_mask(const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height,
                                        std::uint64_t item, std::uint32_t epoch) noexcept {
  if (item == 0 || !rgba) return false;
  void* mtl_device = device_.native_device();
  if (!mtl_device) return false;
  auto up = image::upload_overlay(mtl_device, rgba, width, height);
  if (!up) return false;
  auto* made = new (std::nothrow) brush_mask_texture_mac{};
  if (!made) return false;
  made->image = std::move(up).value();
  made->item = item;
  made->epoch = epoch;
  drop_brush_mask_.store(false, std::memory_order_release);
  delete pending_brush_mask_.exchange(made);
  wake();
  return true;
}

void present_lab_mac::drop_brush_mask() noexcept {
  delete pending_brush_mask_.exchange(nullptr);
  drop_brush_mask_.store(true, std::memory_order_release);
  wake();
}

bool present_lab_mac::take_brush_mask() noexcept {
  bool changed = false;
  if (drop_brush_mask_.exchange(false, std::memory_order_acq_rel)) {
    changed = brush_mask_ != nullptr;
    brush_mask_.reset();
  }
  if (brush_mask_texture_mac* m = pending_brush_mask_.exchange(nullptr)) {
    brush_mask_.reset(m);
    changed = true;
  }
  return changed;
}

// Text in images (docs/design/16): publish where the still is for the host's
// hit-test, then draw the selection the host published, one translucent box per
// line, as Photos tints selected text. No still (a clip, an animation): no map.
void present_lab_mac::draw_text_overlay(const input_snapshot& snapshot) noexcept {
  canvas_map map;
  float pw = 0.0f, ph = 0.0f;
  if (current_image_ && !video_frame_ && !anim_frame_ && picture_size(&pw, &ph) && pw > 0.0f && ph > 0.0f) {
    map.valid = true;
    map.centre_x = canvas_origin_x(snapshot) + usable_window_w(snapshot) * 0.5f;
    map.centre_y = static_cast<float>(snapshot.chrome_height_px) + usable_window_h(snapshot) * 0.5f;
    map.zoom = camera_.zoom();
    map.pan_x = camera_.pan_x();
    map.pan_y = camera_.pan_y();
    map.width = pw;
    map.height = ph;
  }
  {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    still_map_ = map;
  }
  if (!map.valid || snapshot.text.count == 0) return;
  ImDrawList* fg = ImGui::GetForegroundDrawList();
  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
  const float pad = 2.0f * scale;
  const auto to_screen = [&](float u, float v) {
    return ImVec2(map.centre_x + (u * pw - map.pan_x) * map.zoom, map.centre_y + (v * ph - map.pan_y) * map.zoom);
  };
  for (int i = 0; i < snapshot.text.count && i < text_highlight::kMaxRects; ++i) {
    const float* r = snapshot.text.rect[i];
    const ImVec2 a = to_screen(r[0], r[1]);
    const ImVec2 b = to_screen(r[2], r[3]);
    fg->AddRectFilled(ImVec2(a.x - pad, a.y - pad), ImVec2(b.x + pad, b.y + pad), IM_COL32(64, 140, 255, 90),
                      3.0f * scale);
  }
}

// PR 9. Everything here reads `snapshot.meta` (published by the UI thread when
// the selection's metadata arrives) plus the camera; toggling an overlay is one
// more draw in the present that was already going out, never a file read.
void present_lab_mac::draw_photo_overlays(const input_snapshot& snapshot) noexcept {
  if (!snapshot.info_overlay && !snapshot.af_points && !snapshot.eyedropper) return;
  float pw = 0.0f, ph = 0.0f;
  if (!picture_size(&pw, &ph) || pw <= 0.0f || ph <= 0.0f) return;

  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
  const float win_w = usable_window_w(snapshot);
  const float win_h = usable_window_h(snapshot);
  const float origin_x = canvas_origin_x(snapshot);
  const float origin_y = static_cast<float>(snapshot.chrome_height_px);
  const float zoom = camera_.zoom();
  ImDrawList* fg = ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const float fs = 16.0f * scale;
  const float pad = 12.0f * scale;
  const ImU32 text = IM_COL32(230, 230, 235, 255);
  const ImU32 shadow = IM_COL32(0, 0, 0, 200);
  const auto label = [&](float x, float y, const char* s) {
    fg->AddText(font, fs, ImVec2(x + scale, y + scale), shadow, s);
    fg->AddText(font, fs, ImVec2(x, y), text, s);
  };
  // Image pixel <-> screen pixel, the inverse of the blit's own mapping.
  const auto to_screen = [&](float ix, float iy) {
    return ImVec2(origin_x + win_w * 0.5f + (ix - camera_.pan_x()) * zoom,
                  origin_y + win_h * 0.5f + (iy - camera_.pan_y()) * zoom);
  };

  // A toggle that draws nothing looks broken, so say why there is nothing to see.
  float note_y = origin_y + pad;
  const auto note = [&](const char* text_line) {
    label(pad, note_y, text_line);
    note_y += fs * 1.35f;
  };
  // AF quads are in the unedited frame; with an edit they would point at the
  // wrong place, so they wait until the edit is reset (PR 10).
  const edit::placement edited = current_image_ && !video_frame_ ? place_image(*current_image_)
                                                                 : edit::placement{};
  if (snapshot.af_points && snapshot.meta.af_count == 0) {
    note("AF points: none recorded in this file");
  } else if (snapshot.af_points && !edited.map.identity()) {
    note("AF points: hidden while the image is edited");
  }
  if (snapshot.eyedropper) {
    if (video_frame_) note("Eyedropper: stills only");
    else if (!snapshot.mouse_in_client) note("Eyedropper: move the cursor over the image");
  }

  if (snapshot.af_points && edited.map.identity()) {
    for (int i = 0; i < snapshot.meta.af_count && i < meta_overlay::kMaxAf; ++i) {
      const float* q = snapshot.meta.af[i];
      const ImVec2 a = to_screen(q[0] * pw, q[1] * ph);
      const ImVec2 b = to_screen((q[0] + q[2]) * pw, (q[1] + q[3]) * ph);
      const ImU32 col = q[4] > 0.5f ? IM_COL32(80, 255, 120, 255) : IM_COL32(255, 210, 60, 255);
      fg->AddRect(ImVec2(a.x - scale, a.y - scale), ImVec2(b.x + scale, b.y + scale),
                  IM_COL32(0, 0, 0, 200), 0.0f, 0, 3.0f * scale);
      fg->AddRect(a, b, col, 0.0f, 0, 1.5f * scale);
    }
  }

  if (snapshot.info_overlay) {
    // Bottom-left, stacked upward: the item line, then whatever the property
    // model could fill. An empty field simply has no line (docs/design/06).
    const float line_h = fs * 1.35f;
    float y = origin_y + win_h - fs - pad;
    char line[400];
    const int zoom_pct = static_cast<int>(std::lround(zoom * 100.0f));
    if (snapshot.item_count > 0) {
      std::snprintf(line, sizeof(line), "%s  -  %u / %u  -  %ux%u  -  %d %%", snapshot.item_name,
                    snapshot.item_index + 1, snapshot.item_count, static_cast<unsigned>(pw),
                    static_cast<unsigned>(ph), zoom_pct);
    } else {
      std::snprintf(line, sizeof(line), "%ux%u  -  %d %%", static_cast<unsigned>(pw),
                    static_cast<unsigned>(ph), zoom_pct);
    }
    label(pad, y, line);
    for (const char* extra : {snapshot.meta.exposure_line, snapshot.meta.camera_line,
                              snapshot.meta.date_line}) {
      if (!extra[0]) continue;
      y -= line_h;
      label(pad, y, extra);
    }
  }

  std::string copy_text;  // what Cmd+C puts on the clipboard; empty = nothing under the cursor
  if (snapshot.eyedropper && snapshot.mouse_in_client) {
    // One texel, on demand: the source texture is CPU-visible (shared) so this
    // is a 4-byte read, never a download of the picture. Video frames are
    // planar YUV and are not sampled.
    const float ix = camera_.pan_x() + (snapshot.mouse_x - (origin_x + win_w * 0.5f)) / zoom;
    const float iy = camera_.pan_y() + (snapshot.mouse_y - (origin_y + win_h * 0.5f)) / zoom;
    if (current_image_ && !video_frame_ && ix >= 0.0f && iy >= 0.0f && ix < pw && iy < ph) {
      const void* native = anim_frame_ ? anim_frame_->texture : current_image_->texture;
      id<MTLTexture> tex = (__bridge id<MTLTexture>)native;
      const bool readable = tex && tex.storageMode != MTLStorageModePrivate &&
                            (tex.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB ||
                             tex.pixelFormat == MTLPixelFormatRGBA8Unorm);
      if (readable) {
        // Through the edit map (PR 10): output pixel -> source uv -> texel.
        const float ou = ix / pw, ov = iy / ph;
        const float* em = edited.map.m;
        const float su = std::clamp(em[0] * ou + em[1] * ov + em[2], 0.0f, 1.0f);
        const float sv = std::clamp(em[3] * ou + em[4] * ov + em[5], 0.0f, 1.0f);
        const auto tx = static_cast<std::uint32_t>(
            std::min<float>(su * static_cast<float>(tex.width), static_cast<float>(tex.width - 1)));
        const auto ty = static_cast<std::uint32_t>(
            std::min<float>(sv * static_cast<float>(tex.height), static_cast<float>(tex.height - 1)));
        if (!eye_.valid || eye_.texture != native || eye_.x != tx || eye_.y != ty) {
          [tex getBytes:eye_.rgba
                 bytesPerRow:4
                  fromRegion:MTLRegionMake2D(tx, ty, 1, 1)
                 mipmapLevel:0];
          eye_.texture = native;
          eye_.x = tx;
          eye_.y = ty;
          eye_.valid = true;
        }
        char readout[96];
        std::snprintf(readout, sizeof(readout), "#%02X%02X%02X   %u %u %u   x%d y%d", eye_.rgba[0],
                      eye_.rgba[1], eye_.rgba[2], eye_.rgba[0], eye_.rgba[1], eye_.rgba[2],
                      static_cast<int>(ix), static_cast<int>(iy));
        char clip[96];
        std::snprintf(clip, sizeof(clip), "#%02X%02X%02X  rgb(%u, %u, %u)  x%d y%d", eye_.rgba[0],
                      eye_.rgba[1], eye_.rgba[2], eye_.rgba[0], eye_.rgba[1], eye_.rgba[2],
                      static_cast<int>(ix), static_cast<int>(iy));
        copy_text = clip;
        const ImVec2 size = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, readout);
        const float box = fs;
        float x = snapshot.mouse_x + 18.0f * scale;
        float y = snapshot.mouse_y + 18.0f * scale;
        if (x + box + 8.0f * scale + size.x + pad > origin_x + win_w) x = snapshot.mouse_x - (box + 8.0f * scale + size.x + 18.0f * scale);
        if (y + fs + pad > origin_y + win_h) y = snapshot.mouse_y - (fs + 18.0f * scale);
        fg->AddRectFilled(ImVec2(x - 6.0f * scale, y - 4.0f * scale),
                          ImVec2(x + box + 8.0f * scale + size.x + 6.0f * scale, y + fs + 4.0f * scale),
                          IM_COL32(0, 0, 0, 190), 4.0f * scale);
        fg->AddRectFilled(ImVec2(x, y), ImVec2(x + box, y + fs),
                          IM_COL32(eye_.rgba[0], eye_.rgba[1], eye_.rgba[2], 255));
        fg->AddRect(ImVec2(x, y), ImVec2(x + box, y + fs), IM_COL32(255, 255, 255, 220));
        label(x + box + 8.0f * scale, y, readout);
      }
    }
  }
  if (snapshot.eyedropper) {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    eye_text_ = std::move(copy_text);
  }
}

void present_lab_mac::render_thread_main() noexcept {
  pthread_setname_np("mv.render");
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

  @autoreleasepool {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    try_load_font();

    if (auto built = device_.create(); !built) {
      MV_LOG_ERROR("present_lab_mac: device creation failed (%s)", status_name(built.error()));
      exit_code_ = 2;
      start_error_.store(1, std::memory_order_release);
      ImGui::DestroyContext();
      finished_.store(true, std::memory_order_release);
      running_.store(false, std::memory_order_release);
      return;
    }

    NSView* view = (__bridge NSView*)view_;
    const NSSize backing = [view convertSizeToBacking:view.bounds.size];
    const double scale = view.window.backingScaleFactor > 0.0 ? view.window.backingScaleFactor : 1.0;
    const auto bw = static_cast<std::uint32_t>(std::max(1.0, backing.width));
    const auto bh = static_cast<std::uint32_t>(std::max(1.0, backing.height));
    if (auto attached = layer_.attach(view_, device_, bw, bh, scale); !attached) {
      MV_LOG_ERROR("present_lab_mac: layer attach failed (%s)", status_name(attached.error()));
      exit_code_ = 2;
      start_error_.store(1, std::memory_order_release);
      device_.destroy();
      ImGui::DestroyContext();
      finished_.store(true, std::memory_order_release);
      running_.store(false, std::memory_order_release);
      return;
    }

    id<MTLDevice> mtl = (__bridge id<MTLDevice>)device_.native_device();
    ImGui_ImplMetal_Init(mtl);
    imgui_ready_ = true;

    // PR 17: the drawable's own pixel format, matching MvMetalView's
    // makeBackingLayer (main_mac.mm).
    if (auto built = blitter_.create(device_.native_device(),
                                     static_cast<std::uint64_t>(MTLPixelFormatBGRA8Unorm_sRGB));
        !built) {
      MV_LOG_ERROR("present_lab_mac: blitter create failed (%s)", status_name(built.error()));
      exit_code_ = 2;
      start_error_.store(1, std::memory_order_release);
      ImGui_ImplMetal_Shutdown();
      layer_.destroy();
      device_.destroy();
      ImGui::DestroyContext();
      finished_.store(true, std::memory_order_release);
      running_.store(false, std::memory_order_release);
      return;
    }
    if (auto built = video_blitter_.create(device_.native_device(),
                                           static_cast<std::uint64_t>(MTLPixelFormatBGRA8Unorm_sRGB));
        !built) {
      // Not fatal: stills still work; a clip then shows nothing rather than the app dying.
      MV_LOG_ERROR("present_lab_mac: video blitter create failed (%s)", status_name(built.error()));
    }

    // Animated GIF/APNG/WebP feed (docs/design/04). Each frame is colour managed like
    // a still and uploaded top level only (an animation is never mip-mapped),
    // the same recipe abi.cpp's Windows instantiation uses -- this is the same
    // template, just image::gpu_image_mac instead of image::gpu_image.
    {
      void* mtl_device = device_.native_device();
      anim_session_ = std::make_unique<mv::abi::animation_session<image::gpu_image_mac>>(
          [mtl_device](const codec::canvas_frame& frame, const codec::animation_info& info,
                      std::uint32_t generation) -> std::unique_ptr<image::gpu_image_mac> {
            (void)generation;
            codec::raster raster;
            raster.width = info.width;
            raster.height = info.height;
            raster.format = info.format;
            raster.intent = codec::transfer_intent::display_referred;
            raster.rgba = frame.rgba;
            raster.tagged_srgb = info.tagged_srgb;
            result<image::display_image> display = err(status::internal);
            if (info.icc.empty()) {
              display = image::to_display(std::move(raster));
            } else {
              const std::span<const std::uint8_t> icc(info.icc.data(), info.icc.size());
              auto transform = image::display_transform::create(icc);
              if (!transform) return nullptr;  // D6: a broken profile is not untagged sRGB
              display = transform.value()->apply(std::move(raster));
            }
            if (!display) return nullptr;
            auto uploaded = image::upload(mtl_device, display.value());
            if (!uploaded) return nullptr;
            return std::make_unique<image::gpu_image_mac>(std::move(uploaded).value());
          });
    }
    // No longer auto-loads options_.open_path here: MvLabApp now resolves
    // --open (and a bare argv path, and a drop) through folder_model_mac --
    // "a file opens its folder with that file selected" (docs/design/16-commands.md)
    // -- and calls open_item() itself once the async folder listing
    // resolves the selected index. See main_mac.mm's -openEntryPath:.
    ready_.store(true, std::memory_order_release);

    MvMetalLinkTarget* target =
        [[MvMetalLinkTarget alloc] initWithSlot:&g_pending_update cv:&g_wait_cv];
    CAMetalDisplayLink* link =
        [[CAMetalDisplayLink alloc] initWithMetalLayer:(__bridge CAMetalLayer*)layer_.native_layer()];
    const double refresh = layer_.refresh_interval_seconds();
    if (refresh > 0.0) {
      const float fps = static_cast<float>(1.0 / refresh);
      link.preferredFrameRateRange = CAFrameRateRangeMake(fps, fps, fps);
    }
    link.delegate = target;
    [link addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];
    display_link_ = (__bridge_retained void*)link;
    link_target_ = (__bridge_retained void*)target;

    pacer_.begin_session(refresh);

    const double start = monotonic_seconds();
    double last_frame = start;

    while (running_.load(std::memory_order_acquire)) {
      @autoreleasepool {
        // Not const: the compare split (issue #208) docks the previous still on
        // the left of this copy, as PR 29's Edit pane docks on the right.
        input_snapshot snapshot = input_.acquire();
        const std::uint32_t host_chrome_left = snapshot.chrome_left_px;
        edit_slots_[0] = snapshot.edit[0];
        edit_slots_[1] = snapshot.edit[1];
        const double elapsed = monotonic_seconds() - start;
        if (!warmed_up_ && elapsed >= k_warmup_seconds) {
          warmed_up_ = true;
          if (total_presents_ == 0 || !snapshot.window_visible) measurement_valid_ = false;
          pacer_.reset_window();
          measurement_start_seconds_ = monotonic_seconds();
          idle_start_cpu_seconds_ = process_cpu_seconds();
        }
        if (warmed_up_ && options_.soak_seconds > 0.0 &&
            monotonic_seconds() - measurement_start_seconds_ >= options_.soak_seconds) {
          soak_complete_ = true;
          break;
        }
        if (warmed_up_ && !snapshot.window_visible) measurement_valid_ = false;

        const bool input_activity = input_cursor_.consume_activity(snapshot);
        if (input_activity && warmed_up_ && !options_.start_animating) ++idle_stats_.input_events;
        bool redraw = input_activity;
        // Before anything frames the camera: usable_window_w and
        // canvas_origin_x are then the right half while compare is up.
        if (apply_compare_split(snapshot, host_chrome_left)) redraw = true;
        if (apply_video_look(snapshot)) redraw = true;
        if (!seen_home_valid_ || !(snapshot.home == seen_home_)) {
          seen_home_ = snapshot.home;
          seen_home_valid_ = true;
          redraw = true;
        }

        if (snapshot.toggle_overlay_seq != seen_overlay_seq_) {
          if ((snapshot.toggle_overlay_seq - seen_overlay_seq_) & 1u)
            overlay_visible_ = !overlay_visible_;
          seen_overlay_seq_ = snapshot.toggle_overlay_seq;
          redraw = true;
        }
        if (snapshot.game_exit_seq != seen_game_exit_seq_) {
          seen_game_exit_seq_ = snapshot.game_exit_seq;
          if (!sweep_mode_ && game_.active()) {
            // The outro presents until the welcome card is back; from game over
            // that restarts the loop, so the idle gap is not scored as a stall.
            if (game_.state() == dino_game::phase::over && options_.soak_seconds == 0.0)
              pacer_.reset_window();
            last_game_elapsed_ = 0.0;  // no catch-up step for the time spent dead
            game_.leave();
            animating_ = game_.state() == dino_game::phase::outro;
            redraw = true;
          }
        }
        if (snapshot.toggle_animation_seq != seen_animation_seq_) {
          const std::uint32_t presses = snapshot.toggle_animation_seq - seen_animation_seq_;
          if (sweep_mode_) {
            if (presses & 1u) animating_ = !animating_;
          } else {
            for (std::uint32_t i = 0; i < presses && i < 4u; ++i) game_.press();
            animating_ = game_.state() == dino_game::phase::intro ||
                         game_.state() == dino_game::phase::playing;
          }
          seen_animation_seq_ = snapshot.toggle_animation_seq;
          redraw = true;
          if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
          if (options_.soak_seconds == 0.0) pacer_.reset_window();
        }
        if (snapshot.game_view_seq != seen_game_view_seq_) {
          if (!sweep_mode_ && ((snapshot.game_view_seq - seen_game_view_seq_) & 1u)) game_.toggle_3d();
          seen_game_view_seq_ = snapshot.game_view_seq;
          redraw = true;
        }
        if (snapshot.reset_stats_seq != seen_reset_seq_) {
          seen_reset_seq_ = snapshot.reset_stats_seq;
          redraw = true;
          if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
          if (options_.soak_seconds == 0.0) pacer_.reset_window();
        }
        if (snapshot.display_change_seq != seen_display_seq_) {
          seen_display_seq_ = snapshot.display_change_seq;
          const double previous = layer_.refresh_interval_seconds();
          layer_.refresh_output_info();
          if (warmed_up_ && previous != layer_.refresh_interval_seconds())
            measurement_valid_ = false;
          pacer_.set_refresh(layer_.refresh_interval_seconds());
          redraw = true;
        }
        // docs/plans/edit-refresh.md S6: what fit frames (Extend's frame past
        // the photo's edges, with room around it). A change comes with
        // refit_seq, so the fits below pick it up; no presents of its own.
        (void)camera_.set_fit_frame(snapshot.fit_rect_uv[0], snapshot.fit_rect_uv[1], snapshot.fit_rect_uv[2],
                                    snapshot.fit_rect_uv[3]);
        bool resized_now = false;
        if (snapshot.resize_seq != seen_resize_seq_) {
          seen_resize_seq_ = snapshot.resize_seq;
          resized_now = true;
          const double sc =
              snapshot.dpi_scale > 0.0f ? static_cast<double>(snapshot.dpi_scale) : 1.0;
          if (auto r = layer_.resize(snapshot.width, snapshot.height, sc); !r) {
            MV_LOG_WARN("present_lab_mac: resize failed (%s)", status_name(r.error()));
            measurement_valid_ = false;
          }
          drawable_sets_.store(layer_.drawable_sets(), std::memory_order_relaxed);
          pacer_.set_refresh(layer_.refresh_interval_seconds());
          if (float pw = 0, ph = 0; picture_size(&pw, &ph) && camera_.fit_mode()) {
            camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot),
                        /*immediate=*/false);
          }
          redraw = true;
        }
        // docs/design/12 2026-11-04 (refit_seq): the chrome moved the canvas
        // rect (a pane docked, the right column's edge, the filmstrip, the
        // bar's height), the window did not. Only the fit or fill re-runs: the
        // layer's drawable size and the refresh probe are never touched. While
        // the edge is dragged the picture tracks it exactly; on release it springs.
        if (snapshot.refit_seq != seen_refit_seq_) {
          seen_refit_seq_ = snapshot.refit_seq;
          redraw = true;
          const bool immediate = snapshot.chrome_live_resize != 0;
          if (float pw = 0, ph = 0; !resized_now && picture_size(&pw, &ph)) {
            if (camera_.fit_mode()) {
              camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), immediate);
            } else if (camera_.fill_mode()) {
              camera_.fill(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot), immediate);
            }
          }
        }

        // Issue #578: P pins the still on screen as compare's left half; P
        // again (or Esc) drops it. A share of the resident texture, never a
        // decode; it outlives a folder change.
        if (snapshot.compare_pin_seq != seen_compare_pin_seq_) {
          seen_compare_pin_seq_ = snapshot.compare_pin_seq;
          pinned_image_.reset();
          if (snapshot.compare_pinned && current_image_ && current_image_->valid() && !video_frame_ &&
              !anim_frame_) {
            pinned_image_ = std::make_unique<image::gpu_image_mac>(current_image_->share());
          }
          redraw = true;
        } else if (!snapshot.compare_pinned && pinned_image_) {
          pinned_image_.reset();
          redraw = true;
        }

        // close_item(): the canvas goes back to the welcome. A clip closes on
        // a worker (retire_media), never here.
        const std::uint64_t cleared = cleared_through_.load(std::memory_order_acquire);
        if (cleared != cleared_applied_) {
          cleared_applied_ = cleared;
          retire_media();
          current_image_.reset();
          previous_image_.reset();
          fade_from_.reset();
          fade_.cancel();
          result_fade_.cancel();
          camera_.reset();
          redraw = true;
        }

        // PR 17: a background job finished decoding --open. Take it over and
        // fit it once; a resize while in fit mode re-fits below.
        image::gpu_image_mac* loaded = pending_image_.exchange(nullptr);
        if (loaded && loaded->item_id != 0 && loaded->item_id <= cleared_applied_) {
          delete loaded;  // finished after close_item(): nothing to show it in
          loaded = nullptr;
        }
        // Milestone H: a clip's placeholder (submit_clip_placeholder) stands in
        // until the clip's first frame; one that lands after it is too late.
        const bool clip_placeholder = loaded && loaded->preview && loaded->item_id != 0 &&
                                      loaded->item_id == clip_item_.load(std::memory_order_acquire);
        if (clip_placeholder && media_ && media_item_ == loaded->item_id && video_frame_) {
          delete loaded;
          loaded = nullptr;
        }
        if (loaded) {
          // Same item, better pixels (preview -> full): keep the view as a
          // fraction of the image so nothing pops, refits or snaps. A new
          // item resets and fits.
          // A still for a newer item ends the clip on screen.
          if (media_ && media_item_ != loaded->item_id) retire_media();
          const bool refinement = current_image_ && loaded->item_id != 0 &&
                                  current_image_->item_id == loaded->item_id;
          // PR 10: sizes through each image's own edit geometry.
          float old_w = 0.0f, old_h = 0.0f;
          if (current_image_ && !video_frame_) (void)picture_size(&old_w, &old_h);
          if (refinement && current_image_->preview && !loaded->preview) {
            fade_.begin(elapsed, canvas::refine_fade_seconds(current_image_->mean_luma,
                                                            loaded->mean_luma));
            fade_from_ = std::move(current_image_);
          } else if (refinement && fade_.active(elapsed) &&
                     current_image_->width == loaded->width &&
                     current_image_->height == loaded->height) {
            // A second full-size publish (top level, then the mip chain) used
            // to cancel the fade and cut the preview out. Keep the fade that
            // is already running and swap the incoming texture under it.
          } else {
            fade_from_.reset();
            fade_.cancel();
          }
          if (!refinement) {
            note_nav_image(*loaded);
            first_pixel_seconds_ = elapsed;
            full_seconds_ = loaded->preview ? -1.0 : elapsed;
            boot_pixel_due_ = true;
            boot_full_due_ = !loaded->preview;
          } else if (!loaded->preview && full_seconds_ < 0.0) {
            full_seconds_ = elapsed;
            boot_full_due_ = true;
          }
          if (!loaded->preview && nav_latched_seq_ != 0 && nav_latched_seq_ <= 64 &&
              loaded->item_id == nav_item_ &&
              nav_full_ms_[nav_latched_seq_ - 1].load(std::memory_order_relaxed) < 0.0) {
            nav_full_ms_[nav_latched_seq_ - 1].store((monotonic_seconds() - nav_latch_seconds_) * 1000.0,
                                                    std::memory_order_release);
          }
          // Hold `\` (docs/design/16): the still just left stays as the
          // previous one; a re-publish of the same item is not an advance.
          // One-click Enhance: the host just opened a run's result. Fade it
          // in over the photo it was made from (docs/design/20 "Craft rules");
          // any other new still cuts, and ends a fade still running.
          if (!refinement) {
            const bool asked = snapshot.result_fade_ms != 0 && snapshot.result_fade_ms != seen_result_fade_ms_;
            if (asked) seen_result_fade_ms_ = snapshot.result_fade_ms;
            if (asked && current_image_ && !video_frame_ && !clip_placeholder && !snapshot.reduce_motion &&
                steady_ms() - snapshot.result_fade_ms < canvas::k_result_fade_window_ms) {
              result_fade_.begin(elapsed, canvas::k_result_fade_seconds);
            } else {
              result_fade_.cancel();
            }
          }
          if (!refinement && current_image_) previous_image_ = std::move(current_image_);
          current_image_.reset(loaded);
          {
            const edit_view* ev = edit_for(current_image_->item_id);
            applied_edit_ = ev ? *ev : edit_view{};
            // A clip's placeholder is not a still on screen: no crop bounds,
            // no browse-soak "still shown", no default-viewer prompt.
            if (!clip_placeholder) {
              shown_w_.store(current_image_->width, std::memory_order_relaxed);
              shown_h_.store(current_image_->height, std::memory_order_relaxed);
              shown_item_.store(current_image_->item_id, std::memory_order_release);
            }
          }
          const edit::placement landed = place_image(*current_image_);
          if (refinement) {
            camera_.refine(old_w, old_h, static_cast<float>(landed.cropped.w),
                           static_cast<float>(landed.cropped.h),
                           usable_window_w(snapshot), usable_window_h(snapshot));
          } else {
            if (!clip_placeholder) stills_shown_.fetch_add(1, std::memory_order_acq_rel);
            // docs/design/16 sticky zoom: off (default) fits every item; on keeps the
            // mode, or the zoom and pan fraction (same as the Windows lab).
            const auto new_w = static_cast<float>(landed.cropped.w);
            const auto new_h = static_cast<float>(landed.cropped.h);
            const auto win_w = usable_window_w(snapshot);
            const float win_h = usable_window_h(snapshot);
            const bool had_media = old_w > 0.0f;
            // A page turned by scrolling past an edge lands at the top or
            // bottom at the zoom it was read at (docs/design/04 "Pages").
            const bool page_land = snapshot.page_land_seq != seen_page_land_seq_;
            seen_page_land_seq_ = snapshot.page_land_seq;
            if (page_land && had_media && snapshot.page_land != 0) {
              camera_.turn_page(old_w, old_h, new_w, new_h, snapshot.page_land < 0, win_w, win_h);
            } else if (snapshot.sticky_zoom && had_media && camera_.fill_mode()) {
              camera_.fill(new_w, new_h, win_w, win_h, /*immediate=*/true);
            } else if (snapshot.sticky_zoom && had_media && !camera_.fit_mode()) {
              camera_.carry(old_w, old_h, new_w, new_h, win_w, win_h);
            } else {
              camera_.reset();
              camera_.fit(new_w, new_h, win_w, win_h, /*immediate=*/true);
            }
          }
          redraw = true;
          // A still popping in mid-measurement changes what's on screen just
          // like a resize/toggle/reset does -- same invalidation those
          // branches already apply.
          if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
        }

        // PR 11: a working texture handed over (or dropped) is one more frame.
        if (take_working()) redraw = true;
        // S4a: so is the brush's tint texture. Taken after the snapshot: the
        // worker hands it over before the host publishes the view that stops
        // drawing its dabs live, so no frame shows neither.
        if (take_brush_mask()) redraw = true;
        // docs/design/20 "Compare": the side still landing, or the split
        // changing (a toggle, a drag of the divider, Y), is one frame each.
        if (take_side_still() && snapshot.before_after == 2) redraw = true;
        // Issue #579: a survey cell landing (or survey's cells dropped) is one frame.
        if (take_survey(snapshot)) redraw = true;
        if (before_changed(snapshot)) redraw = true;
        // PR 10: the edit geometry of the still on screen changed (a turn, a
        // committed crop, crop mode's draft). A new picture size refits, as a
        // new item would; an overlay-only change just redraws — and so does a
        // colour change (PR 11): new uniforms, no decode, no refit.
        if (current_image_ && !video_frame_) {
          const edit_view* ev = edit_for(current_image_->item_id);
          const edit_view now = ev ? *ev : edit_view{};
          const bool geometry_changed = !same_geometry(now, applied_edit_);
          if (geometry_changed || !same_overlay(now, applied_edit_) ||
              !same_adjust(now, applied_edit_)) {
            float before_w = 0.0f, before_h = 0.0f;
            {
              const edit::geometry g = geometry_of(applied_edit_);
              const edit::placement p = edit::place(
                  applied_edit_.item == current_image_->item_id ? g : edit::geometry{},
                  edit::size2{current_image_->width, current_image_->height}, {},
                  applied_edit_.keep_frame);
              before_w = static_cast<float>(p.cropped.w);
              before_h = static_cast<float>(p.cropped.h);
            }
            applied_edit_ = now;
            float pw = 0.0f, ph = 0.0f;
            if (geometry_changed && picture_size(&pw, &ph) && (pw != before_w || ph != before_h)) {
              camera_.reset();
              camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot),
                          /*immediate=*/true);
            }
            redraw = true;
            if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
          }
        }

        // Issue #44: the gallery opened or closed over the canvas.
        if (snapshot.video_hold != hold_.held()) {
          const std::uint64_t live = item_counter_.load(std::memory_order_acquire);
          const player::held_clip clip{media_ != nullptr, media_item_,
                                       media_ ? media_->state() : player::play_state::stopped};
          const auto action = snapshot.video_hold
                                  ? hold_.hold(live, clip)
                                  : hold_.release(live, clip, snapshot.video_hold_resume);
          if (action == player::hold_action::pause) media_->pause();
          if (action == player::hold_action::play) media_->play();
          if (action != player::hold_action::none) redraw = true;
        }

        // PR 19: a clip finished opening on a worker. The previous picture stays
        // up until the clip's first frame is ready.
        pending_media* pm = pending_media_.exchange(nullptr);
        if (pm && pm->item <= cleared_applied_) {
          // Opened after close_item(): adopt it only to retire it on a worker.
          retire_media();
          media_ = pm->source;
          media_item_ = pm->item;
          delete pm;
          pm = nullptr;
          retire_media();
        }
        if (pm) {
          retire_media();
          media_ = pm->source;
          media_item_ = pm->item;
          const std::int64_t moment_ms = pm->moment_ms;
          delete pm;
          speed_rung_ = 2;
          video_muted_ = false;
          media_->set_volume(video_volume_);
          apply_sound_envelope(true);  // the editor's sound look, if any, on its clip
          if (moment_ms >= 0) {
            // Milestone H: a search result lands paused on its moment. The
            // exact seek decodes forward from the keyframe before it and
            // presents that one frame (media_source preview), then idles.
            // Opened under the gallery (G while it was still opening), the
            // hold took it for a clip about to autoplay and would start it on
            // release: it never was, so it stays paused as an explicit Pause
            // would leave it. Only for the live item; a stale adoption must
            // not cancel the resume of the one still opening.
            if (media_item_ == item_counter_.load(std::memory_order_acquire)) {
              hold_.user_transport();
            }
            media_->pause();
            media_->seek(static_cast<player::time_ns>(moment_ms) * 1'000'000, /*exact=*/true);
          } else if (hold_.autoplay(media_item_)) {
            // Under the gallery it stays paused on its first frame (issue #44).
            media_->play();
          }
          redraw = true;
          if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
        }
        if (apply_playback_input(snapshot)) redraw = true;
        update_video_status();
        // Keyboard zoom and pan (docs/design/16 "View"), the Windows lab's twins.
        // Edges are consumed with or without a picture, so none banks up for
        // the next one, and applied only to one.
        const bool zoom_in = snapshot.zoom_in_seq != seen_zoom_in_seq_;
        const bool zoom_out = snapshot.zoom_out_seq != seen_zoom_out_seq_;
        const bool zoom_preset = snapshot.zoom_preset_seq != seen_zoom_preset_seq_;
        const bool fill = snapshot.fill_seq != seen_fill_seq_;
        const bool af_focus = snapshot.af_focus_seq != seen_af_focus_seq_;
        seen_af_focus_seq_ = snapshot.af_focus_seq;
        seen_zoom_in_seq_ = snapshot.zoom_in_seq;
        seen_zoom_out_seq_ = snapshot.zoom_out_seq;
        seen_zoom_preset_seq_ = snapshot.zoom_preset_seq;
        seen_fill_seq_ = snapshot.fill_seq;
        std::int64_t pan_steps_x = 0, pan_steps_y = 0;
        const bool panned = input_cursor_.consume_pan(snapshot, pan_steps_x, pan_steps_y);
        // A still that just landed may start the split; refit before input.
        if (apply_compare_split(snapshot, host_chrome_left)) redraw = true;
        if (apply_video_look(snapshot)) redraw = true;
        bool picture_framed = false;
        const float wheel = input_cursor_.consume_wheel(snapshot);
        if (wheel != 0.0f) redraw = true;
        // Consumed with or without a picture, so no scroll banks up for the next one.
        float scroll_x = 0.0f, scroll_y = 0.0f;
        const bool scrolled = input_cursor_.consume_scroll(snapshot, scroll_x, scroll_y);
        float direct_x = 0.0f, direct_y = 0.0f;
        const bool scrolled_direct = input_cursor_.consume_scroll_direct(snapshot, direct_x, direct_y);
        unsigned edges = canvas::camera::kEdgeTop | canvas::camera::kEdgeBottom;

        if (float image_w = 0, image_h = 0; picture_size(&image_w, &image_h)) {
          const auto window_w = usable_window_w(snapshot);
          // PR 18: the SwiftUI command bar covers the top chrome_height_px of
          // the canvas, the same "swapchain spans the client area, chrome is
          // composited over it" shape as blit.h's origin_x/origin_y on
          // Windows (gfx/blit.h) -- fit/pan only see the rect below it.
          const float window_h = usable_window_h(snapshot);
          picture_framed = true;

          if (snapshot.fit_seq != seen_fit_seq_) {
            seen_fit_seq_ = snapshot.fit_seq;
            camera_.fit(image_w, image_h, window_w, window_h, /*immediate=*/false);
            redraw = true;
          }
          if (snapshot.one_to_one_seq != seen_one_to_one_seq_) {
            seen_one_to_one_seq_ = snapshot.one_to_one_seq;
            camera_.one_to_one();
            redraw = true;
          }
          // + / - zoom toward the centre of the canvas, a wheel notch each.
          if (zoom_in) {
            camera_.wheel_toward(window_w * 0.5f, window_h * 0.5f, 1.0f, window_w, window_h, image_w,
                                 image_h);
          }
          if (zoom_out) {
            camera_.wheel_toward(window_w * 0.5f, window_h * 0.5f, -1.0f, window_w, window_h, image_w,
                                 image_h);
          }
          if (zoom_preset) camera_.set_zoom(snapshot.zoom_preset, image_w, image_h, window_w, window_h);
          if (fill) camera_.fill(image_w, image_h, window_w, window_h, /*immediate=*/false);
          // Issue #209 (Shift+Z): 100 % on the AF point, through the edit map
          // (the Windows lab's twin). Stills only; camera state only.
          if (af_focus && current_image_ && !video_frame_) {
            const auto picked = pick_af_focus(snapshot.meta);
            const auto out =
                picked ? af_focus_in_output(*picked, place_image(*current_image_).map) : std::nullopt;
            if (out) {
              camera_.zoom_to(1.0f, out->u * image_w, out->v * image_h, image_w, image_h, window_w,
                              window_h);
              redraw = true;
            }
          }
          if (zoom_in || zoom_out || zoom_preset || fill) redraw = true;
          if (panned) {
            // One keyboard pan step is a tenth of the canvas, whatever the
            // zoom: what moves is what you see, not a fixed number of pixels.
            constexpr float kPanStepFraction = 0.1f;
            camera_.pan_by_screen(static_cast<float>(pan_steps_x) * window_w * kPanStepFraction,
                                  static_cast<float>(pan_steps_y) * window_h * kPanStepFraction,
                                  image_w, image_h, window_w, window_h);
            redraw = true;
          }

          // A drag that started inside the view keeps tracking on
          // mouse_down[0] alone once under way, even past the view's edge
          // (panning toward an edge is the common case this covers) --
          // mouse_in_client only gates *starting* a new drag.
          // A press on text selects it (shell/text_select.h): no pan for it.
          if (snapshot.mouse_down[0] && (was_dragging_ || (snapshot.mouse_in_client && !snapshot.text_press))) {
            if (!was_dragging_) {
              camera_.drag_begin();
              was_dragging_ = true;
            } else {
              camera_.drag_delta(snapshot.mouse_x - last_mouse_x_, snapshot.mouse_y - last_mouse_y_);
            }
          } else if (was_dragging_) {
            camera_.drag_end();
            was_dragging_ = false;
          }
          last_mouse_x_ = snapshot.mouse_x;
          last_mouse_y_ = snapshot.mouse_y;

          // --pane-drag-soak (the Windows lab's twin): while the host drags
          // the right column's edge, pan at 100 % on the --pan-soak path for
          // 10 s, then fit, so the rest of the drag refits the picture live.
          if (options_.pane_drag_soak && current_image_ && !video_frame_) {
            const bool dragging_edge = snapshot.chrome_live_resize != 0;
            if (dragging_edge && drag_pan_start_ < 0.0) {
              drag_pan_start_ = elapsed;
              camera_.set_zoom(1.0f, image_w, image_h, window_w, window_h);
              camera_.carry(image_w, image_h, image_w, image_h, window_w, window_h);
              camera_.drag_begin();
            }
            if (dragging_edge && !drag_pan_done_ && camera_.dragging()) {
              const double t = elapsed - drag_pan_start_;
              if (t >= 10.0) {
                camera_.drag_end();
                camera_.fit(image_w, image_h, window_w, window_h, /*immediate=*/true);
                drag_pan_done_ = true;
              } else {
                const float ax = std::max(0.0f, (image_w - window_w) * 0.5f);
                const float ay = std::max(0.0f, (image_h - window_h) * 0.5f);
                const float want_x = image_w * 0.5f + ax * static_cast<float>(std::sin(t * 6.2831853 / 20.0));
                const float want_y = image_h * 0.5f + ay * static_cast<float>(std::sin(t * 6.2831853 / 13.0));
                const float z = camera_.zoom() > 0.0f ? camera_.zoom() : 1.0f;
                camera_.drag_delta((camera_.pan_x() - want_x) * z, (camera_.pan_y() - want_y) * z);
              }
              redraw = true;
            }
            if (!dragging_edge && camera_.dragging() && drag_pan_start_ >= 0.0 && !drag_pan_done_) {
              camera_.drag_end();
              drag_pan_done_ = true;
            }
          }

          if (wheel != 0.0f && snapshot.mouse_in_client) {
            // Over either half of a compare, toward the same spot of the picture.
            camera_.wheel_toward(compare_cursor_x(snapshot.mouse_x, compare_split_) -
                                     canvas_origin_x(snapshot),
                                 snapshot.mouse_y, wheel,
                                 window_w, window_h,
                                 image_w, image_h);
          }
          if (scrolled) {
            camera_.pan_by_screen(scroll_x, scroll_y, image_w, image_h, window_w, window_h);
            redraw = true;
          }
          // A trackpad's: the view follows at once (canvas/document_scroll.h).
          if (scrolled_direct) {
            camera_.scroll_direct(direct_x, direct_y, image_w, image_h, window_w, window_h);
            redraw = true;
          }
          edges = camera_.vertical_edges(image_h, window_h);
        }
        scroll_edges_.store(edges, std::memory_order_relaxed);
        page_land_ack_.store(seen_page_land_seq_, std::memory_order_release);
        // The UI thread reads this to let ↑ ↓ fall through at fit. Lock-free.
        view_fitted_.store(!picture_framed || camera_.fit_mode(), std::memory_order_relaxed);
        // Issue #408: the home's ground effect (home_theme.h home_ground_clock:
        // 30 Hz in front and in use, 10 Hz while visible, then rest). A pointer
        // move or a key, here or over the bar and panes (pointer_seq),
        // restarts it; launch counts as one. Each due tick is one static frame,
        // never `animating`, so it stops the moment a file is up.
        if (input_activity || snapshot.pointer_seq != seen_pointer_seq_ || ground_.last_input < 0.0) {
          seen_pointer_seq_ = snapshot.pointer_seq;
          ground_.input(elapsed);
        }
        {
          const bool home = current_image_ == nullptr && video_frame_ == nullptr && !media_ &&
                            video_opening_.load(std::memory_order_acquire) == 0 && !sweep_mode_ &&
                            !game_.active() && !snapshot.blackout;
          ground_every_ = ground_.interval(home, snapshot.home.effect, snapshot.window_active,
                                           snapshot.window_visible && !occluded_,
                                           snapshot.reduce_motion, elapsed);
          ground_tick_ = ground_.step(ground_every_, elapsed);
          if (ground_tick_) redraw = true;
        }
        // S3: the tool's size label and red-eye pulse fade on their own: draw
        // until the deadline, then once more to clear, then idle again.
        if (current_image_ && !video_frame_) {
          const edit_view* tv = edit_for(current_image_->item_id);
          const std::uint64_t until = tv ? tool_hud_until(*tv) : 0;
          // One-click Enhance: the working glow animates while the run goes
          // (and fades), then once more to clear.
          if (until > steady_ms() || (tv && work_glow_live(*tv, steady_ms(), snapshot.reduce_motion))) {
            redraw = true;
            tool_hud_drawn_ = true;
          } else if (tool_hud_drawn_) {
            redraw = true;
            tool_hud_drawn_ = false;
          }
        }
        // Issue #582: the cull HUD's flash, as the tool HUD above: draw until
        // its deadline (the last kCullFadeMs fading), then once more to clear.
        if (snapshot.cull_flash_until_ms > steady_ms()) {
          redraw = true;
          cull_hud_drawn_ = true;
        } else if (cull_hud_drawn_) {
          redraw = true;
          cull_hud_drawn_ = false;
        }
        if (redraw) last_input_time_ = elapsed;
        if (fade_from_ && !fade_.active(elapsed)) {
          fade_from_.reset();
          fade_.cancel();
          redraw = true; // final fully opaque frame, then return to idle
        }

        gfx::present_request req;
        req.window_visible = snapshot.window_visible;
        req.window_active = snapshot.window_active;
        req.occluded = occluded_;
        req.soak = options_.soak_seconds > 0.0 || options_.harness;
        req.ground_tick = ground_tick_;  // a ground tick may present behind another app
        // docs/design/03 rule 4's one labelled exception, as on Windows: blinkies
        // animate, so a still with them on presents until C turns them off.
        const bool blinkies =
            snapshot.clipping == 1 && current_image_ && !video_frame_ && !snapshot.blackout;  // #581: steady idles
        req.animating = animating_ || blinkies;
        {
          float pw = 0, ph = 0;
          const bool has_picture = picture_size(&pw, &ph);
          req.camera_moving = has_picture && camera_.moving();
          req.has_still = has_picture;
        }
        req.video_active = (media_ && media_->needs_present()) || anim_live_;
        req.video_loading = video_opening_.load(std::memory_order_acquire) != 0;
        req.redraw = redraw || redraw_owed_ || fade_.active(elapsed) || result_fade_.active(elapsed);
        req.painted_static = painted_static_;
        req.elapsed_seconds = elapsed;
        req.last_input_time = last_input_time_;
        const auto decision = gfx::decide_present(req);
        if (const std::uint64_t drops = pacer_.dropped_frames_so_far(); drops > busy_drops_seen_) {
          busy_drops_seen_ = drops;
          busy_drop_at_ = elapsed;
        }
        const bool frame_pressure = elapsed - busy_drop_at_ < 2.0;
        mv::shell::g_present_busy.store(gfx::present_busy(decision, frame_pressure),
                                        std::memory_order_relaxed);

        CAMetalDisplayLink* live_link = (__bridge CAMetalDisplayLink*)display_link_;
        if (!decision.wants_frame) {
          // Presenting allowed, not live and not asked: nothing was owed. Not
          // allowed (the window not key): what changed is owed for when it is.
          redraw_owed_ = req.redraw;
          if (was_presenting_ && options_.soak_seconds == 0.0) pacer_.reset_window();
          was_presenting_ = false;
          live_link.paused = YES;
          double timeout = occluded_ ? k_occlusion_poll_ms / 1000.0 : 3600.0;
          if (options_.soak_seconds > 0.0) {
            const double remaining = warmed_up_
                                         ? options_.soak_seconds -
                                               (monotonic_seconds() - measurement_start_seconds_)
                                         : k_warmup_seconds - elapsed;
            timeout = std::min(timeout, std::max(0.0, remaining));
          }
          if (ground_every_ > 0.0) {
            // The ground's next tick; the tick re-reads the rule, so a ground
            // that has gone quiet rests within one interval.
            timeout = std::min(timeout, ground_.until_next(ground_every_, elapsed));
          }
          std::unique_lock lock(g_wait_mutex);
          g_wait_cv.wait_for(lock, std::chrono::duration<double>(timeout), [&] {
            return !running_.load(std::memory_order_acquire) ||
                   wake_flag_.load(std::memory_order_acquire);
          });
          wake_flag_.store(false, std::memory_order_release);
          occluded_ = view.window.occlusionState & NSWindowOcclusionStateVisible ? false : true;
          // As on Windows: the idle time is not a spring step. Without this the
          // first frame after rest stepped the full 1/15 s cap and popped.
          last_frame = monotonic_seconds();
          continue;
        }

        // The layer's drawable must be the canvas the frame is laid out in
        // (snapshot.width x height, the fit, the brush and the overlays):
        // re-set it when AppKit or Core Animation moved it (metal_layer::
        // drifted). Two property reads on a drawn frame; idle never gets here.
        if (const double sc = snapshot.dpi_scale > 0.0f ? static_cast<double>(snapshot.dpi_scale) : 1.0;
            layer_.drifted(snapshot.width, snapshot.height, sc)) {
          static int warned = 0;  // render thread only; a live resize may race it a few times
          if (warned < 8) {
            ++warned;
            MV_LOG_WARN("present_lab_mac: the layer's drawable no longer matched the canvas (%ux%u @%.2f); re-set",
                        snapshot.width, snapshot.height, sc);
          }
          if (auto r = layer_.resize(snapshot.width, snapshot.height, sc); !r) measurement_valid_ = false;
          drawable_sets_.store(layer_.drawable_sets(), std::memory_order_relaxed);
          pacer_.set_refresh(layer_.refresh_interval_seconds());
        }

        if (!was_presenting_ && options_.soak_seconds == 0.0) pacer_.reset_window();
        was_presenting_ = true;
        live_link.paused = NO;

        // Wait BEFORE encode. The display-link callback is the waitable object.
        // Pump this thread's run loop so the link, which is attached here, can
        // fire; the callback stores the update and wakes the condvar.
        CAMetalDisplayLinkUpdate* update = take_link_update();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (!update && running_.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
          [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                   beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
          update = take_link_update();
        }
        if (!update) continue;

        // Choose the video frame AFTER the display-link wait, as Windows does
        // after its latency wait: chosen before it, the clock was read 0 to
        // one refresh early, which shows as cadence jitter on 24/30 fps clips.
        if (media_ && media_->needs_present()) {
          const auto vblank_ns =
              static_cast<player::time_ns>(layer_.refresh_interval_seconds() * 1e9);
          if (player::video_frame* frame = media_->acquire_frame(1, vblank_ns)) {
            // The frame we are replacing may still be read by a command buffer
            // in flight, and the decode thread reuses a released slot at once,
            // so it is held back kRetiredFrames presents before release.
            if (video_frame_) {
              if (retired_frames_[kRetiredFrames - 1]) {
                media_->release_frame(retired_frames_[kRetiredFrames - 1]);
              }
              for (std::size_t i = kRetiredFrames - 1; i > 0; --i) {
                retired_frames_[i] = retired_frames_[i - 1];
              }
              retired_frames_[0] = video_frame_;
            }
            video_frame_ = frame;
            if (!media_fitted_) {
              current_image_.reset();
              fade_from_.reset();
              fade_.cancel();
              result_fade_.cancel();
              camera_.reset();
              // Fit the picture as displayed, not the coded frame: an iPhone
              // portrait clip is coded landscape with a 90 degree matrix, and
              // fitting the coded size pinned it left and ran it off the bottom.
              float pw = 0, ph = 0;
              (void)picture_size(&pw, &ph);
              camera_.fit(pw, ph, usable_window_w(snapshot), usable_window_h(snapshot),
                          /*immediate=*/true);
              media_fitted_ = true;
            }
            redraw = true;
          }
        }

        // A clip's first frame ends the split (a clip never splits).
        if (apply_compare_split(snapshot, host_chrome_left)) redraw = true;
        if (apply_video_look(snapshot)) redraw = true;
        pacer_.frame_begin();
        const double now = monotonic_seconds();
        const float delta = static_cast<float>(now - last_frame);
        last_frame = now;
        if (float pw = 0, ph = 0; picture_size(&pw, &ph)) camera_.step(delta);

        id<CAMetalDrawable> drawable = update.drawable;
        if (!drawable) continue;
        const float theme_rgb[3] = {
            home_linear_channel(snapshot.home.canvas, 24),
            home_linear_channel(snapshot.home.canvas, 16),
            home_linear_channel(snapshot.home.canvas, 8)};

        gfx::display_link_tick tick;
        tick.valid = true;
        tick.target_seconds = update.targetTimestamp;

        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        // Issue #408: every screen is the theme's canvas token, the colour
        // the chrome paints (Default = AppKit's window colour): the welcome, a
        // still and a video alike. Only the slideshow blackout differs.
        if (snapshot.blackout) {
          // Slideshow `.`: the canvas goes black and nothing is drawn over it.
          pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        } else {
          pass.colorAttachments[0].clearColor =
              MTLClearColorMake(theme_rgb[0], theme_rgb[1], theme_rgb[2], 1.0);
        }

        ImGui_ImplMetal_NewFrame(pass);
        feed_imgui(snapshot, delta, wheel);
        ImGui::NewFrame();

        // The lab sweep/idle text is the PR 16 instrument; once --open has
        // loaded a still, the image (drawn below, same render pass) replaces
        // it rather than drawing both.
        const bool have_picture = current_image_ != nullptr || video_frame_ != nullptr;
        if (have_picture && !sweep_mode_ && game_.active()) {  // a file opened over the runner
          game_.leave_now();
          animating_ = false;
        }
        if (!have_picture && sweep_mode_ && animating_) {
          const auto w = static_cast<float>(snapshot.width);
          const auto h = static_cast<float>(snapshot.height);
          animation_phase_ = std::fmod(elapsed * 0.35, 1.0);
          const float bar_width = 6.0f * (snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f);
          const float x = static_cast<float>(animation_phase_) * (w - bar_width);
          ImDrawList* bg = ImGui::GetBackgroundDrawList();
          bg->AddRectFilled(ImVec2(x, 0.0f), ImVec2(x + bar_width, h),
                            IM_COL32(230, 230, 235, 255));
        } else if (!have_picture) {
          const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
          const float w = static_cast<float>(snapshot.width);
          const float h = static_cast<float>(snapshot.height);
          const float chrome = static_cast<float>(snapshot.chrome_height_px);
          const welcome_text text{
              .open_hint = "or press Cmd+O to choose a file or a folder",
              .keys = "0 fit    1 100%    + / -  zoom    Space  play/pause    F  fullscreen    ?  shortcuts"};
          const home_theme& theme = snapshot.home;
          ImDrawList* bg = ImGui::GetBackgroundDrawList();
          // Issue #408: the built-in theme's ground, behind the card (and the runner).
          draw_home_ground(bg, w, h, scale, theme, ground_.time);
          if (!sweep_mode_ && game_.active()) {
            const float dt = last_game_elapsed_ > 0.0
                                 ? static_cast<float>(elapsed - last_game_elapsed_)
                                 : 0.0f;
            last_game_elapsed_ = elapsed;
            game_.set_view_width(w / (3.0f * scale));
            game_.update(dt);
            // Game over or the outro finished: idle again, nothing moves.
            if (game_.state() == dino_game::phase::over || !game_.active()) animating_ = false;
            draw_welcome(bg, ImGui::GetFont(), w, h, chrome, scale, text, theme, welcome_alpha(game_),
                         &snapshot.recents);
            draw_dino(bg, ImGui::GetFont(), game_, w, h, chrome, scale, theme);
          } else {
            last_game_elapsed_ = 0.0;
            draw_welcome(bg, ImGui::GetFont(), w, h, chrome, scale, text, theme, 1.0f, &snapshot.recents);
          }
        }

        if (overlay_visible_) {
          const auto stats = pacer_.stats();
          // Below the SwiftUI command bar, which covers the canvas's top
          // chrome_height_px (both are backing pixels); a fixed (12, 12)
          // hid the first line under it (found on real hardware, 2026-09-19).
          ImGui::SetNextWindowPos(ImVec2(12.0f, static_cast<float>(snapshot.chrome_height_px) + 12.0f),
                                  ImGuiCond_Always);
          ImGui::SetNextWindowBgAlpha(0.72f);
          ImGui::Begin("##f3", nullptr,
                       ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize |
                           ImGuiWindowFlags_NoMove);
          ImGui::Text("Metal present lab   F3 overlay   space sweep   R reset");
          ImGui::Text("refresh   %.3f ms", stats.refresh_interval_ms);
          ImGui::Text("p50/p99   %.3f / %.3f ms", stats.p50_ms, stats.p99_ms);
          ImGui::Text("dropped   %llu  missed %llu",
                      static_cast<unsigned long long>(stats.dropped_frames),
                      static_cast<unsigned long long>(stats.missed_refreshes));
          ImGui::Text("source    %s", gfx::metal_drop_source_label(stats.source));
          ImGui::Text("%s", animating_ ? "animating (lab sweep)" : "idle-capable");
          if (media_) {
            const auto ms = media_->stats();
            const auto mi = media_->info();
            const char* decoder = ms.decoder == player::decoder_kind::videotoolbox ? "VideoToolbox"
                                  : ms.decoder == player::decoder_kind::software   ? "SOFTWARE"
                                                                                   : "none";
            ImGui::Separator();
            ImGui::Text("video     %s  %ux%u %s  %s %.2fx", decoder, mi.video.width, mi.video.height,
                        mi.video.ten_bit ? "10-bit" : "8-bit", mi.video.codec_name,
                        ms.playback_rate);
            ImGui::Text("position  %.2f / %.2f s  %s", media_->position_ns() / 1e9,
                        mi.duration_ns / 1e9,
                        media_->state() == player::play_state::playing ? "playing"
                        : media_->state() == player::play_state::ended ? "ended" : "paused");
            ImGui::Text("clock     %s   err p50/p99 %.1f / %.1f ms   slope %.2f ms/min",
                        ms.audio_master ? "audio" : "HOST (no audio)", ms.err_ms_p50, ms.err_ms_p99,
                        ms.drift_slope_ms_per_min);
            ImGui::Text("frames    shown %llu  late %llu  starved %llu  silence %llu",
                        static_cast<unsigned long long>(ms.counters.presented),
                        static_cast<unsigned long long>(ms.counters.dropped_late),
                        static_cast<unsigned long long>(ms.counters.held_starved),
                        static_cast<unsigned long long>(ms.counters.silence_fills));
          }
          ImGui::End();
        }

        // Hold `\` and hold Z need a still under them; neither draws on a clip.
        const bool still_up = current_image_ && !video_frame_ && !snapshot.blackout;
        // With compare up the previous still is already on screen; hold `\`
        // then changes nothing.
        const bool show_previous =
            still_up && snapshot.hold_previous && !compare_split_.valid && previous_image_;
        const float view_x = canvas_origin_x(snapshot);
        const float view_y = static_cast<float>(snapshot.chrome_height_px);
        const float view_w = usable_window_w(snapshot);
        const float view_h = usable_window_h(snapshot);
        // docs/design/20 "Compare": the before/after split, when there is one
        // to draw this frame; the host hit-tests the divider against it.
        const compare_frame before = show_previous ? compare_frame{} : before_frame(snapshot);
        {
          std::lock_guard<std::mutex> lock(eye_mutex_);
          compare_frame_ = before;
        }
        // Issue #579: survey replaces the one-up (and compare) with its grid,
        // and its ring and cell marks stand in for the one-up's overlays.
        const bool survey_up = snapshot.survey && snapshot.survey_count > 0 && still_up && !anim_frame_;
        const survey_grid survey_g = survey_up ? survey_layout(snapshot.survey_count, view_x, view_y, view_w,
                                                               view_h, snapshot.dpi_scale)
                                               : survey_grid{};
        if (survey_up) {
          std::array<survey_rect, kSurveyMaxCells> pics{};
          for (int i = 0; i < survey_g.count; ++i) {
            if (const image::gpu_image_mac* img = survey_cell_image(snapshot, i)) {
              pics[static_cast<std::size_t>(i)] =
                  survey_fit(static_cast<float>(img->width), static_cast<float>(img->height),
                             survey_g.cells[static_cast<std::size_t>(i)]);
            }
          }
          const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
          ImDrawList* fg = ImGui::GetForegroundDrawList();
          draw_survey_overlay(fg, ImGui::GetFont(), survey_g, snapshot.survey_focus, snapshot.survey_marks, pics,
                              snapshot.home.accent, scale);
          char aids[64];
          gfx::view_aids_line(static_cast<gfx::clipping_mode>(snapshot.clipping),
                              static_cast<gfx::view_mode>(snapshot.view_mode), aids, sizeof(aids));
          draw_view_aids_label(fg, ImGui::GetFont(), aids, view_x + view_w * 0.5f, view_y + 12.0f * scale, scale);
        } else if (!snapshot.blackout) {
          draw_text_overlay(snapshot);
          draw_photo_overlays(snapshot);
          draw_crop_overlay(snapshot);
          const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
          const ImU32 text = IM_COL32(230, 230, 235, 255);
          ImDrawList* fg = ImGui::GetForegroundDrawList();
          if (still_up && snapshot.loupe && !show_previous) {
            const loupe_box box = loupe_rect(snapshot, view_x, view_y, view_w, view_h);
            fg->AddRect(ImVec2(box.x, box.y), ImVec2(box.x + box.size, box.y + box.size), text, 0.0f,
                        0, 1.5f * scale);
          }
          if (show_previous) {
            const float pad = 12.0f * scale;
            const float fs = 16.0f * scale;
            fg->AddText(ImGui::GetFont(), fs, ImVec2(view_x + pad + scale, view_y + pad + scale),
                        IM_COL32(0, 0, 0, 200), "\\  previous");
            fg->AddText(ImGui::GetFont(), fs, ImVec2(view_x + pad, view_y + pad), text,
                        "\\  previous");
          }
          if (still_up && compare_split_.valid) {
            // view_x is the right half here; the left one starts at the split.
            const float pad = 12.0f * scale;
            const float fs = 16.0f * scale;
            const char* label =
                compare_left_label(compare_left_source(pinned_image_ != nullptr, previous_image_ != nullptr));
            const float lx = compare_split_.left_x + pad;
            fg->AddText(ImGui::GetFont(), fs, ImVec2(lx + scale, view_y + pad + scale),
                        IM_COL32(0, 0, 0, 200), label);
            fg->AddText(ImGui::GetFont(), fs, ImVec2(lx, view_y + pad), text, label);
          }
          if (before.valid && !snapshot.before_whole) {
            draw_compare_divider(fg, before, scale, snapshot.home.accent, snapshot.before_hot);
          }
          // Issue #582: the histogram (measured at upload, carried on the
          // texture: no file read, no reduction here) top-right under the
          // marks line, and the cull HUD bottom-centre: up with O, flashed
          // after a cull key.
          const bool still_shown = still_up && !anim_frame_;
          const float pad = 12.0f * scale;
          const float fs = 16.0f * scale;
          if (snapshot.info_overlay && still_shown) {
            draw_histogram(fg, ImGui::GetFont(), current_image_->histogram, view_x + view_w - pad,
                           view_y + pad + fs * 1.6f, scale);
          }
          const float flash = cull_flash_alpha(steady_ms(), snapshot.cull_flash_until_ms);
          if (snapshot.meta.cull_known && (current_image_ || video_frame_) &&
              ((snapshot.info_overlay && still_shown) || flash > 0.0f)) {
            draw_cull_hud(fg, ImGui::GetFont(), cull_hud_of(snapshot.meta.rating, snapshot.meta.label),
                          view_x + view_w * 0.5f, view_y + view_h - pad, scale,
                          snapshot.info_overlay ? 1.0f : flash);
          }
          // Issue #581: what the view aids are showing, top-centre.
          if (still_shown) {
            char aids[64];
            gfx::view_aids_line(static_cast<gfx::clipping_mode>(snapshot.clipping),
                                static_cast<gfx::view_mode>(snapshot.view_mode), aids, sizeof(aids));
            draw_view_aids_label(fg, ImGui::GetFont(), aids, view_x + view_w * 0.5f, view_y + pad, scale);
          }
        }

        ImGui::Render();

        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)device_.native_queue();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (snapshot.blackout) {
          // Nothing but the black clear.
        } else if (video_frame_) {
          gfx::video_blit_params_mac vp;
          vp.pan_x = camera_.pan_x();
          vp.pan_y = camera_.pan_y();
          vp.zoom = camera_.zoom();
          vp.window_w = usable_window_w(snapshot);
          vp.window_h = usable_window_h(snapshot);
          vp.origin_x = canvas_origin_x(snapshot);
          vp.origin_y = static_cast<float>(snapshot.chrome_height_px);
          vp.image_w = static_cast<float>(video_frame_->width);
          vp.image_h = static_cast<float>(video_frame_->height);
          // The Video Editor's look: its turn on top of the clip's, mirror and crop.
          const edit::clip::frame_geometry g = video_geometry();
          const edit::clip::uv_crop uc = edit::clip::uv_crop_of(g);
          vp.rotation = g.turns;
          vp.mirror = (g.flip_h ? 1u : 0u) | (g.flip_v ? 2u : 0u);
          vp.crop_x = uc.origin[0];
          vp.crop_y = uc.origin[1];
          vp.crop_w = uc.size[0];
          vp.crop_h = uc.size[1];
          vp.adjust = !video_look_.light.identity();
          vp.adjust_u = video_light_;
          id<MTLTexture> luma_tex = (__bridge id<MTLTexture>)video_frame_->luma;
          vp.texture_w = static_cast<float>(luma_tex.width);
          vp.texture_h = static_cast<float>(luma_tex.height);
          video_blitter_.draw((__bridge void*)enc, video_frame_->luma, video_frame_->chroma,
                              video_frame_->colour, vp);
        } else if (survey_up) {
          // Issue #579: each cell its picture at fit, scissored to the cell, in
          // this one present. The file as it is: survey compares frames.
          for (int i = 0; i < survey_g.count; ++i) {
            const image::gpu_image_mac* img = survey_cell_image(snapshot, i);
            if (!img) continue;
            const survey_rect& cell = survey_g.cells[static_cast<std::size_t>(i)];
            const edit::placement pl = place_through(nullptr, img->width, img->height);
            gfx::blit_params_mac cp;
            cp.image_w = static_cast<float>(pl.cropped.w);
            cp.image_h = static_cast<float>(pl.cropped.h);
            cp.texture_w = static_cast<float>(img->texture_width ? img->texture_width : img->width);
            cp.texture_h = static_cast<float>(img->texture_height ? img->texture_height : img->height);
            for (int k = 0; k < 6; ++k) cp.uv_map[k] = pl.map.m[k];
            apply_adjust(nullptr, cp);
            cp.zoom = std::min(cell.w / cp.image_w, cell.h / cp.image_h);
            cp.pan_x = cp.image_w * 0.5f;
            cp.pan_y = cp.image_h * 0.5f;
            cp.window_w = cell.w;
            cp.window_h = cell.h;
            cp.origin_x = cell.x;
            cp.origin_y = cell.y;
            for (int k = 0; k < 3; ++k) cp.theme_background[k] = theme_rgb[k];
            cp.time_seconds = static_cast<float>(elapsed);
            cp.clipping = snapshot.clipping;
            cp.view_mode = snapshot.view_mode;
            const auto tw = static_cast<float>(drawable.texture.width);
            const auto th = static_cast<float>(drawable.texture.height);
            const float x0 = std::clamp(cell.x, 0.0f, tw);
            const float y0 = std::clamp(cell.y, 0.0f, th);
            const float x1 = std::clamp(cell.x + cell.w, x0, tw);
            const float y1 = std::clamp(cell.y + cell.h, y0, th);
            if (x1 - x0 < 1.0f || y1 - y0 < 1.0f) continue;
            [enc setScissorRect:MTLScissorRect{static_cast<NSUInteger>(x0), static_cast<NSUInteger>(y0),
                                               static_cast<NSUInteger>(x1 - x0), static_cast<NSUInteger>(y1 - y0)}];
            blitter_.draw((__bridge void*)enc, img->texture, cp);
          }
          [enc setScissorRect:MTLScissorRect{0, 0, drawable.texture.width, drawable.texture.height}];
        } else if (current_image_) {
          // Two-up compare: the blitter's triangle covers the drawable, so each
          // half is scissored to its own rect (the loupe does the same).
          const auto target_w = static_cast<float>(drawable.texture.width);
          const auto target_h = static_cast<float>(drawable.texture.height);
          const auto scissor_to = [&](float x, float y, float w, float h) {
            const float x0 = std::clamp(x, 0.0f, target_w);
            const float y0 = std::clamp(y, 0.0f, target_h);
            const float x1 = std::clamp(x + w, x0, target_w);
            const float y1 = std::clamp(y + h, y0, target_h);
            if (x1 - x0 < 1.0f || y1 - y0 < 1.0f) return false;
            [enc setScissorRect:MTLScissorRect{static_cast<NSUInteger>(x0),
                                               static_cast<NSUInteger>(y0),
                                               static_cast<NSUInteger>(x1 - x0),
                                               static_cast<NSUInteger>(y1 - y0)}];
            return true;
          };
          const bool split = compare_split_.valid && !show_previous;
          if (split) (void)scissor_to(view_x, view_y, view_w, view_h);
          gfx::blit_params_mac bp;
          bp.pan_x = camera_.pan_x();
          bp.pan_y = camera_.pan_y();
          bp.zoom = camera_.zoom();
          bp.window_w = usable_window_w(snapshot);
          bp.window_h = usable_window_h(snapshot);
          bp.origin_x = canvas_origin_x(snapshot);
          bp.origin_y = static_cast<float>(snapshot.chrome_height_px);
          // PR 10: the edited picture is what the camera frames; the texture is
          // sampled through the output -> source map.
          const edit::placement pl = place_image(*current_image_);
          const edit_view* ev = edit_for(current_image_->item_id);
          bp.image_w = static_cast<float>(pl.cropped.w);
          bp.image_h = static_cast<float>(pl.cropped.h);
          bp.texture_w = static_cast<float>(current_image_->texture_width ? current_image_->texture_width
                                                                           : current_image_->width);
          bp.texture_h = static_cast<float>(current_image_->texture_height ? current_image_->texture_height
                                                                            : current_image_->height);
          for (int i = 0; i < 6; ++i) bp.uv_map[i] = pl.map.m[i];
          bp.clip_to_source = ev && ev->keep_frame;
          for (int i = 0; i < 3; ++i) bp.theme_background[i] = theme_rgb[i];
          bp.time_seconds = static_cast<float>(elapsed);
          bp.clipping = snapshot.clipping;
          bp.view_mode = snapshot.view_mode;
          // PR 11: the colour kernel's uniforms, and the FP16 working texture
          // in place of the 8-bit one once it has landed for this still; until
          // then the same kernel runs on the 8-bit texture.
          apply_adjust(ev, bp);
          const bool use_working = !anim_frame_ && working_ && ev && ev->item != 0 &&
                                   working_->item == ev->item && working_->image.texture;
          if (use_working) {
            bp.texture_w = static_cast<float>(working_->image.texture_width);
            bp.texture_h = static_cast<float>(working_->image.texture_height);
          }
          // The previous still through its own placement. A same-size burst
          // keeps the camera so the pick is like for like; a different frame
          // is shown whole rather than at the wrong crop.
          const auto previous_params = [&](const image::gpu_image_mac& prev) {
            const edit::placement pp = place_image(prev);
            const edit_view* pev = edit_for(prev.item_id);
            gfx::blit_params_mac pb = bp;
            pb.image_w = static_cast<float>(pp.cropped.w);
            pb.image_h = static_cast<float>(pp.cropped.h);
            pb.texture_w = static_cast<float>(prev.texture_width ? prev.texture_width : prev.width);
            pb.texture_h = static_cast<float>(prev.texture_height ? prev.texture_height : prev.height);
            for (int i = 0; i < 6; ++i) pb.uv_map[i] = pp.map.m[i];
            pb.clip_to_source = pev && pev->keep_frame;
            apply_adjust(pev, pb);
            if (pb.image_w != bp.image_w || pb.image_h != bp.image_h) {
              pb.zoom = canvas::camera::fit_zoom(pb.image_w, pb.image_h, view_w, view_h);
              pb.pan_x = pb.image_w * 0.5f;
              pb.pan_y = pb.image_h * 0.5f;
            }
            return pb;
          };
          if (show_previous) {
            // Hold `\`.
            blitter_.draw((__bridge void*)enc, previous_image_->texture, previous_params(*previous_image_));
          } else {
            // One-click Enhance's result fading in over the photo it was made
            // from: the old one under, everything new at the fade's alpha.
            float result_alpha = 1.0f;
            if (result_fade_.active(elapsed) && previous_image_ && !anim_frame_ && !split) {
              blitter_.draw((__bridge void*)enc, previous_image_->texture, previous_params(*previous_image_));
              result_alpha = result_fade_.alpha(elapsed);
            }
            if (fade_from_ && !anim_frame_) {
              auto base = bp;
              // The preview covers the full image's output rectangle and uses
              // the same normalized edit map, even if its raster size differs.
              base.texture_w = static_cast<float>(fade_from_->width);
              base.texture_h = static_cast<float>(fade_from_->height);
              base.opacity = result_alpha;
              blitter_.draw((__bridge void*)enc, fade_from_->texture, base);
              bp.opacity = fade_.alpha(elapsed);
            }
            bp.opacity *= result_alpha;
            void* const shown =
                use_working ? working_->image.texture
                            : (anim_frame_ ? anim_frame_->texture : current_image_->texture);
            blitter_.draw((__bridge void*)enc, shown, bp);
            if (snapshot.loupe) {
              // Hold Z: the same texture again, through a second viewport -- a
              // camera change, not a decode (shell/loupe.h, shared with Windows).
              const loupe_box box = loupe_rect(snapshot, view_x, view_y, view_w, view_h);
              const loupe_camera lc =
                  loupe_view(box, view_x, view_y, view_w, view_h, bp.pan_x, bp.pan_y, bp.zoom);
              gfx::blit_params_mac lp = bp;
              lp.pan_x = lc.pan_x;
              lp.pan_y = lc.pan_y;
              lp.zoom = lc.zoom;
              lp.window_w = box.size;
              lp.window_h = box.size;
              lp.origin_x = box.x;
              lp.origin_y = box.y;
              lp.opacity = 1.0f;
              const auto target_w = static_cast<float>(drawable.texture.width);
              const auto target_h = static_cast<float>(drawable.texture.height);
              const float x0 = std::clamp(box.x, 0.0f, target_w);
              const float y0 = std::clamp(box.y, 0.0f, target_h);
              const float x1 = std::clamp(box.x + box.size, x0, target_w);
              const float y1 = std::clamp(box.y + box.size, y0, target_h);
              if (x1 - x0 >= 1.0f && y1 - y0 >= 1.0f) {
                [enc setScissorRect:MTLScissorRect{static_cast<NSUInteger>(x0),
                                                   static_cast<NSUInteger>(y0),
                                                   static_cast<NSUInteger>(x1 - x0),
                                                   static_cast<NSUInteger>(y1 - y0)}];
                blitter_.draw((__bridge void*)enc, shown, lp);
                [enc setScissorRect:MTLScissorRect{0, 0, drawable.texture.width,
                                                   drawable.texture.height}];
              }
            }
          }
          if (split && (pinned_image_ || previous_image_)) {
            // The previous still in the left half: a second draw of a texture
            // already resident, in this same present (shell/compare.h). The
            // camera is the current one's, linked as a fraction of each picture.
            // Issue #578: a pinned reference wins over the previous still.
            const image::gpu_image_mac& prev = pinned_image_ ? *pinned_image_ : *previous_image_;
            const edit::placement pp = place_image(prev);
            const edit_view* pev = edit_for(prev.item_id);
            gfx::blit_params_mac pb;
            pb.image_w = static_cast<float>(pp.cropped.w);
            pb.image_h = static_cast<float>(pp.cropped.h);
            pb.texture_w = static_cast<float>(prev.texture_width ? prev.texture_width : prev.width);
            pb.texture_h =
                static_cast<float>(prev.texture_height ? prev.texture_height : prev.height);
            for (int i = 0; i < 6; ++i) pb.uv_map[i] = pp.map.m[i];
            pb.clip_to_source = pev && pev->keep_frame;
            apply_adjust(pev, pb);
            const compare_camera lc =
                linked_camera(camera_.pan_x(), camera_.pan_y(), camera_.zoom(), bp.image_w,
                              bp.image_h, pb.image_w, pb.image_h, compare_split_.left_w, view_h);
            pb.pan_x = lc.pan_x;
            pb.pan_y = lc.pan_y;
            pb.zoom = lc.zoom;
            pb.window_w = compare_split_.left_w;
            pb.window_h = view_h;
            pb.origin_x = compare_split_.left_x;
            pb.origin_y = view_y;
            for (int i = 0; i < 3; ++i) pb.theme_background[i] = theme_rgb[i];
            pb.time_seconds = static_cast<float>(elapsed);
            pb.clipping = snapshot.clipping;
            pb.view_mode = snapshot.view_mode;
            if (scissor_to(compare_split_.left_x, view_y, compare_split_.left_w, view_h)) {
              blitter_.draw((__bridge void*)enc, prev.texture, pb);
            }
          }
          if (split) {
            [enc setScissorRect:MTLScissorRect{0, 0, drawable.texture.width,
                                               drawable.texture.height}];
          }
          if (before.valid) {
            // docs/design/20 "Compare": the before, left of the divider (all of
            // the view while Y is held), over the after through a scissor in
            // this same present. Its own texture through an identity
            // placement and no colour (the photo with no edit), or the side
            // still laid onto the after's frame (an Enhance result's source,
            // shell/compare_source.h source_map). The after's camera.
            const bool by_source = snapshot.before_after == 2;
            const image::gpu_image_mac& b = by_source ? side_->image : *current_image_;
            gfx::blit_params_mac pb = bp;
            pb.opacity = 1.0f;
            apply_adjust(nullptr, pb);
            pb.texture_w = static_cast<float>(b.texture_width ? b.texture_width : b.width);
            pb.texture_h = static_cast<float>(b.texture_height ? b.texture_height : b.height);
            if (by_source) {
              const compare_rect where{snapshot.before_rect[0], snapshot.before_rect[1], snapshot.before_rect[2],
                                       snapshot.before_rect[3]};
              const compare_map m =
                  source_map(bp.image_w, bp.image_h, static_cast<float>(b.width), static_cast<float>(b.height),
                             static_cast<compare_layout>(snapshot.before_layout), where);
              for (int i = 0; i < 6; ++i) pb.uv_map[i] = m.m[i];
              pb.clip_to_source = m.clip;
            } else {
              const edit::placement ip = place_through(nullptr, b.width, b.height);
              pb.image_w = static_cast<float>(ip.cropped.w);
              pb.image_h = static_cast<float>(ip.cropped.h);
              for (int i = 0; i < 6; ++i) pb.uv_map[i] = ip.map.m[i];
              pb.clip_to_source = false;
              // A crop or a turn changed the frame: the same region, as the
              // two-up links its halves.
              const compare_camera lc = linked_camera(bp.pan_x, bp.pan_y, bp.zoom, bp.image_w, bp.image_h,
                                                      pb.image_w, pb.image_h, view_w, view_h);
              pb.pan_x = lc.pan_x;
              pb.pan_y = lc.pan_y;
              pb.zoom = lc.zoom;
            }
            const float right = snapshot.before_whole ? view_x + view_w : before.divider_x;
            if (scissor_to(view_x, view_y, right - view_x, view_h)) {
              blitter_.draw((__bridge void*)enc, b.texture, pb);
            }
            [enc setScissorRect:MTLScissorRect{0, 0, drawable.texture.width, drawable.texture.height}];
          }
        }
        ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
        [enc endEncoding];
        [cb presentDrawable:drawable];
        [cb commit];

        if (warmed_up_ && !options_.start_animating) ++idle_stats_.presents;
        ++total_presents_;
        drag_log_.on_present(monotonic_seconds() - start, snapshot.chrome_live_resize != 0,
                             layer_.refresh_interval_seconds());
        // Issue #486. First marks win, so these cost a load after launch.
        mv::boot::mark(mv::boot::stage::first_frame);
        if (boot_pixel_due_) mv::boot::mark(mv::boot::stage::first_pixel);
        if (boot_full_due_) mv::boot::mark(mv::boot::stage::full_resolution);
        boot_pixel_due_ = boot_full_due_ = false;
        pacer_.frame_end(tick);
        if (!decision.live) painted_static_ = true;
        redraw_owed_ = false;
        commit_nav_present();
      }
    }

    // submit_image_load()'s job holds a raw (non-retaining) id<MTLDevice>
    // pointer, so it must be finished before device_.destroy() below, on
    // every exit path (soak completing here, not just an external stop()).
    // job_system::shutdown() is documented safe to call twice, so this does
    // not conflict with a caller's own shutdown (main_mac.mm's windowWillClose).
    // The loop has stopped presenting, so it is no longer busy: a background
    // pass waiting for it to go quiet (the folder tag pass, #291) finishes its
    // chunk instead of holding shutdown's join for ever. An animated --soak
    // over an opened file used to hang here, its report never written.
    mv::shell::g_present_busy.store(false, std::memory_order_relaxed);
    if (options_.jobs) options_.jobs->shutdown();

    if (warmed_up_) {
      idle_stats_.elapsed_seconds = monotonic_seconds() - measurement_start_seconds_;
      const double end_cpu = process_cpu_seconds();
      if (idle_start_cpu_seconds_ >= 0.0 && end_cpu >= idle_start_cpu_seconds_ &&
          idle_stats_.elapsed_seconds > 0.0) {
        idle_stats_.cpu_percent =
            (end_cpu - idle_start_cpu_seconds_) / idle_stats_.elapsed_seconds * 100.0;
      }
    }

    const auto final_stats = pacer_.stats();
    if (options_.soak_seconds > 0.0) {
      MV_LOG_INFO("soak: %llu frames over %.1f s, %llu dropped, source: %s",
                  static_cast<unsigned long long>(final_stats.frames), final_stats.elapsed_seconds,
                  static_cast<unsigned long long>(final_stats.dropped_frames),
                  gfx::metal_drop_source_label(final_stats.source));
      if (!write_json_report()) exit_code_ = 2;
      const bool passed = options_.start_animating ? final_stats.meets_pr16_gate()
                                                   : idle_stats_.meets_pr16_gate();
      if (options_.gate_exit_code && !(passed && soak_complete_ && measurement_valid_))
        exit_code_ = 1;
    }

    if (display_link_) {
      CAMetalDisplayLink* link = (__bridge_transfer CAMetalDisplayLink*)display_link_;
      link.paused = YES;
      [link removeFromRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];
      display_link_ = nullptr;
    }
    if (link_target_) {
      (void)(__bridge_transfer MvMetalLinkTarget*)link_target_;
      link_target_ = nullptr;
    }
    if (imgui_ready_) {
      ImGui_ImplMetal_Shutdown();
      imgui_ready_ = false;
    }
    current_image_.reset();
    previous_image_.reset();
    pinned_image_.reset();
    for (auto& c : survey_cells_) c.reset();  // issue #579
    fade_from_.reset();
    fade_.cancel();
    result_fade_.cancel();
    delete pending_image_.exchange(nullptr);
    working_.reset();  // PR 11: before device_.destroy()
    delete pending_working_.exchange(nullptr);
    brush_mask_.reset();  // S4a, likewise
    delete pending_brush_mask_.exchange(nullptr);
    side_.reset();  // docs/design/20 "Compare", likewise
    delete pending_side_.exchange(nullptr);
    // Joins the animation decode thread before device_.destroy() below, the
    // same ordering reason submit_image_load's job must finish first: its
    // make_texture_fn closure holds the raw MTLDevice pointer.
    anim_session_.reset();
    anim_frame_.reset();
    // Clips: the pool is already shut down here, so retire_media() closes on
    // this thread (we are exiting; there is no render loop left to protect).
    retire_media();
    if (pending_media* pm = pending_media_.exchange(nullptr)) {
      player::close_media(pm->source);
      delete pm;
    }
    video_blitter_.destroy();
    blitter_.destroy();
    layer_.destroy();
    device_.destroy();
    ImGui::DestroyContext();
  }

  // The loop above exits two ways: running_ went false (an external stop()
  // call — main_mac.mm's applicationShouldTerminate: already owns quitting
  // the app once this call returns) or a soak's `break` above completed on
  // its own with running_ still true (nothing else is going to ask the app
  // to quit, so the tail below must). Nothing between here and the loop
  // touches running_, so reading it now is equivalent to reading it right
  // after the loop exited, before teardown — just without the scoping
  // problem of declaring it inside the block above and using it after.
  const bool self_initiated_exit = running_.load(std::memory_order_acquire);

  finished_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  // Only self-terminate when nothing external asked us to stop: an
  // external stop() (main_mac.mm's applicationShouldTerminate:, mid its own
  // background-queue shutdown) already owns the one NSTerminateLater /
  // replyToApplicationShouldTerminate: cycle for this quit. Calling
  // [NSApp terminate:nil] again here would re-enter
  // applicationShouldTerminate: for a termination already in flight.
  if (self_initiated_exit) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [NSApp terminate:nil];
    });
  }
}

bool present_lab_mac::write_json_report() const noexcept {
  if (options_.json_report_path.empty()) return true;
  FILE* f = std::fopen(options_.json_report_path.c_str(), "wb");
  if (!f) {
    MV_LOG_ERROR("present_lab_mac: cannot write report");
    return false;
  }
  gfx::pace_json r;
  r.pace = pacer_.stats();
  r.idle = idle_stats_;
  r.static_run = !options_.start_animating;
  r.still_first_pixel_s = first_pixel_seconds_;
  r.still_full_s = full_seconds_;
  r.measurement_complete = soak_complete_ && measurement_valid_ && exit_code_ == 0;
  r.meets_gate = r.measurement_complete &&
                 (options_.start_animating ? r.pace.meets_pr16_gate() : r.idle.meets_pr16_gate());
  bool ok = gfx::write_pace_json(f, r);
  if (media_) {
    const auto v = media_->stats();
    ok = write_video_report(options_.json_report_path,
        {v.counters.presented, v.counters.dropped_late, v.counters.held_cadence,
         v.counters.held_starved, v.err_ms_p99, v.audio_master}) && ok;
  }
  return std::fclose(f) == 0 && ok;
}

}  // namespace mv::shell
