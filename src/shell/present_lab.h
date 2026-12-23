// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The present lab: PR 1's instrument, and the app's actual render thread.
//
// docs/design/10-roadmap.md, PR 1: "Win32 + DComp + Dear ImGui host, D3D11 device,
// flip-model waitable swapchain, per-monitor-v2 DPI, clear to a colour, F3
// frame-time overlay reading real present-to-present intervals."
//
// It stays in the tree as a debug harness. Under the D1 amendment this window
// and this swapchain ARE the app — PR 3 hosts WinUI chrome inside them rather
// than re-implementing presentation, so nothing here is throwaway.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "abi/native.h"
#include "canvas/camera.h"
#include "canvas/refinement.h"
#include "codec/anim.h"
#include "core/spsc_ring.h"
#include "gfx/blit.h"
#include "gfx/video_blit.h"
#include "gfx/device.h"
#include "gfx/pacer.h"
#include "gfx/swapchain.h"
#include "image/gpu_image.h"
#include "image/linear.h"
#include "image/tiles.h"
#include "mediaviewer/mediaviewer.h"
#include "shell/dino_game.h"
#include "shell/edit_view.h"
#include "shell/compare.h"
#include "shell/compare_source.h"
#include "shell/drag_frames.h"
#include "shell/home_theme.h"
#include "shell/input_state.h"

namespace mv::shell {

struct lab_options {
  // Run for this many seconds, write the JSON report, then exit. 0 = run until
  // the window is closed. This is what tools/frametime drives.
  double soak_seconds = 0.0;
  std::uint32_t av_soak_seconds = 0;
  std::wstring av_csv;
  std::wstring json_report_path;
  // With a soak, exit non-zero if the PR 1 gate did not hold. CI wants this;
  // a human running the lab does not.
  bool gate_exit_code = false;
  bool start_animating = false;
  // Soak only: once a still is up, pan it at 100 % across the whole image on
  // a fixed path (tiled pyramid / cached-image pan measurement). `--pan-soak`.
  bool scripted_pan = false;
  // --pane-drag-soak (docs/plans/edit-refresh.md §7 S1): the host drags the
  // right column's edge. While it does (input_snapshot::chrome_live_resize),
  // the lab pans the still at 100 % on the --pan-soak path for 10 s, then
  // fits it so the rest of the drag refits live, and logs every
  // present-to-present interval (drag_log()).
  bool pane_drag_soak = false;
  // Keep presenting while the window is in the background. `--browse-soak`
  // drives itself and must not stall if it is not the foreground window.
  bool present_when_inactive = false;
  bool overlay_visible = true;
};

// What the render thread is doing with an animated item, for the UI (Space,
// `,` `.`) and the slideshow. `none` means the item is not an animation.
enum class animation_state : std::uint8_t { none, playing, playing_forever, paused, finished };

class present_lab {
 public:
  present_lab() = default;
  ~present_lab();

  present_lab(const present_lab&) = delete;
  present_lab& operator=(const present_lab&) = delete;

  // The session owns decode jobs and the ready GPU image. Bound before start.
  void bind_session(mv_session_t session) noexcept { session_ = session; }

  // Called from the UI thread once the window exists.
  [[nodiscard]] expected start(HWND window, const lab_options& options) noexcept;

  // Signals the render thread and joins it. Safe to call twice.
  void stop() noexcept;

  // [ui-thread] Publishes the snapshot the render thread will consume next
  // frame. Never blocks.
  void publish(const input_snapshot& snapshot) noexcept { input_.publish(snapshot); }

  // [ui-thread][no-block] Wakes the render thread out of the idle wait.
  void wake() noexcept;

  // True once the render thread has stopped, for whatever reason — including
  // the soak finishing, which is how the UI thread knows to close the window.
  [[nodiscard]] bool finished() const noexcept {
    return finished_.load(std::memory_order_acquire);
  }

  // Valid after finished(). 0 when the gate held or no gate was requested.
  [[nodiscard]] int exit_code() const noexcept { return exit_code_; }

  // [any-thread][no-block] True while nothing is open or the camera is in fit
  // mode, as of the render thread's last input pass.
  [[nodiscard]] bool view_fitted() const noexcept {
    return view_fitted_.load(std::memory_order_relaxed);
  }

  // [any-thread][no-block] canvas::camera::kEdgeTop / kEdgeBottom: the
  // picture cannot pan further that way (both at fit or with nothing open).
  // The host turns a document's page on a scroll past an edge
  // (docs/design/04 "Pages").
  [[nodiscard]] unsigned scroll_edges() const noexcept {
    return scroll_edges_.load(std::memory_order_relaxed);
  }

  // [any-thread][no-block] The page_land_seq whose page the render thread has
  // put on screen (camera::turn_page applied). Stored after scroll_edges(), so
  // a host that sees its turn acknowledged reads the new page's edges
  // (canvas/document_scroll.h waits on this before turning again).
  [[nodiscard]] std::uint32_t page_land_ack() const noexcept {
    return page_land_ack_.load(std::memory_order_acquire);
  }

  // [any-thread][no-block] True while a still (not a clip) is on the canvas.
  [[nodiscard]] bool showing_still() const noexcept {
    return showing_still_.load(std::memory_order_relaxed);
  }

  // [any-thread][no-block] Media size and target zoom for the status line.
  [[nodiscard]] std::uint32_t status_width() const noexcept {
    return status_width_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint32_t status_height() const noexcept {
    return status_height_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint32_t status_zoom_percent() const noexcept {
    return status_zoom_pct_.load(std::memory_order_relaxed);
  }

  // [any-thread][no-block] PR 10: the full-resolution size of the still on the
  // canvas, if it is the item whose path hashes to `item_key`. What the edit
  // session constrains a crop against (it needs the aspect, before any edit).
  [[nodiscard]] bool still_size(std::uint64_t item_key, std::uint32_t* w, std::uint32_t* h) const noexcept {
    if (item_key == 0 || shown_key_.load(std::memory_order_acquire) != item_key) return false;
    *w = shown_w_.load(std::memory_order_relaxed);
    *h = shown_h_.load(std::memory_order_relaxed);
    return *w > 0 && *h > 0;
  }

  // PR 11: the FP16 working texture (image/linear.h, D6) of the still being
  // adjusted. [worker thread] Creates an immutable R16G16B16A16_FLOAT texture
  // from `img` on the render thread's device (free-threaded, created with
  // D3D11_SUBRESOURCE_DATA — docs/design/02) and queues it for the edit_view slot
  // (`item`, `generation`). False when there is no device or the create
  // failed. The render thread picks it up with a try_lock: it never waits.
  [[nodiscard]] bool upload_working(const image::linear_image& img, std::uint64_t item,
                                    std::uint32_t generation) noexcept;
  // [any-thread][no-block] Releases it: the item changed, or nothing needs it.
  void drop_working() noexcept;

  // [worker thread] docs/plans/edit-refresh.md S4a: the Remove brush's committed
  // strokes (shell/brush_mask.h) for the still `item` (its item_key), built
  // for mask `epoch`, as an immutable R8G8B8A8_UNORM texture
  // (gfx::create_overlay_texture, D3D11_SUBRESOURCE_DATA on the free-threaded
  // device), handed to the render thread by an atomic exchange, never a lock
  // it waits on. False when there is no device or the create failed.
  [[nodiscard]] bool upload_brush_mask(const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height,
                                       std::uint64_t item, std::uint32_t epoch) noexcept;
  // [any-thread] Releases it (the brush was cleared or forgotten).
  void drop_brush_mask() noexcept;

  // [any-thread][no-block] PR 30: the input_snapshot::canvas_window the
  // swapchain is in now (0 = the viewer's window). The host waits for this to
  // leave the Video Editor's window before it destroys that window.
  [[nodiscard]] std::uint64_t canvas_window() const noexcept {
    return canvas_window_now_.load(std::memory_order_acquire);
  }

  // [any-thread][no-block] The animated item's state, as of the last frame.
  [[nodiscard]] animation_state animation() const noexcept {
    return static_cast<animation_state>(anim_state_.load(std::memory_order_relaxed));
  }

  // Time from mark_navigation() (call it immediately before mv_folder_select)
  // to the present that first draws the new still. `cached` means that texture
  // was already the full-resolution image, not a preview. Seq 0 means the
  // 64-sample log is full. UI thread marks; the render thread fills the sample.
  // `full_ms` is to the first full-resolution texture of it (the same as
  // ready_ms when cached); it can land after navigation_done, and
  // navigation_full says when it has.
  struct nav_sample {
    double ready_ms = -1.0;
    double present_ms = -1.0;
    double refresh_ms = 0.0;
    double full_ms = -1.0;
    int cached = 0;
    int valid = 0;
  };
  // --pane-drag-soak: what the render thread presented during the drag. [any thread]
  [[nodiscard]] const drag_frame_log& drag_log() const noexcept { return drag_log_; }

  [[nodiscard]] std::uint64_t mark_navigation() noexcept;
  [[nodiscard]] bool navigation_done(std::uint64_t seq) const noexcept;
  [[nodiscard]] bool navigation_full(std::uint64_t seq) const noexcept;
  [[nodiscard]] nav_sample navigation_sample(std::uint64_t seq) const noexcept;

 private:
  void render_thread_main() noexcept;
  [[nodiscard]] expected rebuild_device() noexcept;
  void draw_frame(const input_snapshot& snapshot, double elapsed_seconds) noexcept;
  void draw_overlay(const input_snapshot& snapshot) noexcept;
  // Loupe frame, hold-previous label, info line. ImGui, same present.
  void draw_view_overlays(const input_snapshot& snapshot) noexcept;
  // Text in images: the selection's highlight, and canvas_map for the host.
  void draw_text_overlay(const input_snapshot& snapshot) noexcept;
  bool write_json_report() const noexcept;

 public:
  // [any-thread] What the eyedropper last read, as `#RRGGBB  rgb(r, g, b)  x y`;
  // empty when it is off or the cursor is not over a readable still.
  // [any-thread] Text in images (docs/design/16): where the still was last
  // drawn, for the host's hit-test.
  [[nodiscard]] canvas_map still_map() const {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    return still_map_;
  }
  [[nodiscard]] std::string eyedropper_text() const {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    return eye_text_;
  }
  // [any-thread] docs/design/20 "Compare": where the before/after split was
  // last drawn (shell/compare_source.h), for the host's divider hit-test and
  // drag; !valid while none is drawn.
  [[nodiscard]] compare_frame compare_frame_now() const {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    return compare_frame_;
  }

 private:
  // Eyedropper (PR 9). Image textures are immutable GPU memory, so one texel is
  // copied into a 1x1 staging texture and mapped with DO_NOT_WAIT on a later
  // frame: the render thread never stalls on the GPU (rule 1).
  struct eyedropper_sample {
    const void* texture = nullptr;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint8_t rgba[4] = {};
    bool valid = false;    // rgba holds the texel for (texture, x, y)
    bool pending = false;  // a copy is in flight into staging
  };
  eyedropper_sample eye_;
  gfx::com_ptr<ID3D11Texture2D> eye_staging_;
  mutable std::mutex eye_mutex_;
  canvas_map still_map_;  // under eye_mutex_
  compare_frame compare_frame_;  // under eye_mutex_
  std::string eye_text_;
  std::uint32_t seen_meta_seq_ = 0;
  std::uint8_t seen_view_flags2_ = 0;
  float seen_eye_x_ = -1.0f;
  float seen_eye_y_ = -1.0f;

  HWND window_ = nullptr;
  // PR 30 (docs/design/21): the window the swapchain is in now (render thread only):
  // window_, or the Video Editor's preview while it borrows the canvas.
  HWND canvas_host_ = nullptr;
  bool resize_pending_ = false;
  std::atomic<std::uint64_t> canvas_window_now_{0};
  lab_options options_{};
  mv_session_t session_ = nullptr;

  gfx::device device_;
  gfx::swapchain swapchain_;
  gfx::pacer pacer_;
  gfx::blitter blitter_;
  gfx::video_blitter video_blitter_;
  player::video_frame current_video_{};
  bool video_active_ = false;
  // A clip is open on the session — true before its first frame exists, which
  // is the window in which the canvas must not paint the empty-window welcome.
  bool video_open_ = false;
  // The item selected at open_error_generation_ failed to open; the canvas
  // shows the error card (error_screen.h) while nothing else is on screen.
  // Held across the next navigation like a clip, so it never flashes the
  // welcome on the way to the next file.
  bool open_error_ = false;
  std::uint32_t open_error_generation_ = 0;
  status open_error_status_ = status::ok;
  // < 0: no gap in progress. Set the first tick the on-screen clip's (or the
  // error card's) generation goes stale (next/prev between two videos): the old texture
  // keeps presenting past that point instead of being blanked immediately,
  // since opening the next clip (demux + hwdecode device copy) is real
  // latency, not an instant swap. A new frame or a new still overwrites
  // current_video_ on arrival and clears the gap on its own; this deadline
  // only forces the old frame down if nothing ever lands (a broken file,
  // a non-video neighbour) so the canvas does not hold a stale clip forever.
  double video_gap_deadline_ = -1.0;
  // 0 when nothing is open. These used to dereference current_image_ whenever
  // no video texture was live and relied on every caller checking first — the
  // same shape as the F3 crash, one guard away from being the same bug.
  // PR 10: a still's size is its *edited* size (a quarter turn swaps it, a
  // crop shrinks it): the camera frames what the edit shows.
  // A clip's size is the picture as DISPLAYED: a 90 / 270 degree container
  // matrix (a portrait phone clip) swaps the coded width and height.
  // The Video Editor's look (edit/clip_look.h) turns, mirrors and crops it.
  [[nodiscard]] edit::clip::frame_geometry video_geometry() const noexcept {
    return edit::clip::geometry_of(current_video_.width, current_video_.height,
                                   static_cast<int>(current_video_.rotation & 3u) * 90, video_look_);
  }
  float media_width() const {
    if (current_video_.texture) return static_cast<float>(video_geometry().out_w);
    return current_image_ ? static_cast<float>(place_image(*current_image_).cropped.w) : 0.0f;
  }
  float media_height() const {
    if (current_video_.texture) return static_cast<float>(video_geometry().out_h);
    return current_image_ ? static_cast<float>(place_image(*current_image_).cropped.h) : 0.0f;
  }
  // PR 10 edit geometry (shell/edit_view.h). The snapshot's slot for `img`, or
  // null; `img` placed through it (identity when there is none).
  [[nodiscard]] const edit_view* edit_for(const image::gpu_image& img) const noexcept {
    return match_edit(edit_slots_, img.item_key, img.view_generation);
  }
  [[nodiscard]] edit::placement place_image(const image::gpu_image& img) const noexcept {
    return place_through(edit_for(img), img.width, img.height);
  }
  void draw_crop_overlay(const input_snapshot& snapshot) noexcept;
  // PR 11 working texture. `working_` is render-thread only; the other three
  // are the hand-over, under a mutex the render thread only ever try_locks.
  struct working_texture {
    gfx::com_ptr<ID3D11ShaderResourceView> srv;
    ID3D11Device* device = nullptr;  // identity only: a rebuilt device drops it
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t item = 0;
    std::uint32_t generation = 0;
  };
  std::unique_ptr<working_texture> working_;
  std::mutex working_mutex_;
  std::unique_ptr<working_texture> working_incoming_;
  bool working_drop_ = false;
  bool take_working() noexcept;  // render thread: true when what it draws changed
  // S4a brush tint. `brush_mask_` is render-thread only; the pending pointer
  // is exchanged, so a worker handing one over never makes the render thread
  // skip it for a frame.
  struct brush_mask_texture {
    gfx::com_ptr<ID3D11ShaderResourceView> srv;
    ID3D11Device* device = nullptr;  // identity only: a rebuilt device drops it
    std::uint64_t item = 0;
    std::uint32_t epoch = 0;
  };
  std::atomic<brush_mask_texture*> pending_brush_mask_{nullptr};
  std::atomic<bool> drop_brush_mask_{false};
  std::unique_ptr<brush_mask_texture> brush_mask_;
  bool take_brush_mask() noexcept;  // render thread: true when what it draws changed
  // The working texture if it belongs to `ev` (the shown still's slot).
  [[nodiscard]] const working_texture* working_for(const edit_view* ev) const noexcept {
    if (!working_ || !ev || ev->item == 0) return nullptr;
    if (working_->item != ev->item || working_->generation != ev->generation) return nullptr;
    return working_->device == device_.d3d() ? working_.get() : nullptr;
  }
  // The device workers upload on. Copied (AddRef) under the lock, used after it.
  std::mutex upload_device_mutex_;
  gfx::com_ptr<ID3D11Device> upload_device_;
  // Records the still that just became current: its slot, and its size for
  // still_size(). Called wherever current_image_ takes a published image.
  void note_still_landed() noexcept;
  void note_nav_image(const image::gpu_image& ready) noexcept;
  void note_nav_full(const image::gpu_image& landed) noexcept;
  void commit_nav_present() noexcept;
  std::atomic<std::uint64_t> nav_seq_{0};
  std::atomic<std::int64_t> nav_qpc_{0};
  std::atomic<std::uint64_t> nav_done_seq_{0};
  std::atomic<std::uint64_t> nav_full_seq_{0};
  nav_sample nav_samples_[64]{};
  std::uint64_t nav_latched_seq_ = 0;
  std::int64_t nav_latch_qpc_ = 0;
  double nav_ready_ms_ = -1.0;
  std::uint64_t nav_key_ = 0;
  int nav_cached_ = 0;
  bool nav_have_ready_ = false;
  edit_view edit_slots_[2];   // copied from the snapshot each iteration
  edit_view applied_edit_{};  // what the current still was last fitted with
  // docs/plans/edit-refresh.md S3: a tool's label or pulse was drawn while live;
  // one more frame clears it once its deadline passes.
  bool tool_hud_drawn_ = false;
  bool cull_hud_drawn_ = false;  // issue #582: the cull flash was on the last frame
  std::atomic<std::uint64_t> shown_key_{0};
  std::atomic<std::uint32_t> shown_w_{0};
  std::atomic<std::uint32_t> shown_h_{0};
  canvas::camera camera_;
  mv::abi::gpu_image_ptr current_image_;
  // docs/design/04 step 4, preview → full: the texture a refinement replaced, drawn
  // under the incoming one while `fade_` runs, then released.
  mv::abi::gpu_image_ptr fade_from_;
  canvas::crossfade fade_;
  // One-click Enhance's result cross-fading in over previous_image_, and the
  // host's last request taken (input_snapshot.result_fade_ms).
  canvas::crossfade result_fade_;
  std::uint64_t seen_result_fade_ms_ = 0;
  // A preview sharper than a tiled image's overview stays under its tiles until
  // the item changes, so the swap to the tiled pyramid never blurs first.
  mv::abi::gpu_image_ptr refine_base_;
  std::span<const gfx::tile_quad> tile_draws_;  // tiles_frame, this frame only
  std::uint64_t seen_tile_seq_ = 0;
  std::uint64_t refinements_ = 0;
  std::uint64_t stale_drops_ = 0;
  // PR 7 verify, "the full decode replaces it without a visible pop" — the
  // measurable half of it, so a report can fail a pop instead of a person
  // squinting at a RAW. A pop is one of three things, and each has a counter:
  //   * the view jumping — refine_max_edge_shift_px_ / refine_max_scale_step_
  //   * the fade not running to its end, i.e. a hard cut — started vs completed
  //   * a dropped frame inside the fade window — refine_fade_dropped_
  // A refinement that never started a fade is not a pass either: it would read
  // as zero shift and zero drops. The gate requires started >= 1.
  std::uint64_t refine_fades_started_ = 0;
  std::uint64_t refine_fades_completed_ = 0;
  std::uint64_t refine_fades_cancelled_ = 0;
  std::uint64_t refine_fade_frames_ = 0;   // frames recorded while a fade ran
  std::uint64_t refine_fade_dropped_ = 0;  // pacer drops inside fade windows
  std::uint64_t refine_fade_drops_at_start_ = 0;
  bool refine_fade_running_ = false;
  // Worst corner displacement (px) of the picture's on-screen rectangle across
  // a refinement, and the worst ratio of its on-screen width. 0 and 1 when
  // nothing refined.
  double refine_max_edge_shift_px_ = 0.0;
  double refine_max_scale_step_ = 1.0;
  // Render thread only: the refinement branch and every site that drops a fade.
  void refine_fade_begun() noexcept;
  void refine_fade_abandoned() noexcept;
  void refine_fade_tick(double elapsed) noexcept;
  // --json: seconds since the render thread started (so, for --open, since
  // launch) at which the last item showed its first pixel, its
  // full-quality publish, and (tiled) the first frame with every visible tile.
  double item_start_seconds_ = -1.0;
  double first_pixel_seconds_ = -1.0;
  double full_seconds_ = -1.0;
  // Issue #486: the boot timeline's first_pixel / full_resolution are marked
  // on the present that shows them, not when the texture lands.
  bool boot_pixel_due_ = false;
  bool boot_full_due_ = false;
  double tiles_complete_seconds_ = -1.0;
  double scripted_pan_start_ = -1.0;
  drag_frame_log drag_log_;
  double drag_pan_start_ = -1.0;  // --pane-drag-soak: the drag's pan began
  bool drag_pan_done_ = false;
  // The last different still that was on screen, for hold `\` (docs/design/16). Kept
  // here, so showing it is a draw of a texture already in VRAM — never a
  // second session or an mv_image_open.
  mv::abi::gpu_image_ptr previous_image_;
  // Animation (docs/design/04): the current frame in its own slot, like current_video_
  // — never current_image_, so hold-previous and the camera are not touched per
  // frame. Frame 0 arrived as the still and fitted the camera once.
  mv::abi::gpu_image_ptr anim_frame_;
  codec::frame_schedule anim_schedule_;
  // Review note 44: animation cadence for the --json report, across the whole
  // run (the schedule resets per item). Render thread only.
  std::uint64_t anim_frames_shown_ = 0;   // taken on the schedule, not by stepping
  std::uint64_t anim_delay_sum_ms_ = 0;   // of those frames' file delays
  std::uint64_t anim_late_total_ = 0;     // frames that restarted the cadence
  std::uint32_t anim_generation_ = 0;
  std::uint32_t anim_index_ = 0;
  std::uint32_t seen_anim_toggle_seq_ = 0;
  std::int64_t seen_anim_steps_ = 0;
  bool anim_finished_ = false;
  bool anim_seeking_ = false;  // take the next frame even though paused
  bool anim_live_ = false;
  // Review must-have A, on the instrument: how many times hold-previous's
  // texture changed. Playing an animation must leave this where it was.
  std::uint32_t previous_image_changes_ = 0;
  // `|` two-up compare (issue #208, shell/compare.h): this frame's split of the
  // canvas, or !valid for one-up. The camera frames the current still in the
  // right half; the left half is previous_image_ through linked_camera.
  compare_split compare_split_;
  // Issue #578: P's pinned reference for the left half (a share of the still
  // that was on screen, never a decode), and the pin edge last seen. One held
  // texture outside the LRU's accounting, at most; a tiled still's overview only.
  mv::abi::gpu_image_ptr pinned_image_;
  std::uint32_t seen_compare_pin_seq_ = 0;
  // Presented frames that drew both halves, for the --json report: a compare
  // soak must show it measured two draws, not one.
  std::uint64_t compare_frames_ = 0;
  // Splits the canvas for compare (or undoes it) on the render thread's copy
  // of the snapshot, refitting a fitted / filled camera when the split moves.
  // True when the split changed (one more frame).
  bool apply_compare_split(input_snapshot& snapshot, std::uint32_t host_chrome_left) noexcept;
  // The Video Editor's look from the snapshot; a fitted clip refits. True when it changed.
  bool apply_video_look(const input_snapshot& snapshot) noexcept;
  edit::clip::look video_look_{};
  edit::adjust_uniforms video_light_{};  // uniforms_of(video_look_.light)
  // The previous still in the left half of the split (or, in a --pan-soak,
  // the current one, so the soak measures two full draws with one file).
  void draw_compare_left(const input_snapshot& snapshot, double elapsed,
                         const float theme_rgb[3]) noexcept;
  // Issue #579: survey's cells, one blit each into its own viewport, and the
  // fitted picture rects the overlay rings (shell/survey.h).
  void draw_survey(const input_snapshot& snapshot, double elapsed, const float theme_rgb[3]) noexcept;
  [[nodiscard]] const image::gpu_image* survey_cell_image(const input_snapshot& snapshot, int i) const noexcept;
  std::array<mv::abi::gpu_image_ptr, 9> survey_cells_;
  std::uint64_t survey_token_ = 0;
  // docs/design/20 "Compare": the before/after split. `side_image_` is the
  // session's side still (mv::abi::take_side_still: an Enhance result's
  // source) and the request it answers; `seen_before_` the split last drawn,
  // so a change of it is one redraw and nothing else is. Render thread only.
  mv::abi::gpu_image_ptr side_image_;
  std::uint64_t side_token_ = 0;
  struct before_seen {
    std::uint8_t mode = 0, layout = 0;
    bool whole = false, hot = false;
    float split = 0.5f;
    std::uint64_t token = 0;
    float rect[4] = {};
  };
  before_seen seen_before_{};
  [[nodiscard]] bool before_changed(const input_snapshot& s) noexcept;
  // The split this frame draws, or none.
  [[nodiscard]] compare_frame before_frame(const input_snapshot& s) const noexcept;
  // The before, left of the divider (all of the view while Y is held), over
  // the after in the current viewport.
  void draw_before(const input_snapshot& snapshot, const compare_frame& f, double elapsed,
                   const float theme_rgb[3]) noexcept;
  std::uint8_t seen_view_flags_ = 0;
  std::uint8_t seen_clipping_ = 0;   // issue #581
  std::uint8_t seen_view_mode_ = 0;
  // Issue #408: the theme's tokens (one redraw when they change) and the
  // home's ground effect, which ticks at 10 Hz by its rest rule.
  home_theme seen_home_{};
  bool seen_home_valid_ = false;
  std::uint32_t seen_pointer_seq_ = 0;
  home_ground_clock ground_;
  double ground_every_ = 0.0;  // seconds between ticks now; 0 = resting
  bool ground_tick_ = false;     // a tick is due this pass (may present while behind)
  std::int32_t seen_loupe_steps_x_ = 0;
  std::int32_t seen_loupe_steps_y_ = 0;
  std::uint32_t seen_marked_count_ = 0;
  bool seen_blackout_ = false;
  std::uint32_t seen_item_index_ = 0;
  std::uint32_t seen_item_count_ = 0;

  publish_slot<input_snapshot> input_;
  std::thread render_thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> finished_{false};
  std::atomic<bool> view_fitted_{true};
  std::atomic<unsigned> scroll_edges_{3};
  std::atomic<std::uint32_t> page_land_ack_{0};
  std::uint32_t seen_page_land_seq_ = 0;
  std::atomic<bool> showing_still_{false};
  std::atomic<std::uint8_t> anim_state_{0};
  std::atomic<std::uint32_t> status_width_{0};
  std::atomic<std::uint32_t> status_height_{0};
  std::atomic<std::uint32_t> status_zoom_pct_{0};
  HANDLE wake_event_ = nullptr;
  HANDLE ready_event_ = nullptr;
  std::atomic<int> start_error_{0};
  int exit_code_ = 0;

  // Render-thread-only state.
  bool overlay_visible_ = true;
  bool animating_ = true;
  bool occluded_ = false;
  bool imgui_ready_ = false;
  bool warmed_up_ = false;
  bool measurement_valid_ = true;
  bool soak_complete_ = false;
  std::uint64_t total_presents_ = 0;
  bool was_presenting_ = false;
  bool painted_static_ = false;
  bool live_presenting_ = false;  // this frame: sweep, springs, or input tail
  // docs/design/17 "Yield policy": the last dropped frame, which holds the busy
  // signal for background add-on work for two seconds.
  std::uint64_t busy_drops_seen_ = 0;
  double busy_drop_at_ = -1.0e9;
  input_cursor input_cursor_;
  gfx::idle_stats idle_stats_;
  std::int64_t measurement_start_qpc_ = 0;
  double idle_start_cpu_seconds_ = -1.0;
  std::uint32_t seen_overlay_seq_ = 0;
  std::uint32_t seen_animation_seq_ = 0;
  // Space on an empty window runs the runner (dino_game.h); a soak keeps the
  // judder sweep, which the frame-time gate depends on.
  bool sweep_mode_ = false;
  dino_game game_;
  std::uint32_t seen_game_exit_seq_ = 0;
  std::uint32_t seen_game_view_seq_ = 0;
  double last_game_elapsed_ = 0.0;
  std::uint32_t seen_reset_seq_ = 0;
  std::uint32_t seen_resize_seq_ = 0;
  std::uint32_t seen_refit_seq_ = 0;
  std::uint32_t seen_display_seq_ = 0;
  std::uint32_t seen_fit_seq_ = 0;
  std::uint32_t seen_one_seq_ = 0;
  std::uint32_t seen_zoom_in_seq_ = 0;
  std::uint32_t seen_zoom_out_seq_ = 0;
  std::uint32_t seen_zoom_preset_seq_ = 0;
  std::uint32_t seen_fill_seq_ = 0;
  std::uint32_t seen_af_focus_seq_ = 0;  // issue #209, Shift+Z
  std::uint32_t seen_discard_seq_ = 0;
  double animation_phase_ = 0.0;
  double last_input_time_ = -1.0;  // < 0: no input yet, do not fake a 500 ms tail
  float last_mouse_x_ = 0.0f;
  float last_mouse_y_ = 0.0f;
  bool was_left_down_ = false;
};

}  // namespace mv::shell
