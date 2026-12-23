// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/present_lab.h"
#include "core/boot_timeline.h"
#include "shell/video_report.h"
#include "shell/tool_overlay.h"
#include "shell/compare_overlay.h"
#include "shell/dino_draw.h"
#include "shell/error_screen.h"
#include "shell/af_focus.h"
#include "shell/compare.h"
#include "shell/cull_hud_draw.h"
#include "shell/survey.h"
#include "shell/survey_draw.h"
#include "shell/home_ground.h"
#include "shell/loupe.h"
#include "shell/welcome_screen.h"

#include <imgui.h>
#include <imgui_impl_dx11.h>

#include <avrt.h>

#include <algorithm>
#include <iterator>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include <mediaviewer/mediaviewer_addon.h>

#include "abi/native.h"
#include "codec/format.h"
#include "core/trace.h"
#include "gfx/present_policy.h"
#include "gfx/texture.h"
#include "gfx/view_aids.h"

namespace mv::shell {

namespace {

// Discarded before measurement begins. Long enough for DWM to pick the window
// up and for the font atlas to land; short enough that a 60 s soak is still a
// 60 s soak.
constexpr double kWarmupSeconds = 1.0;

std::int64_t qpc_now() noexcept {
  LARGE_INTEGER t{};
  ::QueryPerformanceCounter(&t);
  return t.QuadPart;
}

double qpc_seconds(std::int64_t ticks) noexcept {
  static const double inv = [] {
    LARGE_INTEGER f{};
    ::QueryPerformanceFrequency(&f);
    return 1.0 / static_cast<double>(f.QuadPart);
  }();
  return static_cast<double>(ticks) * inv;
}

double process_cpu_seconds() noexcept {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1.0;
  const auto ticks = [](FILETIME t) {
    return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  };
  return static_cast<double>(ticks(kernel) + ticks(user)) / 10000000.0;
}

// Usable canvas below the command-bar strip. Camera, blit, and wheel-toward
// all share this rect so a fitted image is not hidden under the island.
struct canvas_view {
  float x = 0.0f;
  float y = 0.0f;
  float w = 1.0f;
  float h = 1.0f;
};

// Gap between the photo and the filmstrip (and a smaller one under the bar)
// so chrome never sits on the pixels.
constexpr float kCanvasGutterDip = 16.0f;

canvas_view usable_canvas(const input_snapshot& s) noexcept {
  canvas_view v;
  v.w = static_cast<float>(s.width);
  v.h = static_cast<float>(s.height);
  const float left = static_cast<float>(s.chrome_left_px);
  if (left > 0.0f && left < v.w) {
    v.x = left;
    v.w -= left;
  }
  // PR 29 (docs/design/20): a docked right pane (the Edit workspace). The picture is
  // framed beside it; the swapchain still spans the client, so docking is a
  // refit on the same present path, never a resize.
  const float right = static_cast<float>(s.chrome_right_px);
  if (right > 0.0f && right < v.w) v.w -= right;
  const float scale = s.dpi_scale > 0.0f ? s.dpi_scale : 1.0f;
  const float gutter = kCanvasGutterDip * scale;
  const float top = static_cast<float>(s.chrome_height_px);
  const float bottom = static_cast<float>(s.chrome_bottom_px);
  if (top > 0.0f && top < v.h) {
    v.y = top + gutter;
    v.h -= top + gutter;
  }
  if (bottom > 0.0f && bottom < v.h) v.h -= bottom + gutter;
  if (v.h < 1.0f) v.h = 1.0f;
  return v;
}

// Hold-Z loupe (shell/loupe.h, shared with the Metal lab) in this lab's canvas rect.
loupe_box loupe_rect(const input_snapshot& s, const canvas_view& v) noexcept {
  return mv::shell::loupe_rect(s, v.x, v.y, v.w, v.h);
}

const char* drop_source_label(gfx::drop_source s) noexcept {
  switch (s) {
    case gfx::drop_source::frame_statistics:   return "DXGI frame statistics";
    case gfx::drop_source::interval_heuristic: return "QPC intervals (weaker)";
    case gfx::drop_source::none:               return "no data";
  }
  return "unknown";
}

// Feeds ImGui from our own snapshot rather than from a window procedure. See
// the note in input_state.h for why the Win32 backend is not used.
void feed_imgui(const input_snapshot& s, float delta_seconds, float wheel) noexcept {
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

}  // namespace

present_lab::~present_lab() { stop(); }

expected present_lab::start(HWND window, const lab_options& options) noexcept {
  window_ = window;
  options_ = options;
  overlay_visible_ = options.overlay_visible;
  animating_ = options.start_animating;
  sweep_mode_ = options.soak_seconds > 0.0;
  if (options.pane_drag_soak) drag_log_.arm();

  wake_event_ = ::CreateEventW(nullptr, FALSE /*auto-reset*/, FALSE, nullptr);
  if (!wake_event_) return err(status::internal);
  ready_event_ = ::CreateEventW(nullptr, TRUE /*manual-reset*/, FALSE, nullptr);
  if (!ready_event_) return err(status::internal);

  running_.store(true, std::memory_order_release);
  render_thread_ = std::thread([this] { render_thread_main(); });
  // Wait until the render thread has a device (or has failed to make one).
  // Opening a file from argv right after start() needs the device already
  // attached, otherwise the first decode uploads nowhere.
  ::WaitForSingleObject(ready_event_, INFINITE);
  if (start_error_.load(std::memory_order_acquire) != 0) return err(status::internal);
  return {};
}

void present_lab::stop() noexcept {
  // The render thread can stop itself; always join a joinable thread.
  running_.store(false, std::memory_order_release);
  wake();
  if (render_thread_.joinable()) render_thread_.join();
  delete pending_brush_mask_.exchange(nullptr);  // S4a: a hand-off the thread never took
  if (wake_event_) {
    ::CloseHandle(wake_event_);
    wake_event_ = nullptr;
  }
  if (ready_event_) {
    ::CloseHandle(ready_event_);
    ready_event_ = nullptr;
  }
}

void present_lab::wake() noexcept {
  if (wake_event_) ::SetEvent(wake_event_);
}

// --- PR 7 no-pop instrument -------------------------------------------------
// docs/design/10 PR 7: "the full decode replaces it without a visible pop". A person
// still has to look at a RAW once; these three make the rest of it a number in
// the report, so a hard cut, a jumped view or a stutter inside the fade fails a
// gate instead of passing quietly. Render thread only.
void present_lab::refine_fade_begun() noexcept {
  // A fade that starts while one is running is the same pop, counted honestly:
  // the one it interrupts never reached alpha 1.
  if (refine_fade_running_) ++refine_fades_cancelled_;
  ++refine_fades_started_;
  refine_fade_running_ = true;
  refine_fade_drops_at_start_ = pacer_.dropped_frames_so_far();
}

void present_lab::refine_fade_abandoned() noexcept {
  if (!refine_fade_running_) return;
  ++refine_fades_cancelled_;
  refine_fade_running_ = false;
}

void present_lab::refine_fade_tick(double elapsed) noexcept {
  if (!refine_fade_running_) return;
  if (fade_.active(elapsed)) {
    ++refine_fade_frames_;
    return;
  }
  // Reached alpha 1 on real time: the swap is finished, not cut short.
  ++refine_fades_completed_;
  refine_fade_running_ = false;
  const std::uint64_t now = pacer_.dropped_frames_so_far();
  if (now > refine_fade_drops_at_start_) refine_fade_dropped_ += now - refine_fade_drops_at_start_;
}

bool present_lab::upload_working(const image::linear_image& img, std::uint64_t item,
                                 std::uint32_t generation) noexcept {
  if (!img.valid() || item == 0) return false;
  gfx::com_ptr<ID3D11Device> device;
  {
    std::lock_guard<std::mutex> lock(upload_device_mutex_);
    device = upload_device_;
  }
  if (!device) return false;
  D3D11_TEXTURE2D_DESC td{};
  td.Width = img.width;
  td.Height = img.height;
  td.MipLevels = 1;
  td.ArraySize = 1;
  // FP16 linear, not _SRGB: the blit reads linear light straight from it,
  // exactly what the 8-bit texture's _SRGB view hands the same shader.
  td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init{};
  init.pSysMem = img.rgba.data();
  init.SysMemPitch = img.width * 8;
  gfx::com_ptr<ID3D11Texture2D> tex;
  if (FAILED(device->CreateTexture2D(&td, &init, tex.GetAddressOf()))) return false;
  auto made = std::unique_ptr<working_texture>(new (std::nothrow) working_texture{});
  if (!made) return false;
  if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, made->srv.GetAddressOf()))) {
    return false;
  }
  made->device = device.Get();
  made->width = img.width;
  made->height = img.height;
  made->item = item;
  made->generation = generation;
  {
    std::lock_guard<std::mutex> lock(working_mutex_);
    working_incoming_ = std::move(made);
    working_drop_ = false;
  }
  wake();
  return true;
}

void present_lab::drop_working() noexcept {
  {
    std::lock_guard<std::mutex> lock(working_mutex_);
    working_incoming_.reset();
    working_drop_ = true;
  }
  wake();
}

bool present_lab::upload_brush_mask(const std::uint8_t* rgba, std::uint32_t width, std::uint32_t height,
                                    std::uint64_t item, std::uint32_t epoch) noexcept {
  if (!rgba || item == 0) return false;
  gfx::com_ptr<ID3D11Device> device;
  {
    std::lock_guard<std::mutex> lock(upload_device_mutex_);
    device = upload_device_;
  }
  if (!device) return false;
  auto made = std::unique_ptr<brush_mask_texture>(new (std::nothrow) brush_mask_texture{});
  if (!made) return false;
  gfx::com_ptr<ID3D11Texture2D> tex;
  const gfx::rgba8_level level{rgba, width, height};
  if (gfx::create_overlay_texture(device.Get(), level, tex, made->srv) != status::ok) return false;
  made->device = device.Get();
  made->item = item;
  made->epoch = epoch;
  drop_brush_mask_.store(false, std::memory_order_release);
  delete pending_brush_mask_.exchange(made.release());
  wake();
  return true;
}

void present_lab::drop_brush_mask() noexcept {
  delete pending_brush_mask_.exchange(nullptr);
  drop_brush_mask_.store(true, std::memory_order_release);
  wake();
}

bool present_lab::take_brush_mask() noexcept {
  bool changed = false;
  if (drop_brush_mask_.exchange(false, std::memory_order_acq_rel)) {
    changed = brush_mask_ != nullptr;
    brush_mask_.reset();
  }
  if (brush_mask_texture* m = pending_brush_mask_.exchange(nullptr)) {
    brush_mask_.reset(m);
    changed = true;
  }
  return changed;
}

bool present_lab::take_working() noexcept {
  std::unique_lock<std::mutex> lock(working_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) return false;  // a worker is handing one over: next frame
  bool changed = false;
  if (working_drop_) {
    changed = working_ != nullptr;
    working_.reset();
    working_drop_ = false;
  }
  if (working_incoming_) {
    working_ = std::move(working_incoming_);
    changed = true;
  }
  return changed;
}

expected present_lab::rebuild_device() noexcept {
  if (warmed_up_) measurement_valid_ = false;
  working_.reset();  // PR 11: textures of the old device
  brush_mask_.reset();  // S4a, likewise
  delete pending_brush_mask_.exchange(nullptr);
  {
    std::lock_guard<std::mutex> lock(upload_device_mutex_);
    upload_device_.Reset();
  }
  if (imgui_ready_) {
    ImGui_ImplDX11_Shutdown();
    imgui_ready_ = false;
  }
  blitter_.destroy();
  video_blitter_.destroy();
  current_video_ = {};
  current_image_.reset();
  previous_image_.reset();  // hold-previous's texture belongs to the same device
  pinned_image_.reset();    // so does compare's pin (issue #578)
  for (auto& c : survey_cells_) c.reset();  // and survey's cells (issue #579)
  result_fade_.cancel();
  side_image_.reset();      // docs/design/20 "Compare": so does the split's before
  fade_from_.reset();
  refine_base_.reset();
  fade_.cancel();
  refine_fade_abandoned();
  tile_draws_ = {};
  anim_frame_.reset();
  if (session_) mv::abi::detach_device(session_);
  swapchain_.destroy();
  device_.destroy();

  // PR 30: wherever the canvas is now (the Video Editor's preview, or home).
  const HWND host = canvas_host_ ? canvas_host_ : window_;
  canvas_host_ = host;
  RECT rc{};
  ::GetClientRect(host, &rc);

  auto created = device_.create(window_);
  if (!created) return created;

  gfx::swapchain_desc desc{};
  desc.width = static_cast<std::uint32_t>(rc.right - rc.left);
  desc.height = static_cast<std::uint32_t>(rc.bottom - rc.top);
  // v1 presents 8-bit sRGB regardless of the display (D6). HDR output is v1.1;
  // the branch exists so it is one line then, not a rewrite.
  desc.hdr_output = false;

  auto sc = swapchain_.create(device_, host, desc);
  if (!sc) return sc;
  resize_pending_ = true;  // the next frame sizes it to the published canvas

  if (auto blit = blitter_.create(device_.d3d()); !blit) return blit;
  if (auto blit = video_blitter_.create(device_.d3d()); !blit) return blit;

  if (session_) {
    const status st = mv::abi::attach_device(session_, device_.d3d());
    if (st != status::ok) return err(st);
  }
  {
    std::lock_guard<std::mutex> lock(upload_device_mutex_);
    upload_device_ = device_.d3d();
  }

  if (!ImGui_ImplDX11_Init(device_.d3d(), device_.context())) return err(status::internal);
  imgui_ready_ = true;

  pacer_.begin_session(swapchain_.refresh_interval_seconds());
  return {};
}

void present_lab::render_thread_main() noexcept {
  ::SetThreadDescription(::GetCurrentThread(), L"mv.render");
  // Above the decode pool, below the system. The frame is the thing that must
  // not be late.
  ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

  // Give the render thread a bounded multimedia scheduling priority.
  DWORD mmcss_task_index = 0;
  HANDLE mmcss = ::AvSetMmThreadCharacteristicsW(L"Games", &mmcss_task_index);
  if (mmcss) {
    ::AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_HIGH);
  } else {
    MV_LOG_WARN("present_lab: MMCSS unavailable; pacing is at the mercy of the scheduler");
  }

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;   // no imgui.ini beside the exe
  ImGui::StyleColorsDark();
  {
    // Same CozetteVector.ttf the chrome island loads, so empty-canvas type
    // and the Open/View/About bar match. 16 px is a readable terminal size.
    // Falls back to ImGui's embedded ProggyClean if the file is missing.
    char exe[MAX_PATH]{};
    if (::GetModuleFileNameA(nullptr, exe, MAX_PATH) > 0) {
      char* slash = nullptr;
      for (char* p = exe; *p; ++p) {
        if (*p == '\\' || *p == '/') slash = p;
      }
      if (slash) {
        *slash = '\0';
        char font_path[MAX_PATH]{};
        if (::sprintf_s(font_path, "%s\\CozetteVector.ttf", exe) > 0) {
          if (ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(font_path, 16.0f)) {
            ImGui::GetIO().FontDefault = font;
          }
        }
      }
    }
  }

  if (auto built = rebuild_device(); !built) {
    MV_LOG_ERROR("present_lab: device creation failed (%s)", status_name(built.error()));
    exit_code_ = 2;
    start_error_.store(1, std::memory_order_release);
    if (ready_event_) ::SetEvent(ready_event_);
    if (mmcss) ::AvRevertMmThreadCharacteristics(mmcss);
    ImGui::DestroyContext();
    finished_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    ::PostMessageW(window_, WM_CLOSE, 0, 0);
    return;
  }
  if (ready_event_) ::SetEvent(ready_event_);

  const std::int64_t start_qpc = qpc_now();
  std::int64_t last_frame_qpc = start_qpc;

  while (running_.load(std::memory_order_acquire)) {
    // Not const: the compare split (issue #208) docks the previous still on
    // the left of the render thread's copy, as PR 29's Edit pane docks right.
    input_snapshot snapshot = input_.acquire();
    const std::uint32_t host_chrome_left = snapshot.chrome_left_px;
    edit_slots_[0] = snapshot.edit[0];
    edit_slots_[1] = snapshot.edit[1];
    const double elapsed = qpc_seconds(qpc_now() - start_qpc);
    if (!warmed_up_ && elapsed >= kWarmupSeconds) {
      warmed_up_ = true;
      if (total_presents_ == 0 || !snapshot.window_visible) measurement_valid_ = false;
      pacer_.reset_window();
      measurement_start_qpc_ = qpc_now();
      idle_start_cpu_seconds_ = process_cpu_seconds();
    }
    if (warmed_up_ && options_.soak_seconds > 0.0 &&
        qpc_seconds(qpc_now() - measurement_start_qpc_) >= options_.soak_seconds) {
      soak_complete_ = true;
      break;
    }
    if (warmed_up_ && !snapshot.window_visible) measurement_valid_ = false;
    const bool input_activity = input_cursor_.consume_activity(snapshot);
    if (input_activity && warmed_up_ && !options_.start_animating) ++idle_stats_.input_events;
    bool redraw = input_activity;
    // Before anything frames the camera: every usable_canvas below is then the
    // right half while compare is up.
    if (apply_compare_split(snapshot, host_chrome_left)) redraw = true;
    if (apply_video_look(snapshot)) redraw = true;

    // --- Edge-triggered commands from the UI thread ---------------------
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
        animating_ = game_.state() == dino_game::phase::intro || game_.state() == dino_game::phase::playing;
      }
      seen_animation_seq_ = snapshot.toggle_animation_seq;
      redraw = true;
      if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
      // Leaving and re-entering the active state must not score the idle gap
      // as a stall.
      if (options_.soak_seconds == 0.0) pacer_.reset_window();
    }
    if (snapshot.game_view_seq != seen_game_view_seq_) {
      if (!sweep_mode_ && ((snapshot.game_view_seq - seen_game_view_seq_) & 1u)) game_.toggle_3d();
      seen_game_view_seq_ = snapshot.game_view_seq;
      redraw = true;  // switching at game over must also repaint the idle canvas
    }
    if (snapshot.reset_stats_seq != seen_reset_seq_) {
      seen_reset_seq_ = snapshot.reset_stats_seq;
      redraw = true;
      if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
      if (options_.soak_seconds == 0.0) pacer_.reset_window();
    }

    // --- Swapchain lifecycle --------------------------------------------
    if (snapshot.display_change_seq != seen_display_seq_) {
      seen_display_seq_ = snapshot.display_change_seq;
      redraw = true;
      // The window may have moved to a monitor on another GPU. Same recovery
      // path as device removal (docs/design/03, "Adapter selection & hybrid GPUs").
      if (device_.adapter_changed_for(window_)) {
        MV_LOG_INFO("present_lab: adapter changed under the window; rebuilding");
        if (auto r = rebuild_device(); !r) { exit_code_ = 2; break; }
      } else {
        const double previous_refresh = swapchain_.refresh_interval_seconds();
        swapchain_.refresh_output_info();
        if (warmed_up_ && previous_refresh != swapchain_.refresh_interval_seconds())
          measurement_valid_ = false;
        pacer_.set_refresh(swapchain_.refresh_interval_seconds());
      }
    }
    // PR 30 (docs/design/21): the Video Editor borrows the canvas. The same swapchain
    // moves to its preview window and back; the resize below then fits it.
    if (const HWND host = snapshot.canvas_window != 0 ? reinterpret_cast<HWND>(snapshot.canvas_window) : window_;
        host != canvas_host_) {
      canvas_host_ = host;
      redraw = true;
      if (auto r = swapchain_.retarget(host); !r) {
        MV_LOG_WARN("present_lab: canvas move failed (%s); rebuilding", status_name(r.error()));
        if (auto rb = rebuild_device(); !rb) { exit_code_ = 2; break; }
      }
      resize_pending_ = true;
      canvas_window_now_.store(host == window_ ? 0 : snapshot.canvas_window, std::memory_order_release);
      if (warmed_up_ && options_.soak_seconds > 0.0) measurement_valid_ = false;
    }
    // docs/plans/edit-refresh.md S6: what fit frames (Extend's frame past the
    // photo's edges, with room around it). A change comes with refit_seq, so
    // the fits below pick it up; no presents of its own.
    (void)camera_.set_fit_frame(snapshot.fit_rect_uv[0], snapshot.fit_rect_uv[1], snapshot.fit_rect_uv[2],
                                snapshot.fit_rect_uv[3]);
    bool resized_now = false;
    if (snapshot.resize_seq != seen_resize_seq_ || resize_pending_) {
      seen_resize_seq_ = snapshot.resize_seq;
      resize_pending_ = false;
      resized_now = true;
      redraw = true;
      if (auto r = swapchain_.resize(snapshot.width, snapshot.height); !r) {
        MV_LOG_WARN("present_lab: resize failed (%s); rebuilding", status_name(r.error()));
        if (auto rb = rebuild_device(); !rb) { exit_code_ = 2; break; }
      }
      pacer_.set_refresh(swapchain_.refresh_interval_seconds());
      // Snap-fit on resize so dragging the window never waits on a spring
      // (PR 2 verify: stay smooth while a large decode is in flight).
      if ((current_image_ || current_video_.texture) && camera_.fit_mode()) {
        const auto view = usable_canvas(snapshot);
        camera_.fit(static_cast<float>(media_width()),
                    static_cast<float>(media_height()),
                    view.w, view.h, true);
      } else if ((current_image_ || current_video_.texture) && camera_.fill_mode()) {
        // Fill is a mode too: `4` then `F` must still cover the new canvas.
        const auto view = usable_canvas(snapshot);
        camera_.fill(media_width(), media_height(), view.w, view.h, true);
      }
    }
    // docs/design/12 2026-11-04 (refit_seq): the chrome moved the canvas
    // rectangle (a pane docked, the right column's edge, the filmstrip), the
    // window did not. Only the fit or fill is re-run into the new rect: the
    // swapchain, its buffers and the pacer's refresh are never touched. While
    // the edge is dragged the picture tracks it exactly; on release it springs.
    if (snapshot.refit_seq != seen_refit_seq_) {
      seen_refit_seq_ = snapshot.refit_seq;
      redraw = true;
      const bool immediate = snapshot.chrome_live_resize != 0;
      if (!resized_now && (current_image_ || current_video_.texture)) {
        const auto view = usable_canvas(snapshot);
        if (camera_.fit_mode()) {
          camera_.fit(media_width(), media_height(), view.w, view.h, immediate);
        } else if (camera_.fill_mode()) {
          camera_.fill(media_width(), media_height(), view.w, view.h, immediate);
        }
      }
    }

    // Issue #578: P pins the still on screen as compare's left half; P again
    // (or Esc) drops it. A share of the resident texture, never a decode. The
    // pin outlives a folder change (a pick can be held against another
    // folder), not a device rebuild.
    if (snapshot.compare_pin_seq != seen_compare_pin_seq_) {
      seen_compare_pin_seq_ = snapshot.compare_pin_seq;
      pinned_image_.reset();
      if (snapshot.compare_pinned && current_image_ && current_image_->srv && !current_video_.texture &&
          !anim_frame_) {
        pinned_image_.reset(mv::abi::share_gpu_image(current_image_.get()));
      }
      redraw = true;
    } else if (!snapshot.compare_pinned && pinned_image_) {
      pinned_image_.reset();
      redraw = true;
    }

    if (snapshot.discard_media_seq != seen_discard_seq_) {
      seen_discard_seq_ = snapshot.discard_media_seq;
      open_error_ = false;
      current_image_.reset();
      previous_image_.reset();
      result_fade_.cancel();
      fade_from_.reset();
      refine_base_.reset();
      fade_.cancel();
      refine_fade_abandoned();
      anim_frame_.reset();
      current_video_ = {};
      redraw = true;
    }
    if (session_) {
      if (image::gpu_image* ready = mv::abi::take_ready_image(session_)) {
        gfx::com_ptr<ID3D11Device> mine;
        if (device_.d3d()) device_.d3d()->QueryInterface(IID_PPV_ARGS(mine.GetAddressOf()));
        if (!ready->device || !mine || ready->device.Get() != mine.Get()) {
          mv::abi::release_gpu_image(ready);
        } else if (ready->quality == image::gpu_quality::preview && current_video_.texture &&
                   current_video_.generation == ready->view_generation) {
          // Milestone H: a clip's placeholder (abi.cpp open_video_worker) that
          // lost the race to the clip's own first frame. A paused clip presents
          // that frame once, so it must not be covered.
          mv::abi::release_gpu_image(ready);
        } else {
          const float old_w = media_width();
          const float old_h = media_height();
          const bool had_media = old_w > 0.0f && old_h > 0.0f;
          const auto identity = [](const image::gpu_image& g) {
            return canvas::publish_identity{g.item_key, g.view_generation,
                                            static_cast<canvas::image_quality>(g.quality)};
          };
          const bool has_still = current_image_ != nullptr && !current_video_.texture;
          const canvas::publish_kind kind = canvas::classify_publish(
              has_still, has_still ? identity(*current_image_) : canvas::publish_identity{},
              identity(*ready));
          if (kind == canvas::publish_kind::stale) {
            // A preview that lost the race to its own full decode.
            mv::abi::release_gpu_image(ready);
            ++stale_drops_;
          } else if (kind == canvas::publish_kind::refinement) {
            // docs/design/04 step 4: the same item at a better quality. The view is
            // kept as a fraction of the image — including a zoom or pan made
            // while it loaded — and the new texture fades in over the old one.
            // Hold-previous and a playing animation are not touched.
            ++refinements_;
            const auto view = usable_canvas(snapshot);
            // The pop this verify line is about is geometric: where the
            // picture's edges sit on screen before the swap, and where they sit
            // after. Measured around camera_.refine, because that call is the
            // only thing that can move them — the fade is alpha only.
            const float old_zoom = camera_.zoom();
            const float old_pan_x = camera_.pan_x();
            const float old_pan_y = camera_.pan_y();
            // PR 10: both sizes through their own edit geometry.
            const edit::placement ready_place = place_image(*ready);
            camera_.refine(old_w, old_h, static_cast<float>(ready_place.cropped.w),
                           static_cast<float>(ready_place.cropped.h), view.w, view.h);
            if (old_w > 0.0f && old_h > 0.0f) {
              // A screen position is (p - pan) * zoom plus a constant the two
              // views share, so the constant cancels in the difference.
              const auto edge = [](float p, float pan, float zoom) {
                return static_cast<double>((p - pan) * zoom);
              };
              const float nw = static_cast<float>(ready_place.cropped.w);
              const float nh = static_cast<float>(ready_place.cropped.h);
              const double before[4] = {
                  edge(0.0f, old_pan_x, old_zoom), edge(old_w, old_pan_x, old_zoom),
                  edge(0.0f, old_pan_y, old_zoom), edge(old_h, old_pan_y, old_zoom)};
              const double after[4] = {
                  edge(0.0f, camera_.pan_x(), camera_.zoom()),
                  edge(nw, camera_.pan_x(), camera_.zoom()),
                  edge(0.0f, camera_.pan_y(), camera_.zoom()),
                  edge(nh, camera_.pan_y(), camera_.zoom())};
              for (int i = 0; i < 4; ++i) {
                const double shift = std::abs(after[i] - before[i]);
                if (shift > refine_max_edge_shift_px_) refine_max_edge_shift_px_ = shift;
              }
              const double shown_before = before[1] - before[0];
              const double shown_after = after[1] - after[0];
              if (shown_before > 0.0 && shown_after > 0.0) {
                const double ratio = shown_after > shown_before ? shown_after / shown_before
                                                                : shown_before / shown_after;
                if (ratio > refine_max_scale_step_) refine_max_scale_step_ = ratio;
              }
            }
            if (current_image_->texture.Get() != ready->texture.Get()) {
              const bool keep_as_base = ready->tiles && !current_image_->tiles &&
                                        current_image_->texture_width > ready->texture_width;
              if (keep_as_base) {
                // Sharper than the overview: stays under the tiles, which then
                // sharpen what is already there. Nothing to fade.
                refine_base_ = std::move(current_image_);
                fade_from_.reset();
                fade_.cancel();
                refine_fade_abandoned();
              } else if (current_image_->quality == image::gpu_quality::full_top &&
                         ready->quality == image::gpu_quality::full &&
                         current_image_->width == ready->width &&
                         current_image_->height == ready->height) {
                // A still refines twice: full_top (the top level, as soon as it
                // exists) and then full (with its mip chain), the same pixels
                // both times. Restarting the fade here would snap the outgoing
                // preview from wherever it had got to straight back out —
                // measured at 0.6 alpha on a CR2, which on a RAW is a
                // brightness step of most of the preview-to-render difference.
                // One fade, from the preview, running to its end: the incoming
                // texture is swapped under it instead.
                current_image_.reset();
              } else {
                fade_.begin(elapsed, canvas::refine_fade_seconds(current_image_->mean_luma,
                                                                 ready->mean_luma));
                fade_from_ = std::move(current_image_);
                refine_fade_begun();
              }
            }
            current_image_.reset(ready);
            note_still_landed();
            note_nav_full(*current_image_);
            if (ready->quality == image::gpu_quality::full && full_seconds_ < 0.0) {
              full_seconds_ = elapsed;
              boot_full_due_ = true;
            }
            redraw = true;
          } else {
            fade_from_.reset();
            refine_base_.reset();
            fade_.cancel();
            refine_fade_abandoned();
            seen_tile_seq_ = 0;
            item_start_seconds_ = elapsed;
            first_pixel_seconds_ = elapsed;
            full_seconds_ = ready->quality == image::gpu_quality::full ? elapsed : -1.0;
            boot_pixel_due_ = true;
            boot_full_due_ = ready->quality == image::gpu_quality::full;
            tiles_complete_seconds_ = -1.0;
            current_video_ = {};
            // One-click Enhance: the host just opened a run's result. Fade it
            // in over the photo it was made from (docs/design/20 "Craft
            // rules"); any other new still cuts, and ends a fade still running.
            {
              const bool asked =
                  snapshot.result_fade_ms != 0 && snapshot.result_fade_ms != seen_result_fade_ms_;
              if (asked) seen_result_fade_ms_ = snapshot.result_fade_ms;
              if (asked && current_image_ && current_image_->srv && !current_video_.texture &&
                  !snapshot.reduce_motion &&
                  steady_ms() - snapshot.result_fade_ms < canvas::k_result_fade_window_ms) {
                result_fade_.begin(elapsed, canvas::k_result_fade_seconds);
              } else {
                result_fade_.cancel();
              }
            }
            // Hold-previous keeps the last *different* still; a re-publish of
            // the same texture is not an advance.
            if (current_image_ && current_image_->texture.Get() != ready->texture.Get()) {
              previous_image_ = std::move(current_image_);
              ++previous_image_changes_;
            }
            // A playing animation is not reset here: a re-publish of the same
            // item (a refinement, an LRU revisit) must not jump back to frame 0.
            // A new item is a new generation, which retires it in the
            // animation block (review note 35).
            current_image_.reset(ready);
            note_still_landed();
            note_nav_image(*current_image_);
            note_nav_full(*current_image_);
            {
              const auto view = usable_canvas(snapshot);
              // docs/design/16 sticky zoom: off (default) fits every item; on keeps the
              // mode, or the zoom and pan fraction. Camera state only, so
              // prefetch is untouched.
              // A page turned by scrolling past an edge lands at the top or
              // bottom at the zoom it was read at (docs/design/04 "Pages").
              const bool page_land = snapshot.page_land_seq != seen_page_land_seq_;
              seen_page_land_seq_ = snapshot.page_land_seq;
              if (page_land && had_media && snapshot.page_land != 0) {
                camera_.turn_page(old_w, old_h, media_width(), media_height(), snapshot.page_land < 0,
                                  view.w, view.h);
              } else if (snapshot.sticky_zoom && had_media && camera_.fill_mode()) {
                camera_.fill(media_width(), media_height(), view.w, view.h, true);
              } else if (snapshot.sticky_zoom && had_media && !camera_.fit_mode()) {
                camera_.carry(old_w, old_h, media_width(), media_height(), view.w, view.h);
              } else {
                camera_.fit(static_cast<float>(media_width()),
                            static_cast<float>(media_height()),
                            view.w, view.h, true);
              }
            }
            last_input_time_ = elapsed;
            redraw = true;
          }
        }
      }
    }
    // PR 11: a working texture handed over (or dropped) is one more frame.
    if (take_working()) redraw = true;
    // S4a: so is the brush's tint texture. Taken after the snapshot: the
    // worker hands it over before the host publishes the view that stops
    // drawing its dabs live, so no frame shows neither.
    if (take_brush_mask()) redraw = true;
    // docs/design/20 "Compare": the side still landing, or the split changing
    // (a toggle, a drag of the divider, Y), is one frame each.
    if (session_) {
      std::uint64_t side_token = 0;
      if (image::gpu_image* side = mv::abi::take_side_still(session_, &side_token)) {
        side_image_.reset(side);
        side_token_ = side_token;
        if (snapshot.before_after == 2) redraw = true;
      }
    }
    // Issue #579: survey's cells. A new request (or survey off) drops the
    // ones held; each cell that lands is one frame. A thumbnail never
    // replaces a full picture already in its cell.
    if (snapshot.survey_token != survey_token_ || (!snapshot.survey && survey_cells_[0])) {
      for (auto& c : survey_cells_) c.reset();
      survey_token_ = snapshot.survey_token;
      redraw = true;
    }
    if (session_) {
      std::uint64_t cell_token = 0;
      std::uint32_t slot = 0;
      while (image::gpu_image* cell = mv::abi::take_survey_cell(session_, &cell_token, &slot)) {
        mv::abi::gpu_image_ptr landed(cell);
        if (!snapshot.survey || cell_token != survey_token_ || slot >= survey_cells_.size()) continue;
        auto& held = survey_cells_[slot];
        if (held && held->quality >= landed->quality) continue;
        held = std::move(landed);
        redraw = true;
      }
    }
    if (before_changed(snapshot)) redraw = true;
    // PR 10: the edit geometry of the still on screen changed (a turn, a
    // committed crop, crop mode's draft). A new picture size refits, as a new
    // item would; an overlay-only change just redraws — and so does a colour
    // change (PR 11): new uniforms, no decode, no refit.
    if (current_image_ && !current_video_.texture) {
      const edit_view* edit_slot = edit_for(*current_image_);
      const edit_view edit_now = edit_slot ? *edit_slot : edit_view{};
      const bool edit_moved = !same_geometry(edit_now, applied_edit_);
      if (edit_moved || !same_overlay(edit_now, applied_edit_) ||
          !same_adjust(edit_now, applied_edit_)) {
        const edit::placement edit_before =
            place_through(applied_edit_.item != 0 ? &applied_edit_ : nullptr,
                          current_image_->width, current_image_->height);
        applied_edit_ = edit_now;
        const float edited_w = media_width();
        const float edited_h = media_height();
        if (edit_moved && (edited_w != static_cast<float>(edit_before.cropped.w) ||
                           edited_h != static_cast<float>(edit_before.cropped.h))) {
          const auto edit_canvas = usable_canvas(snapshot);
          camera_.fit(edited_w, edited_h, edit_canvas.w, edit_canvas.h, true);
        }
        redraw = true;
      }
    }
    // A tile landing is one more frame, not an input tail.
    bool paint_once = false;
    if (current_image_ && current_image_->tiles) {
      const std::uint64_t seq = current_image_->tiles->ready_sequence();
      if (seq != seen_tile_seq_) {
        seen_tile_seq_ = seq;
        paint_once = true;
      }
    }
    if (session_) {
      std::uint32_t generation = 0;
      (void)mv_session_current_generation(session_, &generation);
      // The item selected now failed to open (corrupt, unreadable, not a
      // format we read): show the error card at once, not the previous item
      // and not the empty-window welcome. Whatever is held from an older
      // generation goes; a preview of THIS item (its refinement failed) is
      // kept, since it is the right picture.
      status why = status::ok;
      if (mv::abi::open_failed(session_, generation, why) &&
          !(open_error_ && open_error_generation_ == generation)) {
        open_error_ = true;
        open_error_generation_ = generation;
        open_error_status_ = why;
        if (current_video_.texture && current_video_.generation != generation) current_video_ = {};
        if (current_image_ && current_image_->view_generation != generation) {
          current_image_.reset(); previous_image_.reset(); anim_frame_.reset(); result_fade_.cancel();
          fade_from_.reset(); refine_base_.reset(); fade_.cancel(); refine_fade_abandoned();
        }
        redraw = true;
      }
      // Next/prev between two videos flashed the empty-window welcome for a
      // couple of frames: this used to blank current_video_ the instant the
      // generation bumped, well before the next clip's open + first frame
      // (a real decode latency) landed — the video-to-video equivalent of
      // the image LRU never having a "swap only when ready" hold-previous.
      // The error card is held the same way, so stepping off a broken file
      // does not flash the welcome either. A new frame (below) or a new still
      // (publish_locked's `current_video_ = {}`) replaces what is held the
      // instant real content lands, and a failure of the new item replaces it
      // at once (above); the deadline only exists so a target that never
      // lands and never fails does not leave a stale clip or card up forever.
      const bool stale_video = current_video_.texture && current_video_.generation != generation;
      const bool stale_error = open_error_ && open_error_generation_ != generation;
      if (stale_video || stale_error) {
        constexpr double kHoldGraceSeconds = 0.35;
        if (video_gap_deadline_ < 0.0) {
          video_gap_deadline_ = elapsed + kHoldGraceSeconds;
        } else if (elapsed >= video_gap_deadline_) {
          if (stale_video) current_video_ = {};
          if (stale_error) open_error_ = false;
          video_gap_deadline_ = -1.0;
          redraw = true;
        }
      } else {
        video_gap_deadline_ = -1.0;
      }
      player::video_frame unused;
      (void)mv::abi::poll_video(session_, -1, unused, video_active_);
      // A clip becoming open is a reason to paint. The loader signals the
      // image-ready event when it publishes one, so the render thread does
      // wake — but nothing here used to set `redraw`, so a paused clip (or one
      // whose first frame had not landed by the wake) left the empty-canvas
      // welcome on screen and parked again with painted_static_ already true.
      const bool was_video_open = video_open_;
      video_open_ = mv::abi::video_open(session_);
      if (video_open_ != was_video_open) redraw = true;
    }
    // A still that just landed (or a clip that replaced it) may start or end
    // the split; refit now, so no frame shows it framed for the wrong half.
    if (apply_compare_split(snapshot, host_chrome_left)) redraw = true;
    if (apply_video_look(snapshot)) redraw = true;

    // Animation (docs/design/04, PR 6). Frames come from the session's decode ring
    // into anim_frame_ — never through the ready-image branch — so hold-previous
    // keeps the last *item* and the camera is not refitted per frame.
    if (session_) {
      std::uint32_t anim_gen = 0;
      (void)mv_session_current_generation(session_, &anim_gen);
      if (anim_gen != anim_generation_) {
        mv::abi::animation_retire(session_, anim_gen);
        anim_generation_ = anim_gen;
        anim_frame_.reset();
        anim_schedule_.reset();
        anim_finished_ = false;
        anim_seeking_ = false;
      }
      const bool anim_open = current_image_ && !current_video_.texture &&
                             mv::abi::animation_open(session_, anim_gen);
      const auto now_ms = static_cast<std::uint64_t>(qpc_seconds(qpc_now()) * 1000.0);
      // A frame more than two refreshes late restarts the cadence (and counts).
      const auto slack_ms =
          static_cast<std::uint32_t>(swapchain_.refresh_interval_seconds() * 2000.0) + 1;

      if (snapshot.anim_toggle_seq != seen_anim_toggle_seq_) {
        seen_anim_toggle_seq_ = snapshot.anim_toggle_seq;
        if (anim_open) {
          if (anim_finished_) {
            // Space on a played-out animation plays it again from the start.
            mv::abi::animation_seek(session_, 0);
            anim_schedule_.reset();
            anim_finished_ = false;
          } else if (anim_schedule_.paused()) {
            anim_schedule_.resume(now_ms);
          } else {
            anim_schedule_.pause(now_ms);
          }
        }
        redraw = true;
      }
      if (snapshot.anim_steps != seen_anim_steps_) {
        const std::int64_t steps = snapshot.anim_steps - seen_anim_steps_;
        seen_anim_steps_ = snapshot.anim_steps;
        if (anim_open) {
          anim_schedule_.pause(now_ms);
          if (steps < 0) {
            mv::abi::animation_seek(session_, anim_index_ > 0 ? anim_index_ - 1 : 0);
          } else if (anim_finished_) {
            mv::abi::animation_seek(session_, 0);
          }
          anim_finished_ = false;
          anim_seeking_ = true;
        }
        redraw = true;
      }

      if (anim_open && (anim_seeking_ || anim_schedule_.due(now_ms))) {
        image::gpu_image* texture = nullptr;
        std::uint32_t delay_ms = 0;
        std::uint32_t index = 0;
        if (mv::abi::take_animation_frame(session_, anim_gen, texture, delay_ms, index)) {
          anim_frame_.reset(texture);
          anim_index_ = index;
          if (anim_seeking_) {
            anim_schedule_.stepped(delay_ms);
            anim_seeking_ = false;
          } else {
            const std::uint32_t late_before = anim_schedule_.late();
            anim_schedule_.shown(delay_ms, now_ms, slack_ms);
            anim_late_total_ += anim_schedule_.late() - late_before;
            ++anim_frames_shown_;
            anim_delay_sum_ms_ += delay_ms;
          }
          redraw = true;
        }
      }
      if (anim_open && !anim_seeking_) {
        anim_finished_ = mv::abi::animation_finished(session_, anim_gen);
      }
      // Presents while it plays (or while a step is on its way); paused or
      // played out, the canvas idles like any still.
      anim_live_ = anim_open && (anim_seeking_ || (!anim_schedule_.paused() && !anim_finished_));
      const animation_state state =
          !anim_open                     ? animation_state::none
          : anim_schedule_.paused()      ? animation_state::paused
          : anim_finished_               ? animation_state::finished
          : mv::abi::animation_loops_forever(session_) ? animation_state::playing_forever
                                                       : animation_state::playing;
      anim_state_.store(static_cast<std::uint8_t>(state), std::memory_order_relaxed);
    }

    if (snapshot.fit_seq != seen_fit_seq_) {
      seen_fit_seq_ = snapshot.fit_seq;
      if (current_image_ || current_video_.texture) {
        const auto view = usable_canvas(snapshot);
        camera_.fit(static_cast<float>(media_width()),
                    static_cast<float>(media_height()),
                    view.w, view.h, false);
      }
      redraw = true;
    }
    if (snapshot.one_to_one_seq != seen_one_seq_) {
      seen_one_seq_ = snapshot.one_to_one_seq;
      camera_.one_to_one();
      redraw = true;
    }
    if (snapshot.zoom_in_seq != seen_zoom_in_seq_) {
      seen_zoom_in_seq_ = snapshot.zoom_in_seq;
      if (current_image_ || current_video_.texture) {
        const auto view = usable_canvas(snapshot);
        camera_.wheel_toward(view.w * 0.5f, view.h * 0.5f, 1.0f, view.w, view.h,
                             static_cast<float>(media_width()),
                             static_cast<float>(media_height()));
      }
      redraw = true;
    }
    if (snapshot.zoom_out_seq != seen_zoom_out_seq_) {
      seen_zoom_out_seq_ = snapshot.zoom_out_seq;
      if (current_image_ || current_video_.texture) {
        const auto view = usable_canvas(snapshot);
        camera_.wheel_toward(view.w * 0.5f, view.h * 0.5f, -1.0f, view.w, view.h,
                             static_cast<float>(media_width()),
                             static_cast<float>(media_height()));
      }
      redraw = true;
    }
    if (snapshot.zoom_preset_seq != seen_zoom_preset_seq_) {
      seen_zoom_preset_seq_ = snapshot.zoom_preset_seq;
      if (current_image_ || current_video_.texture) {
        const auto view = usable_canvas(snapshot);
        camera_.set_zoom(snapshot.zoom_preset, static_cast<float>(media_width()),
                         static_cast<float>(media_height()), view.w, view.h);
      }
      redraw = true;
    }

    // Issue #581: blink <-> steady and the view mode are levels too.
    if (snapshot.clipping != seen_clipping_ || snapshot.view_mode != seen_view_mode_) {
      seen_clipping_ = snapshot.clipping;
      seen_view_mode_ = snapshot.view_mode;
      redraw = true;
    }
    {
      const auto flags = static_cast<std::uint8_t>(
          (snapshot.sticky_zoom ? 0x4 : 0) |
          (snapshot.clipping ? 0x8 : 0) | (snapshot.loupe ? 0x10 : 0) |
          (snapshot.hold_previous ? 0x20 : 0) | (snapshot.info_overlay ? 0x40 : 0) |
          (snapshot.item_marked ? 0x80 : 0));
      if (flags != seen_view_flags_ || !seen_home_valid_ || !(snapshot.home == seen_home_) ||
          snapshot.loupe_steps_x != seen_loupe_steps_x_ ||
          snapshot.loupe_steps_y != seen_loupe_steps_y_ ||
          snapshot.marked_count != seen_marked_count_ || snapshot.blackout != seen_blackout_ ||
          snapshot.item_index != seen_item_index_ || snapshot.item_count != seen_item_count_) {
        seen_view_flags_ = flags;
        seen_home_ = snapshot.home;
        seen_home_valid_ = true;
        seen_marked_count_ = snapshot.marked_count;
        seen_blackout_ = snapshot.blackout;
        seen_item_index_ = snapshot.item_index;
        seen_item_count_ = snapshot.item_count;
        seen_loupe_steps_x_ = snapshot.loupe_steps_x;
        seen_loupe_steps_y_ = snapshot.loupe_steps_y;
        redraw = true;  // one frame for a toggle or a nudge; idle again after
      }
    }
    {
      // PR 9: AF quads and the eyedropper are toggles; the eyedropper also
      // follows the cursor, and a fresh metadata record needs one frame. Idle
      // stays idle: none of this redraws unless one of these actually moved.
      const auto flags2 = static_cast<std::uint8_t>((snapshot.af_points ? 1 : 0) |
                                                    (snapshot.eyedropper ? 2 : 0) |
                                                    (snapshot.compare ? 4 : 0));
      const bool eye_moved = snapshot.eyedropper && (snapshot.mouse_x != seen_eye_x_ ||
                                                     snapshot.mouse_y != seen_eye_y_);
      if (flags2 != seen_view_flags2_ || snapshot.meta_seq != seen_meta_seq_ || eye_moved ||
          (snapshot.eyedropper && eye_.pending)) {
        seen_view_flags2_ = flags2;
        seen_meta_seq_ = snapshot.meta_seq;
        seen_eye_x_ = snapshot.mouse_x;
        seen_eye_y_ = snapshot.mouse_y;
        redraw = true;
      }
    }
    if (snapshot.af_focus_seq != seen_af_focus_seq_) {
      // Issue #209 (Shift+Z): 100 % centred on the AF point, carried through
      // the edit map so a turned or cropped still lands on the same pixels.
      // Camera state only; the refinement the zoom asks for is the usual one.
      seen_af_focus_seq_ = snapshot.af_focus_seq;
      if (current_image_ && !current_video_.texture) {
        const edit::placement placed = place_image(*current_image_);
        const auto picked = pick_af_focus(snapshot.meta);
        const auto out = picked ? af_focus_in_output(*picked, placed.map) : std::nullopt;
        if (out) {
          const auto view = usable_canvas(snapshot);
          const float pw = static_cast<float>(placed.cropped.w);
          const float ph = static_cast<float>(placed.cropped.h);
          camera_.zoom_to(1.0f, out->u * pw, out->v * ph, pw, ph, view.w, view.h);
          redraw = true;
        }
      }
    }
    if (snapshot.fill_seq != seen_fill_seq_) {
      seen_fill_seq_ = snapshot.fill_seq;
      if (current_image_ || current_video_.texture) {
        const auto view = usable_canvas(snapshot);
        camera_.fill(media_width(), media_height(), view.w, view.h, false);
      }
      redraw = true;
    }
    {
      // One keyboard pan step is a tenth of the canvas, whatever the zoom:
      // what moves is what you see, not a fixed number of image pixels.
      constexpr float kPanStepFraction = 0.1f;
      std::int64_t steps_x = 0;
      std::int64_t steps_y = 0;
      if (input_cursor_.consume_pan(snapshot, steps_x, steps_y) &&
          (current_image_ || current_video_.texture)) {
        const auto view = usable_canvas(snapshot);
        camera_.pan_by_screen(static_cast<float>(steps_x) * view.w * kPanStepFraction,
                              static_cast<float>(steps_y) * view.h * kPanStepFraction,
                              media_width(), media_height(), view.w, view.h);
        redraw = true;
      }
      // Document scrolling (docs/design/04 "Pages") and a touch pan on a
      // zoomed still or clip (issue #212): screen pixels, consumed with or
      // without a picture so none banks up for the next one.
      float scroll_x = 0.0f;
      float scroll_y = 0.0f;
      if (input_cursor_.consume_scroll(snapshot, scroll_x, scroll_y) &&
          (current_image_ || current_video_.texture)) {
        const auto view = usable_canvas(snapshot);
        camera_.pan_by_screen(scroll_x, scroll_y, media_width(), media_height(), view.w, view.h);
        redraw = true;
      }
      // A trackpad's: the view follows at once (canvas/document_scroll.h).
      if (input_cursor_.consume_scroll_direct(snapshot, scroll_x, scroll_y) && current_image_) {
        const auto view = usable_canvas(snapshot);
        camera_.scroll_direct(scroll_x, scroll_y, media_width(), media_height(), view.w, view.h);
        redraw = true;
      }
      scroll_edges_.store(current_image_ ? camera_.vertical_edges(media_height(), usable_canvas(snapshot).h)
                                         : canvas::camera::kEdgeTop | canvas::camera::kEdgeBottom,
                          std::memory_order_relaxed);
      page_land_ack_.store(seen_page_land_seq_, std::memory_order_release);
      // The UI thread reads this to let ↑ ↓ fall through at fit (docs/design/16:
      // they pan only when zoomed). Lock-free; the UI never waits on it.
      view_fitted_.store(!(current_image_ || current_video_.texture) || camera_.fit_mode(),
                         std::memory_order_relaxed);
      showing_still_.store(current_image_ != nullptr, std::memory_order_relaxed);
      // The title-bar status line reads these (docs/design/16 "Status / title").
      status_width_.store(static_cast<std::uint32_t>(media_width()), std::memory_order_relaxed);
      status_height_.store(static_cast<std::uint32_t>(media_height()), std::memory_order_relaxed);
      status_zoom_pct_.store(static_cast<std::uint32_t>(std::lround(camera_.target_zoom() * 100.0f)),
                             std::memory_order_relaxed);
    }

    const float wheel = input_cursor_.consume_wheel(snapshot);
    if ((current_image_ || current_video_.texture) && wheel != 0.0f) {
      const auto view = usable_canvas(snapshot);
      // Over either half of a compare, toward the same spot of the picture.
      camera_.wheel_toward(compare_cursor_x(snapshot.mouse_x, compare_split_) - view.x,
                           snapshot.mouse_y - view.y, wheel,
                           view.w, view.h,
                           static_cast<float>(media_width()),
                           static_cast<float>(media_height()));
      redraw = true;
    }
    {
      const bool left = snapshot.mouse_down[0];
      // A press on text selects it (shell/text_select.h): no pan for it.
      if (left && !was_left_down_ && !snapshot.text_press) camera_.drag_begin();
      if (left && was_left_down_ && (current_image_ || current_video_.texture)) {
        camera_.drag_delta(snapshot.mouse_x - last_mouse_x_, snapshot.mouse_y - last_mouse_y_);
      }
      if (!left && was_left_down_) camera_.drag_end();
      was_left_down_ = left;
      last_mouse_x_ = snapshot.mouse_x;
      last_mouse_y_ = snapshot.mouse_y;
    }

    // --pan-soak: 100 % and a Lissajous path across the whole still, driven by
    // the same drag the mouse uses — never a decode, only the camera.
    if (options_.scripted_pan && current_image_ && warmed_up_) {
      const auto view = usable_canvas(snapshot);
      const float w = media_width();
      const float h = media_height();
      if (scripted_pan_start_ < 0.0) {
        scripted_pan_start_ = elapsed;
        // Snap to 100 % first: the springs do not step while dragging, so a
        // sprung zoom would stay at fit for the whole soak.
        camera_.set_zoom(1.0f, w, h, view.w, view.h);
        camera_.carry(w, h, w, h, view.w, view.h);
        camera_.drag_begin();
      }
      if (camera_.dragging()) {
        const double t = elapsed - scripted_pan_start_;
        const float ax = std::max(0.0f, (w - view.w) * 0.5f);
        const float ay = std::max(0.0f, (h - view.h) * 0.5f);
        const float want_x = w * 0.5f + ax * static_cast<float>(std::sin(t * 6.2831853 / 20.0));
        const float want_y = h * 0.5f + ay * static_cast<float>(std::sin(t * 6.2831853 / 13.0));
        const float z = camera_.zoom() > 0.0f ? camera_.zoom() : 1.0f;
        camera_.drag_delta((camera_.pan_x() - want_x) * z, (camera_.pan_y() - want_y) * z);
      }
    }

    // --pane-drag-soak: while the host drags the right column's edge, the
    // --pan-soak path for 10 s, then fit, so the rest of the drag refits the
    // picture live (the refit_seq branch above). Only the camera moves.
    if (options_.pane_drag_soak && current_image_) {
      const bool dragging_edge = snapshot.chrome_live_resize != 0;
      const auto view = usable_canvas(snapshot);
      const float w = media_width();
      const float h = media_height();
      if (dragging_edge && drag_pan_start_ < 0.0) {
        drag_pan_start_ = elapsed;
        camera_.set_zoom(1.0f, w, h, view.w, view.h);
        camera_.carry(w, h, w, h, view.w, view.h);
        camera_.drag_begin();
      }
      if (dragging_edge && !drag_pan_done_ && camera_.dragging()) {
        const double t = elapsed - drag_pan_start_;
        if (t >= 10.0) {
          camera_.drag_end();
          camera_.fit(w, h, view.w, view.h, true);
          drag_pan_done_ = true;
        } else {
          const float ax = std::max(0.0f, (w - view.w) * 0.5f);
          const float ay = std::max(0.0f, (h - view.h) * 0.5f);
          const float want_x = w * 0.5f + ax * static_cast<float>(std::sin(t * 6.2831853 / 20.0));
          const float want_y = h * 0.5f + ay * static_cast<float>(std::sin(t * 6.2831853 / 13.0));
          const float z = camera_.zoom() > 0.0f ? camera_.zoom() : 1.0f;
          camera_.drag_delta((camera_.pan_x() - want_x) * z, (camera_.pan_y() - want_y) * z);
        }
      }
      if (!dragging_edge && camera_.dragging() && drag_pan_start_ >= 0.0 && !drag_pan_done_) {
        camera_.drag_end();
        drag_pan_done_ = true;
      }
    }

    // --- Should we present at all? --------------------------------------
    // docs/design/03 rule 4: idle means stop presenting entirely (0 % GPU on a static
    // image), and keep presenting for ~500 ms after the last input so a flick
    // does not stutter at the tail.
    //
    // The empty window is static. A 500 ms refresh-rate tail there (and a fake
    // tail from last_input_time=0 at launch) kept Present running while the
    // WinUI island composed — DXGI counted those as missed frames, and the
    // overlay froze on them. Paint once, then wait.
    // Issue #408: the home's ground effect (home_theme.h home_ground_clock:
    // 30 Hz in front and in use, 10 Hz while visible, then rest). A pointer
    // move or a key, here or over the bar and panes (pointer_seq), restarts
    // it; launch counts as one. Each due tick is one static frame, never
    // `live`, so it stops the moment a file is up.
    if (input_activity || snapshot.pointer_seq != seen_pointer_seq_ || ground_.last_input < 0.0) {
      seen_pointer_seq_ = snapshot.pointer_seq;
      ground_.input(elapsed);
    }
    {
      const bool home = !current_image_ && !current_video_.texture && !video_open_ && !open_error_ &&
                        !sweep_mode_ && !game_.active() && !snapshot.blackout;
      ground_every_ = ground_.interval(home, snapshot.home.effect, snapshot.window_active,
                                       snapshot.window_visible && !occluded_, snapshot.reduce_motion,
                                       elapsed);
      ground_tick_ = ground_.step(ground_every_, elapsed);
      if (ground_tick_) redraw = true;
    }
    // S3: the tool's size label and red-eye pulse fade on their own: draw
    // until the deadline, then once more to clear, then idle again.
    if (current_image_ && !current_video_.texture) {
      const edit_view* tv = edit_for(*current_image_);
      const std::uint64_t until = tv ? tool_hud_until(*tv) : 0;
      // One-click Enhance: the working glow animates while the run goes (and
      // fades), then once more to clear.
      if (until > steady_ms() || (tv && work_glow_live(*tv, steady_ms(), snapshot.reduce_motion))) {
        redraw = true;
        tool_hud_drawn_ = true;
      } else if (tool_hud_drawn_) {
        redraw = true;
        tool_hud_drawn_ = false;
      }
    }
    // Issue #582: the cull HUD's flash, as the tool HUD above: draw until its
    // deadline (the last kCullFadeMs fading), then once more to clear.
    if (snapshot.cull_flash_until_ms > steady_ms()) {
      redraw = true;
      cull_hud_drawn_ = true;
    } else if (cull_hud_drawn_) {
      redraw = true;
      cull_hud_drawn_ = false;
    }
    if (redraw) last_input_time_ = elapsed;
    const bool pan_tail = current_image_ && last_input_time_ >= 0.0 &&
                          (elapsed - last_input_time_) < 0.5;
    // "Clip open, no frame yet" is live: it ends the instant the first frame
    // arrives, so this is a bounded wait for the decoder, not a spin.
    const bool video_loading = video_open_ && !current_video_.texture;
    // docs/design/03 rule 4's one labelled exception: blinkies animate, so a still with
    // them on presents until C turns them off. Everything else here idles.
    // Issue #581: only blink (clipping 1) animates; steady idles like any still.
    const bool blinkies = snapshot.clipping == 1 && current_image_ != nullptr;
    const bool fading = (fade_from_ && fade_.active(elapsed)) || result_fade_.active(elapsed);
    const bool live = video_active_ || video_loading || animating_ || camera_.moving() ||
                      pan_tail || blinkies || anim_live_ || fading;
    live_presenting_ = live;
    // docs/design/18 "Priority": a background import waits between buffers while
    // this loop is presenting frames. One relaxed store; never blocks.
    // docs/design/17 "Yield policy": a dropped frame keeps the signal up for two
    // seconds, so the AI indexer also backs off when presents run late.
    if (const std::uint64_t drops = pacer_.dropped_frames_so_far(); drops > busy_drops_seen_) {
      busy_drops_seen_ = drops;
      busy_drop_at_ = elapsed;
    }
    const bool frame_pressure = elapsed - busy_drop_at_ < 2.0;
    // A ground tick may present behind another app: the window is visible.
    const bool allowed = snapshot.window_visible && !occluded_ &&
                         (options_.soak_seconds > 0.0 || options_.present_when_inactive ||
                          snapshot.window_active || ground_tick_);
    bool wants_frame = false;
    if (allowed) {
      if (live) {
        wants_frame = true;
        painted_static_ = false;
      } else {
        wants_frame = !painted_static_ || redraw || paint_once;
      }
    }
    // Only while presenting (gfx::present_busy): idle waits with no timeout, so
    // a busy left up here stuck — and video_active_ is only refreshed by a
    // presented frame, so an inactive window kept "a video plays" forever.
    mv_present_set_busy(gfx::present_busy({.wants_frame = wants_frame, .live = live}, frame_pressure) ? 1u : 0u);
    // Issue #166: a neighbour's whole-texture create waits while this loop
    // presents a moving canvas; down whenever the loop stops presenting, for
    // the same reason as the busy signal above. Fades, video and the input
    // tail do not hold it: navigation (arrow -> next, cached) keeps its
    // prefetch.
    mv::abi::set_canvas_moving(session_, wants_frame && camera_.moving());

    if (!wants_frame) {
      if (was_presenting_ && options_.soak_seconds == 0.0) pacer_.reset_window();
      was_presenting_ = false;
      // Idle has no polling timer, except occlusion probes, soak deadlines,
      // and a held clip or error card: without a bounded wait here, a target
      // that never lands would park on wake_event_ forever with the old
      // frame stuck on screen past video_gap_deadline_. (A failed open does
      // not need this: the core signals the image-ready event.)
      DWORD timeout = occluded_ ? 200u : INFINITE;
      if (options_.soak_seconds > 0.0) {
        const double remaining = warmed_up_
            ? options_.soak_seconds - qpc_seconds(qpc_now() - measurement_start_qpc_)
            : kWarmupSeconds - elapsed;
        const auto deadline_ms = static_cast<DWORD>(std::ceil(std::max(0.0, remaining) * 1000.0));
        timeout = std::min(timeout, deadline_ms);
      }
      if (video_gap_deadline_ >= 0.0) {
        const auto gap_ms = static_cast<DWORD>(
            std::ceil(std::max(0.0, video_gap_deadline_ - elapsed) * 1000.0));
        timeout = std::min(timeout, gap_ms);
      }
      if (ground_every_ > 0.0) {
        // The ground's next tick; the tick re-reads the rule, so a ground that
        // has gone quiet rests within one interval and sleeps like any still.
        const double next = ground_.until_next(ground_every_, elapsed);
        timeout = std::min(timeout, static_cast<DWORD>(std::ceil(next * 1000.0)));
      }
      HANDLE waits[2] = {wake_event_, nullptr};
      DWORD n = 1;
      if (void* ready = session_ ? mv::abi::image_ready_wait_handle(session_) : nullptr) {
        waits[1] = static_cast<HANDLE>(ready);
        n = 2;
      }
      ::WaitForMultipleObjects(n, waits, FALSE, timeout);
      if (occluded_ && swapchain_.present_test() == S_OK) {
        occluded_ = false;
        if (options_.soak_seconds == 0.0) pacer_.reset_window();
      }
      last_frame_qpc = qpc_now();
      continue;
    }

    if (!was_presenting_ && options_.soak_seconds == 0.0) pacer_.reset_window();
    was_presenting_ = true;

    // --- The frame ------------------------------------------------------
    // Wait BEFORE recording, never after Present. This ordering is the whole
    // point of the waitable object (docs/design/03).
    if (!swapchain_.wait_for_next_frame()) {
      if (device_.removed_reason() != S_OK) {
        if (auto r = rebuild_device(); !r) { exit_code_ = 2; break; }
      }
      continue;
    }
    pacer_.frame_begin();
    // Sample the master only AFTER the frame-latency wait, immediately before drawing.
    if (session_) {
      player::video_frame frame;
      const bool first_video = !current_video_.texture;
      if (mv::abi::poll_video(session_, static_cast<player::time_ns>(swapchain_.refresh_interval_seconds() * 1'000'000'000.0), frame, video_active_)) {
        // A clip is not a burst: do not keep a 4K still pinned behind it.
        current_image_.reset(); previous_image_.reset(); anim_frame_.reset(); result_fade_.cancel();
        fade_from_.reset(); refine_base_.reset(); fade_.cancel(); refine_fade_abandoned();
        current_video_ = std::move(frame);
        if (first_video) {
          const auto view = usable_canvas(snapshot);
          camera_.fit(media_width(), media_height(), view.w, view.h, true);
        }
      }
    }


    const std::int64_t frame_qpc = qpc_now();
    const auto delta = static_cast<float>(qpc_seconds(frame_qpc - last_frame_qpc));
    last_frame_qpc = frame_qpc;

    camera_.step(delta);

    ImGui_ImplDX11_NewFrame();
    feed_imgui(snapshot, delta, wheel);
    ImGui::NewFrame();

    // Inside the recorded frame, so a fade's frames and drops are the ones the
    // pacer scored (PR 7 no-pop instrument).
    refine_fade_tick(elapsed);
    draw_frame(snapshot, elapsed);
    if (!snapshot.survey) draw_text_overlay(snapshot);  // #579: words belong to the one-up
    draw_view_overlays(snapshot);
    draw_crop_overlay(snapshot);
    if (overlay_visible_) draw_overlay(snapshot);
    // docs/design/20 "Compare": the split this frame draws (none while hold `\`
    // shows the previous still); the host hit-tests the divider against it.
    const bool holding_previous = snapshot.hold_previous && !compare_split_.valid && previous_image_ &&
                                  previous_image_->srv && current_image_;
    const compare_frame before = holding_previous ? compare_frame{} : before_frame(snapshot);
    {
      std::lock_guard<std::mutex> lock(eye_mutex_);
      compare_frame_ = before;
    }
    if (before.valid && !snapshot.before_whole) {
      draw_compare_divider(ImGui::GetForegroundDrawList(), before, snapshot.dpi_scale, snapshot.home.accent,
                           snapshot.before_hot);
    }

    ImGui::Render();

    ID3D11RenderTargetView* rtv = swapchain_.back_buffer_rtv();
    device_.context()->OMSetRenderTargets(1, &rtv, nullptr);

    // Clear to a colour, per the PR 1 brief. The values are LINEAR: the render
    // target view is _SRGB, so the hardware encodes on write. Writing 0.05 here
    // and reading back 0.05 in a screenshot would mean the sRGB view was lost.
    // Issue #408: every screen is the theme's canvas token, the colour the
    // chrome paints (Default = the system's): the welcome, a still and a
    // video alike. Only the slideshow blackout differs.
    const float theme_rgb[3] = {
        home_linear_channel(snapshot.home.canvas, 24),
        home_linear_channel(snapshot.home.canvas, 16),
        home_linear_channel(snapshot.home.canvas, 8)};
    const float clear[4] = {
        snapshot.blackout ? 0.0f : theme_rgb[0],
        snapshot.blackout ? 0.0f : theme_rgb[1],
        snapshot.blackout ? 0.0f : theme_rgb[2],
        1.0f};
    device_.context()->ClearRenderTargetView(rtv, clear);

    // Hold `\` flips one-up to the previous still; with compare up it is
    // already on screen, so the hold changes nothing.
    const bool show_previous = snapshot.hold_previous && !compare_split_.valid &&
                               previous_image_ && previous_image_->srv && current_image_;
    // Two-up compare: the previous still in the left half, a second draw of a
    // texture already in VRAM, in this same present (shell/compare.h).
    // Issue #579: survey replaces the one-up (and compare) with its grid.
    const bool survey_up = snapshot.survey && snapshot.survey_count > 0 && current_image_ &&
                           !current_video_.texture && !anim_frame_ && !snapshot.blackout;
    if (compare_split_.valid && !snapshot.blackout && !survey_up) draw_compare_left(snapshot, elapsed, theme_rgb);
    // The animation's current frame stands in for the still (same size), so the
    // loupe, blinkies, grid and background all draw it.
    const image::gpu_image* shown =
        show_previous ? previous_image_.get()
                      : (anim_frame_ && anim_frame_->srv ? anim_frame_.get() : current_image_.get());
    if (survey_up) draw_survey(snapshot, elapsed, theme_rgb);
    if (shown && shown->srv && !snapshot.blackout && !survey_up) {
      const auto view = usable_canvas(snapshot);
      D3D11_VIEWPORT vp{};
      vp.TopLeftX = view.x;
      vp.TopLeftY = view.y;
      vp.Width = view.w;
      vp.Height = view.h;
      vp.MaxDepth = 1.0f;
      device_.context()->RSSetViewports(1, &vp);
      gfx::blit_params bp{};
      // PR 10: the picture as edited. An animation frame stands in for its
      // still, so it is placed through the still's slot.
      const image::gpu_image& tag =
          (shown == anim_frame_.get() && current_image_) ? *current_image_ : *shown;
      const edit_view* shown_edit = edit_for(tag);
      const edit::placement shown_place = place_through(shown_edit, shown->width, shown->height);
      const auto shown_w = static_cast<float>(shown_place.cropped.w);
      const auto shown_h = static_cast<float>(shown_place.cropped.h);
      for (int i = 0; i < 6; ++i) bp.uv_map[i] = shown_place.map.m[i];
      bp.clip_to_source = shown_edit && shown_edit->keep_frame;
      const edit::affine shown_inverse = edit::invert(shown_place.map);
      for (int i = 0; i < 6; ++i) bp.uv_inverse[i] = shown_inverse.m[i];
      bp.source_w = static_cast<float>(shown->width);
      bp.source_h = static_cast<float>(shown->height);
      // PR 11: the colour kernel's uniforms, and the FP16 working texture in
      // place of the 8-bit one when it has landed for this still. Until then
      // the same kernel runs on the 8-bit texture, so the edit never flashes
      // off while the working image builds.
      apply_adjust(shown_edit, bp);
      const working_texture* working =
          (!show_previous && shown != anim_frame_.get()) ? working_for(shown_edit) : nullptr;
      if (show_previous && (shown_w != media_width() || shown_h != media_height())) {
        // A same-size burst keeps the camera so the pick is like for like; a
        // different frame is shown whole rather than at the wrong crop.
        bp.zoom = canvas::camera::fit_zoom(shown_w, shown_h, view.w, view.h);
        bp.pan_x = shown_w * 0.5f;
        bp.pan_y = shown_h * 0.5f;
      } else {
        bp.pan_x = camera_.pan_x();
        bp.pan_y = camera_.pan_y();
        bp.zoom = camera_.zoom();
      }
      bp.window_w = view.w;
      bp.window_h = view.h;
      bp.origin_x = view.x;
      bp.origin_y = view.y;
      bp.image_w = shown_w;
      bp.image_h = shown_h;
      bp.texture_w = static_cast<float>(shown->texture_width);
      bp.texture_h = static_cast<float>(shown->texture_height);
      for (int i = 0; i < 3; ++i) bp.theme_background[i] = theme_rgb[i];
      bp.clipping = snapshot.clipping;
      bp.view_mode = snapshot.view_mode;
      bp.time_seconds = static_cast<float>(elapsed);

      const bool is_current = !show_previous && shown == current_image_.get();
      if (fade_from_ && !fade_.active(elapsed)) fade_from_.reset();
      const bool fade_now = is_current && fade_from_ && fade_from_->srv;
      // One-click Enhance's result fading in over the photo it was made from:
      // the old one under, everything new at the fade's alpha.
      const bool result_now = is_current && !compare_split_.valid && shown != anim_frame_.get() &&
                              result_fade_.active(elapsed) && previous_image_ && previous_image_->srv;
      const float result_alpha = result_now ? result_fade_.alpha(elapsed) : 1.0f;
      const float fade_alpha = (fade_now ? fade_.alpha(elapsed) : 1.0f) * result_alpha;
      const bool tiled = is_current && shown->tiles && !working;
      if (tiled) {
        // Tiles live in the source's pixels. The camera looks at the edited
        // output, so an edited image asks for the tiles under the same
        // viewport seen from the source (shell/edit_view.h); the tile shaders
        // then place them through the inverse map (gfx/blit.cpp).
        image::tile_view tv{bp.pan_x, bp.pan_y, bp.zoom, view.w, view.h};
        if (!shown_place.map.identity()) {
          const source_view sv = view_in_source(shown_place, bp.source_w, bp.source_h, bp.pan_x,
                                                bp.pan_y, bp.zoom, view.w, view.h);
          tv = image::tile_view{sv.pan_x, sv.pan_y, sv.zoom, sv.view_w, sv.view_h};
        }
        tile_draws_ = mv::abi::tiles_frame(*shown, tv);
        if (tiles_complete_seconds_ < 0.0 && !shown->tiles->pending() &&
            mv::abi::tiles_stats(*shown).requested == 0 && seen_tile_seq_ > 0) {
          tiles_complete_seconds_ = elapsed;
        }
      } else {
        tile_draws_ = {};
      }
      // The still as it should look this frame, into the current viewport:
      // the outgoing texture under a fade, the incoming one (an overview for
      // a tiled image), a sharper preview kept under the tiles, then tiles
      // coarse to fine. Every layer maps the same full-resolution rect.
      const auto draw_still = [&](const gfx::blit_params& p, bool with_tiles) {
        if (result_now) {
          // The photo it was made from, through its own placement; fitted
          // when its size differs (an enlarged or extended result).
          const image::gpu_image& prev = *previous_image_;
          const edit_view* prev_edit = edit_for(prev);
          const edit::placement pp = place_through(prev_edit, prev.width, prev.height);
          gfx::blit_params op = p;
          const auto prev_w = static_cast<float>(pp.cropped.w);
          const auto prev_h = static_cast<float>(pp.cropped.h);
          for (int i = 0; i < 6; ++i) op.uv_map[i] = pp.map.m[i];
          const edit::affine prev_inverse = edit::invert(pp.map);
          for (int i = 0; i < 6; ++i) op.uv_inverse[i] = prev_inverse.m[i];
          op.clip_to_source = prev_edit && prev_edit->keep_frame;
          op.source_w = static_cast<float>(prev.width);
          op.source_h = static_cast<float>(prev.height);
          apply_adjust(prev_edit, op);
          if (prev_w != p.image_w || prev_h != p.image_h) {
            op.zoom = canvas::camera::fit_zoom(prev_w, prev_h, p.window_w, p.window_h);
            op.pan_x = prev_w * 0.5f;
            op.pan_y = prev_h * 0.5f;
          }
          op.image_w = prev_w;
          op.image_h = prev_h;
          op.texture_w = static_cast<float>(prev.texture_width);
          op.texture_h = static_cast<float>(prev.texture_height);
          op.opacity = 1.0f;
          blitter_.draw(device_.context(), prev.srv.Get(), op);
        }
        if (fade_now) {
          gfx::blit_params fp = p;
          fp.texture_w = static_cast<float>(fade_from_->texture_width);
          fp.texture_h = static_cast<float>(fade_from_->texture_height);
          fp.opacity = result_alpha;
          blitter_.draw(device_.context(), fade_from_->srv.Get(), fp);
        }
        gfx::blit_params cp = p;
        cp.opacity = fade_alpha;
        if (working) {
          gfx::blit_params wp = cp;
          wp.texture_w = static_cast<float>(working->width);
          wp.texture_h = static_cast<float>(working->height);
          blitter_.draw(device_.context(), working->srv.Get(), wp);
          return;  // the working image is the whole picture: no refine base, no tiles
        }
        // Tiles join once the fade is over (80-250 ms); before that the
        // overview is what fades in.
        const bool tiles_on = with_tiles && tiled && !fade_now && !result_now && !tile_draws_.empty();
        if (tiles_on && shown->tiles->covers_view()) {
          // Issue #164: the drawn level's tiles cover every image pixel in
          // view, so the overview and any kept preview would be overdrawn.
          // Only the background around (and under) the image is left.
          blitter_.draw_background(device_.context(), cp);
          blitter_.draw_tiles(device_.context(), tile_draws_, cp);
          return;
        }
        blitter_.draw(device_.context(), shown->srv.Get(), cp);
        if (is_current && refine_base_ && refine_base_->srv) {
          gfx::blit_params rp = cp;
          rp.texture_w = static_cast<float>(refine_base_->texture_width);
          rp.texture_h = static_cast<float>(refine_base_->texture_height);
          blitter_.draw(device_.context(), refine_base_->srv.Get(), rp);
        }
        if (tiles_on) blitter_.draw_tiles(device_.context(), tile_draws_, cp);
      };
      draw_still(bp, true);
      // docs/design/20 "Compare": the before over the after's left part.
      if (before.valid && !show_previous) draw_before(snapshot, before, elapsed, theme_rgb);

      // Hold Z: the same texture again, through a second viewport — a camera
      // change, not a decode. 100 %, or twice the zoom when already past it.
      if (snapshot.loupe && !show_previous) {
        const loupe_box box = loupe_rect(snapshot, view);
        gfx::blit_params lp = bp;
        const loupe_camera lc =
            loupe_view(box, view.x, view.y, view.w, view.h, bp.pan_x, bp.pan_y, bp.zoom);
        lp.pan_x = lc.pan_x;
        lp.pan_y = lc.pan_y;
        lp.zoom = lc.zoom;
        lp.window_w = box.size;
        lp.window_h = box.size;
        lp.origin_x = box.x;
        lp.origin_y = box.y;
        const D3D11_VIEWPORT lv{box.x, box.y, box.size, box.size, 0.0f, 1.0f};
        device_.context()->RSSetViewports(1, &lv);
        // The loupe's zoom differs from the view's, so its tiles would be a
        // second LOD with its own requests; it draws the overview (and any
        // kept preview) of a tiled image instead.
        draw_still(lp, false);
      }
    }

    if (current_video_.texture && !snapshot.blackout) {
      const auto view = usable_canvas(snapshot);
      D3D11_VIEWPORT vp{view.x, view.y, view.w, view.h, 0.0f, 1.0f};
      device_.context()->RSSetViewports(1, &vp);
      D3D11_TEXTURE2D_DESC desc{}; current_video_.texture->GetDesc(&desc);
      gfx::video_blit_params bp;
      bp.pan_x = camera_.pan_x(); bp.pan_y = camera_.pan_y(); bp.zoom = camera_.zoom();
      bp.window_w = view.w; bp.window_h = view.h; bp.origin_x = view.x; bp.origin_y = view.y;
      // The blitter wants the CODED frame plus the turn; media_width() is the displayed picture.
      bp.image_w = static_cast<float>(current_video_.width); bp.image_h = static_cast<float>(current_video_.height);
      // The Video Editor's look: its turn on top of the clip's, mirror and crop.
      const edit::clip::frame_geometry g = video_geometry();
      const edit::clip::uv_crop uc = edit::clip::uv_crop_of(g);
      bp.rotation = g.turns;
      bp.mirror = (g.flip_h ? 1u : 0u) | (g.flip_v ? 2u : 0u);
      bp.crop_x = uc.origin[0]; bp.crop_y = uc.origin[1]; bp.crop_w = uc.size[0]; bp.crop_h = uc.size[1];
      bp.adjust = !video_look_.light.identity();
      bp.adjust_u = video_light_;
      bp.texture_w = static_cast<float>(desc.Width); bp.texture_h = static_cast<float>(desc.Height);
      video_blitter_.draw(device_.context(), current_video_.luma.Get(), current_video_.chroma.Get(), current_video_.colour, bp);
    }

    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    // A composition swapchain cannot tear, so this is always a vsync present
    // under D1. The flag is plumbed because the PR 1 lab can be re-hosted on an
    // HWND swapchain to measure VRR behaviour (docs/design/03).
    const HRESULT hr = swapchain_.present(false);
    if (warmed_up_ && !options_.start_animating) ++idle_stats_.presents;
    if (hr == S_OK) {
      ++total_presents_;
      drag_log_.on_present(qpc_seconds(qpc_now() - start_qpc), snapshot.chrome_live_resize != 0,
                           swapchain_.refresh_interval_seconds());
      // Issue #486. First marks win, so these cost a load after launch.
      mv::boot::mark(mv::boot::stage::first_frame);
      if (boot_pixel_due_) mv::boot::mark(mv::boot::stage::first_pixel);
      if (boot_full_due_) mv::boot::mark(mv::boot::stage::full_resolution);
      boot_pixel_due_ = boot_full_due_ = false;
      pacer_.frame_end(swapchain_.dxgi());
      if (!live) painted_static_ = true;
      if (compare_split_.valid) ++compare_frames_;
      commit_nav_present();
    }
    else measurement_valid_ = false;

    if (hr == DXGI_STATUS_OCCLUDED) {
      occluded_ = true;
    } else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      MV_LOG_WARN("present_lab: device removed (0x%08lx); rebuilding",
                  static_cast<unsigned long>(device_.removed_reason()));
      if (auto r = rebuild_device(); !r) { exit_code_ = 2; break; }
    }

    if (FAILED(hr) && hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET) {
      MV_LOG_ERROR("present_lab: Present failed (0x%08lx)", static_cast<unsigned long>(hr));
      exit_code_ = 2;
      break;
    }
  }
  // The window closes (or the app restarts) behind this: say why, or a
  // renderer that ended leaves no trace at all.
  if (exit_code_ == 2) MV_LOG_ERROR("present_lab: the render thread stopped");
  if (warmed_up_) {
    idle_stats_.elapsed_seconds = qpc_seconds(qpc_now() - measurement_start_qpc_);
    const double end_cpu = process_cpu_seconds();
    if (idle_start_cpu_seconds_ >= 0.0 && end_cpu >= idle_start_cpu_seconds_ &&
        idle_stats_.elapsed_seconds > 0.0) {
      idle_stats_.cpu_percent = (end_cpu - idle_start_cpu_seconds_) /
                                idle_stats_.elapsed_seconds * 100.0;
    }
  }

  const auto final_stats = pacer_.stats();
  if (options_.soak_seconds > 0.0) {
    MV_LOG_INFO("soak: %llu frames over %.1f s, %llu dropped (%llu missed refreshes), "
                "p50 %.3f ms p99 %.3f ms max %.3f ms, refresh %.3f ms, source: %s",
                static_cast<unsigned long long>(final_stats.frames),
                final_stats.elapsed_seconds,
                static_cast<unsigned long long>(final_stats.dropped_frames),
                static_cast<unsigned long long>(final_stats.missed_refreshes),
                final_stats.p50_ms, final_stats.p99_ms, final_stats.max_ms,
                final_stats.refresh_interval_ms, drop_source_label(final_stats.source));
    if (!write_json_report()) exit_code_ = 2;
    const bool passed = options_.start_animating ? final_stats.meets_pr1_gate()
                                                 : idle_stats_.meets_pr1_gate();
    if (options_.gate_exit_code && exit_code_ == 0 &&
        (!passed || !measurement_valid_ || !soak_complete_)) exit_code_ = 1;
  }

  if (imgui_ready_) {
    ImGui_ImplDX11_Shutdown();
    imgui_ready_ = false;
  }
  blitter_.destroy();
  video_blitter_.destroy();
  current_video_ = {};
  current_image_.reset();
  previous_image_.reset();  // hold-previous's texture belongs to the same device
  pinned_image_.reset();    // so does compare's pin (issue #578)
  for (auto& c : survey_cells_) c.reset();  // and survey's cells (issue #579)
  result_fade_.cancel();
  side_image_.reset();      // docs/design/20 "Compare": so does the split's before
  fade_from_.reset();
  refine_base_.reset();
  fade_.cancel();
  refine_fade_abandoned();
  tile_draws_ = {};
  anim_frame_.reset();
  if (session_) mv::abi::detach_device(session_);
  swapchain_.destroy();
  device_.destroy();
  ImGui::DestroyContext();
  if (mmcss) ::AvRevertMmThreadCharacteristics(mmcss);

  finished_.store(true, std::memory_order_release);
  running_.store(false, std::memory_order_release);
  ::PostMessageW(window_, WM_CLOSE, 0, 0);
}

std::uint64_t present_lab::mark_navigation() noexcept {
  const std::uint64_t seq = nav_seq_.load(std::memory_order_relaxed) + 1;
  if (seq > 64) return 0;
  nav_qpc_.store(qpc_now(), std::memory_order_relaxed);
  nav_seq_.store(seq, std::memory_order_release);
  return seq;
}

bool present_lab::navigation_done(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64) return false;
  if (nav_done_seq_.load(std::memory_order_acquire) < seq) return false;
  return nav_samples_[seq - 1].valid != 0;
}

bool present_lab::navigation_full(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64) return false;
  return nav_full_seq_.load(std::memory_order_acquire) >= seq &&
         nav_samples_[seq - 1].full_ms >= 0.0;
}

present_lab::nav_sample present_lab::navigation_sample(std::uint64_t seq) const noexcept {
  if (seq == 0 || seq > 64) return {};
  return nav_samples_[seq - 1];
}

void present_lab::note_nav_image(const image::gpu_image& ready) noexcept {
  const std::uint64_t seq = nav_seq_.load(std::memory_order_acquire);
  if (seq == 0 || seq > 64) return;
  if (nav_done_seq_.load(std::memory_order_relaxed) >= seq && nav_latched_seq_ == seq) return;
  if (nav_latched_seq_ == seq && nav_have_ready_) return;
  nav_latched_seq_ = seq;
  nav_latch_qpc_ = nav_qpc_.load(std::memory_order_acquire);
  nav_ready_ms_ = qpc_seconds(qpc_now() - nav_latch_qpc_) * 1000.0;
  nav_cached_ = ready.quality == image::gpu_quality::full ? 1 : 0;
  nav_key_ = ready.item_key;
  nav_have_ready_ = true;
}

// [render] Full resolution of the navigation's still is on the canvas: a
// full or full_top texture (tiled images count once their overview is up).
void present_lab::note_nav_full(const image::gpu_image& landed) noexcept {
  if (landed.quality == image::gpu_quality::preview) return;
  const std::uint64_t seq = nav_seq_.load(std::memory_order_acquire);
  if (seq == 0 || seq > 64 || nav_latched_seq_ != seq || landed.item_key != nav_key_) return;
  auto& sample = nav_samples_[seq - 1];
  if (sample.full_ms >= 0.0) return;
  sample.full_ms = qpc_seconds(qpc_now() - nav_latch_qpc_) * 1000.0;
  nav_full_seq_.store(seq, std::memory_order_release);
}

void present_lab::commit_nav_present() noexcept {
  if (!nav_have_ready_ || nav_latched_seq_ == 0 || nav_latched_seq_ > 64) return;
  if (!current_image_ || current_image_->item_key != nav_key_) return;
  auto& sample = nav_samples_[nav_latched_seq_ - 1];
  sample.ready_ms = nav_ready_ms_;
  sample.present_ms = qpc_seconds(qpc_now() - nav_latch_qpc_) * 1000.0;
  sample.refresh_ms = swapchain_.refresh_interval_seconds() * 1000.0;
  sample.cached = nav_cached_;
  sample.valid = 1;
  nav_have_ready_ = false;
  nav_done_seq_.store(nav_latched_seq_, std::memory_order_release);
}

void present_lab::note_still_landed() noexcept {
  if (!current_image_) return;
  const edit_view* ev = edit_for(*current_image_);
  applied_edit_ = ev ? *ev : edit_view{};
  shown_w_.store(current_image_->width, std::memory_order_relaxed);
  shown_h_.store(current_image_->height, std::memory_order_relaxed);
  shown_key_.store(current_image_->item_key, std::memory_order_release);
}

// Crop mode (docs/design/16): the frame outside the draft rect is dimmed, the rect
// has a border and thirds. ImGui draws in the same present as the picture —
// the twin of present_lab_mac's draw_crop_overlay.
void present_lab::draw_crop_overlay(const input_snapshot& snapshot) noexcept {
  if (!current_image_ || current_video_.texture || snapshot.blackout) return;
  const edit_view* v = edit_for(*current_image_);
  // docs/plans/edit-refresh.md S3: the canvas tools, the same body as the
  // Mac's (tool_overlay.h).
  if (v && tool_overlay_wanted(*v)) {
    const float pw = media_width(), ph = media_height(), zoom = camera_.zoom();
    const auto view = usable_canvas(snapshot);
    const float cx = view.x + view.w * 0.5f, cy = view.y + view.h * 0.5f;
    // S4a: the brush's tint, when it was built for this view on this device.
    ImTextureID mask = 0;
    if (brush_mask_ && brush_mask_->srv && brush_mask_->device == device_.d3d() && brush_mask_->item == v->item &&
        brush_mask_->epoch == v->brush_mask_epoch) {
      mask = static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(brush_mask_->srv.Get()));
    }
    draw_tool_overlay(*v, pw, ph, zoom, snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f,
                      snapshot.home.accent, steady_ms(), mask,
                      [&](float ix, float iy) {
                        return ImVec2(cx + (ix - camera_.pan_x()) * zoom, cy + (iy - camera_.pan_y()) * zoom);
                      },
                      ImVec4(view.x, view.y, view.x + view.w, view.y + view.h), snapshot.reduce_motion);
    return;
  }
  if (!v || !v->crop_overlay) return;
  const float pw = media_width();
  const float ph = media_height();
  const float zoom = camera_.zoom();
  if (pw <= 0.0f || ph <= 0.0f || zoom <= 0.0f) return;
  const auto view = usable_canvas(snapshot);
  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
  const float cx = view.x + view.w * 0.5f;
  const float cy = view.y + view.h * 0.5f;
  const auto to_screen = [&](float ix, float iy) {
    return ImVec2(cx + (ix - camera_.pan_x()) * zoom, cy + (iy - camera_.pan_y()) * zoom);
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
  fg->AddText(ImGui::GetFont(), fs, ImVec2(a.x + scale, a.y - fs - 3.0f * scale),
              IM_COL32(0, 0, 0, 200), label);
  fg->AddText(ImGui::GetFont(), fs, ImVec2(a.x, a.y - fs - 4.0f * scale),
              IM_COL32(235, 235, 240, 255), label);
}

bool present_lab::apply_video_look(const input_snapshot& snapshot) noexcept {
  const edit::clip::look l = canvas_look_of(snapshot);
  if (l == video_look_) return false;
  const bool geometry = l.turns != video_look_.turns || l.crop != video_look_.crop;
  video_look_ = l;
  video_light_ = edit::uniforms_of(l.light);
  if (current_video_.texture && geometry) {
    // A fitted (or filled) clip stays fitted as it turns or its crop changes.
    const canvas_view view = usable_canvas(snapshot);
    if (camera_.fit_mode()) {
      camera_.fit(media_width(), media_height(), view.w, view.h, true);
    } else if (camera_.fill_mode()) {
      camera_.fill(media_width(), media_height(), view.w, view.h, true);
    }
  }
  return true;
}

bool present_lab::apply_compare_split(input_snapshot& snapshot,
                                      std::uint32_t host_chrome_left) noexcept {
  snapshot.chrome_left_px = host_chrome_left;
  compare_split split;
  // Stills only: a clip never splits, and neither does crop mode (its draft
  // rect is drawn over the one framed picture) or a slideshow blackout.
  const bool still = current_image_ && !current_video_.texture && !video_open_;
  if (snapshot.compare && still && !snapshot.blackout && !snapshot.edit[0].crop_overlay) {
    const canvas_view full = usable_canvas(snapshot);
    split = split_compare(full.x, full.w, snapshot.dpi_scale);
    if (split.valid) snapshot.chrome_left_px = static_cast<std::uint32_t>(split.right_x);
  }
  const bool changed = split.valid != compare_split_.valid ||
                       (split.valid && (split.right_x != compare_split_.right_x ||
                                        split.right_w != compare_split_.right_w));
  compare_split_ = split;
  if (!changed) return false;
  if (current_image_) {
    // A fitted (or filled) view stays fitted in its new frame, at once, as a
    // resize does; a zoomed one keeps its zoom and pan.
    const canvas_view view = usable_canvas(snapshot);
    if (camera_.fit_mode()) {
      camera_.fit(media_width(), media_height(), view.w, view.h, true);
    } else if (camera_.fill_mode()) {
      camera_.fill(media_width(), media_height(), view.w, view.h, true);
    }
  }
  return true;
}

void present_lab::draw_compare_left(const input_snapshot& snapshot, double elapsed,
                                    const float theme_rgb[3]) noexcept {
  // Issue #578: a pinned reference wins over the previous still.
  const image::gpu_image* prev =
      pinned_image_ && pinned_image_->srv ? pinned_image_.get()
      : previous_image_ && previous_image_->srv ? previous_image_.get()
      : (options_.scripted_pan && current_image_ && current_image_->srv) ? current_image_.get()
                                                                          : nullptr;
  if (!prev) return;
  const canvas_view view = usable_canvas(snapshot);  // the right half
  const compare_split& sp = compare_split_;
  const D3D11_VIEWPORT vp{sp.left_x, view.y, sp.left_w, view.h, 0.0f, 1.0f};
  device_.context()->RSSetViewports(1, &vp);
  const edit_view* ev = edit_for(*prev);
  const edit::placement pl = place_through(ev, prev->width, prev->height);
  const auto pw = static_cast<float>(pl.cropped.w);
  const auto ph = static_cast<float>(pl.cropped.h);
  gfx::blit_params bp{};
  for (int i = 0; i < 6; ++i) bp.uv_map[i] = pl.map.m[i];
  bp.clip_to_source = ev && ev->keep_frame;
  const edit::affine inverse = edit::invert(pl.map);
  for (int i = 0; i < 6; ++i) bp.uv_inverse[i] = inverse.m[i];
  bp.source_w = static_cast<float>(prev->width);
  bp.source_h = static_cast<float>(prev->height);
  apply_adjust(ev, bp);
  const compare_camera cam = linked_camera(camera_.pan_x(), camera_.pan_y(), camera_.zoom(),
                                           media_width(), media_height(), pw, ph, sp.left_w,
                                           view.h);
  bp.pan_x = cam.pan_x;
  bp.pan_y = cam.pan_y;
  bp.zoom = cam.zoom;
  bp.window_w = sp.left_w;
  bp.window_h = view.h;
  bp.origin_x = sp.left_x;
  bp.origin_y = view.y;
  bp.image_w = pw;
  bp.image_h = ph;
  // A tiled previous still draws its resident overview: its tiles would be a
  // second set of requests for an item no longer current.
  bp.texture_w = static_cast<float>(prev->texture_width);
  bp.texture_h = static_cast<float>(prev->texture_height);
  for (int i = 0; i < 3; ++i) bp.theme_background[i] = theme_rgb[i];
  bp.clipping = snapshot.clipping;
  bp.view_mode = snapshot.view_mode;
  bp.time_seconds = static_cast<float>(elapsed);
  blitter_.draw(device_.context(), prev->srv.Get(), bp);
}

// Issue #579: cell i's picture. The focused cell is the item the host keeps
// current, so until its own texture lands the one on screen stands in.
const image::gpu_image* present_lab::survey_cell_image(const input_snapshot& snapshot, int i) const noexcept {
  if (i < 0 || i >= static_cast<int>(survey_cells_.size())) return nullptr;
  const auto& c = survey_cells_[static_cast<std::size_t>(i)];
  if (c && c->srv) return c.get();
  if (i == snapshot.survey_focus && current_image_ && current_image_->srv) return current_image_.get();
  return nullptr;
}

void present_lab::draw_survey(const input_snapshot& snapshot, double elapsed, const float theme_rgb[3]) noexcept {
  const canvas_view view = usable_canvas(snapshot);
  const survey_grid g = survey_layout(snapshot.survey_count, view.x, view.y, view.w, view.h, snapshot.dpi_scale);
  for (int i = 0; i < g.count; ++i) {
    const image::gpu_image* img = survey_cell_image(snapshot, i);
    if (!img) continue;
    const survey_rect& cell = g.cells[static_cast<std::size_t>(i)];
    const D3D11_VIEWPORT vp{cell.x, cell.y, cell.w, cell.h, 0.0f, 1.0f};
    device_.context()->RSSetViewports(1, &vp);
    // The file as it is: survey compares frames, not the edits on one.
    const edit::placement pl = place_through(nullptr, img->width, img->height);
    const auto pw = static_cast<float>(pl.cropped.w);
    const auto ph = static_cast<float>(pl.cropped.h);
    gfx::blit_params bp{};
    for (int k = 0; k < 6; ++k) bp.uv_map[k] = pl.map.m[k];
    const edit::affine inverse = edit::invert(pl.map);
    for (int k = 0; k < 6; ++k) bp.uv_inverse[k] = inverse.m[k];
    bp.source_w = static_cast<float>(img->width);
    bp.source_h = static_cast<float>(img->height);
    bp.zoom = std::min(cell.w / pw, cell.h / ph);
    bp.pan_x = pw * 0.5f;
    bp.pan_y = ph * 0.5f;
    bp.window_w = cell.w;
    bp.window_h = cell.h;
    bp.origin_x = cell.x;
    bp.origin_y = cell.y;
    bp.image_w = pw;
    bp.image_h = ph;
    // A tiled still's overview (a share of the current one): never its tiles.
    bp.texture_w = static_cast<float>(img->texture_width);
    bp.texture_h = static_cast<float>(img->texture_height);
    for (int k = 0; k < 3; ++k) bp.theme_background[k] = theme_rgb[k];
    bp.clipping = snapshot.clipping;
    bp.view_mode = snapshot.view_mode;
    bp.time_seconds = static_cast<float>(elapsed);
    blitter_.draw(device_.context(), img->srv.Get(), bp);
  }
}

bool present_lab::before_changed(const input_snapshot& s) noexcept {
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

compare_frame present_lab::before_frame(const input_snapshot& s) const noexcept {
  if (s.before_after == 0 || !current_image_ || !current_image_->srv || current_video_.texture ||
      video_open_ || anim_frame_ || s.blackout || compare_split_.valid || s.edit[0].crop_overlay) {
    return {};
  }
  if (s.before_after == 2 && (!side_image_ || !side_image_->srv || side_token_ != s.before_token)) return {};
  const canvas_view view = usable_canvas(s);
  const float z = camera_.zoom();
  const float cx = view.x + view.w * 0.5f - camera_.pan_x() * z;
  const float cy = view.y + view.h * 0.5f - camera_.pan_y() * z;
  return compare_frame_of(view.x, view.y, view.w, view.h, cx, cy, cx + media_width() * z,
                          cy + media_height() * z, s.before_whole ? 1.0f : s.before_split);
}

// The before: this still's own texture through an identity placement and no
// colour (the photo with no edit), or the side still laid onto the after's
// frame (an Enhance result's source, shell/compare_source.h source_map), under
// the after's camera. Clipped by the viewport, not the camera: the blit
// places pixels by SV_Position against the full view's origin and size, so a
// narrower viewport only cuts it off at the divider. The overview of a tiled
// still stands in for its tiles.
void present_lab::draw_before(const input_snapshot& snapshot, const compare_frame& f, double elapsed,
                              const float theme_rgb[3]) noexcept {
  const bool by_source = snapshot.before_after == 2;
  const image::gpu_image* b = by_source ? side_image_.get() : current_image_.get();
  if (!f.valid || !b || !b->srv) return;
  const canvas_view view = usable_canvas(snapshot);
  const float right = snapshot.before_whole ? view.x + view.w : std::min(f.divider_x, view.x + view.w);
  if (right - view.x < 1.0f) return;
  const D3D11_VIEWPORT vp{view.x, view.y, right - view.x, view.h, 0.0f, 1.0f};
  device_.context()->RSSetViewports(1, &vp);
  const float after_w = media_width();
  const float after_h = media_height();
  gfx::blit_params bp{};
  bp.pan_x = camera_.pan_x();
  bp.pan_y = camera_.pan_y();
  bp.zoom = camera_.zoom();
  bp.window_w = view.w;
  bp.window_h = view.h;
  bp.origin_x = view.x;
  bp.origin_y = view.y;
  bp.texture_w = static_cast<float>(b->texture_width);
  bp.texture_h = static_cast<float>(b->texture_height);
  bp.source_w = static_cast<float>(b->width);
  bp.source_h = static_cast<float>(b->height);
  edit::affine map;
  if (by_source) {
    const compare_rect where{snapshot.before_rect[0], snapshot.before_rect[1], snapshot.before_rect[2],
                             snapshot.before_rect[3]};
    const compare_map m = source_map(after_w, after_h, static_cast<float>(b->width), static_cast<float>(b->height),
                                     static_cast<compare_layout>(snapshot.before_layout), where);
    for (int i = 0; i < 6; ++i) map.m[i] = m.m[i];
    bp.clip_to_source = m.clip;
    bp.image_w = after_w;
    bp.image_h = after_h;
  } else {
    const edit::placement ip = place_through(nullptr, b->width, b->height);
    map = ip.map;
    bp.clip_to_source = false;
    bp.image_w = static_cast<float>(ip.cropped.w);
    bp.image_h = static_cast<float>(ip.cropped.h);
    // A crop or a turn changed the frame: the same region, as the two-up
    // links its halves.
    const compare_camera cam = linked_camera(bp.pan_x, bp.pan_y, bp.zoom, after_w, after_h, bp.image_w,
                                             bp.image_h, view.w, view.h);
    bp.pan_x = cam.pan_x;
    bp.pan_y = cam.pan_y;
    bp.zoom = cam.zoom;
  }
  for (int i = 0; i < 6; ++i) bp.uv_map[i] = map.m[i];
  const edit::affine inverse = edit::invert(map);
  for (int i = 0; i < 6; ++i) bp.uv_inverse[i] = inverse.m[i];
  for (int i = 0; i < 3; ++i) bp.theme_background[i] = theme_rgb[i];
  bp.clipping = snapshot.clipping;
  bp.view_mode = snapshot.view_mode;
  bp.time_seconds = static_cast<float>(elapsed);
  blitter_.draw(device_.context(), b->srv.Get(), bp);
}

// Text in images (docs/design/16): publish where the still is for the host's
// hit-test, then draw the selection the host published, one translucent box per
// line, as Photos tints selected text. No still (a clip, an animation): no map.
void present_lab::draw_text_overlay(const input_snapshot& snapshot) noexcept {
  canvas_map map;
  const float pw = media_width();
  const float ph = media_height();
  if (current_image_ && !current_video_.texture && !anim_frame_ && !snapshot.blackout && pw > 0.0f &&
      ph > 0.0f) {
    const auto view = usable_canvas(snapshot);
    map.valid = true;
    map.centre_x = view.x + view.w * 0.5f;
    map.centre_y = view.y + view.h * 0.5f;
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

void present_lab::draw_view_overlays(const input_snapshot& snapshot) noexcept {
  if (!current_image_ && !current_video_.texture) return;
  if (snapshot.blackout) return;
  ImDrawList* fg = ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const auto view = usable_canvas(snapshot);
  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;
  const float fs = 16.0f * scale;
  const float pad = 12.0f * scale;
  const ImU32 text = IM_COL32(230, 230, 235, 255);
  const ImU32 shadow = IM_COL32(0, 0, 0, 200);
  const auto label = [&](float x, float y, const char* s) {
    fg->AddText(font, fs, ImVec2(x + scale, y + scale), shadow, s);
    fg->AddText(font, fs, ImVec2(x, y), text, s);
  };

  // Issue #579: survey's ring and cell marks stand in for the one-up's
  // overlays (marks line, info, histogram, cull HUD), which frame one picture.
  if (snapshot.survey && snapshot.survey_count > 0 && current_image_ && !current_video_.texture && !anim_frame_) {
    const canvas_view sv = usable_canvas(snapshot);
    const survey_grid g = survey_layout(snapshot.survey_count, sv.x, sv.y, sv.w, sv.h, snapshot.dpi_scale);
    std::array<survey_rect, kSurveyMaxCells> pics{};
    for (int i = 0; i < g.count; ++i) {
      if (const image::gpu_image* img = survey_cell_image(snapshot, i)) {
        pics[static_cast<std::size_t>(i)] = survey_fit(static_cast<float>(img->width), static_cast<float>(img->height),
                                                       g.cells[static_cast<std::size_t>(i)]);
      }
    }
    draw_survey_overlay(fg, font, g, snapshot.survey_focus, snapshot.survey_marks, pics, snapshot.home.accent,
                        snapshot.dpi_scale);
    char aids[64];
    gfx::view_aids_line(static_cast<gfx::clipping_mode>(snapshot.clipping),
                        static_cast<gfx::view_mode>(snapshot.view_mode), aids, sizeof(aids));
    draw_view_aids_label(fg, font, aids, view.x + view.w * 0.5f, view.y + pad, snapshot.dpi_scale);
    return;
  }

  const bool show_previous =
      snapshot.hold_previous && !compare_split_.valid && previous_image_ && current_image_;
  if (snapshot.loupe && current_image_ && !show_previous) {
    const loupe_box box = loupe_rect(snapshot, view);
    fg->AddRect(ImVec2(box.x, box.y), ImVec2(box.x + box.size, box.y + box.size), text, 0.0f,
                0, 1.5f * scale);
  }
  if (show_previous) label(view.x + pad, view.y + pad, "\\  previous");
  if (compare_split_.valid) {
    // `view` is the right half here; the left one starts at the split.
    label(compare_split_.left_x + pad, view.y + pad,
          compare_left_label(compare_left_source(pinned_image_ != nullptr, previous_image_ != nullptr)));
  }

  // Marks are visible without the mouse and without O (PR 6 verify: "mark").
  if (snapshot.marked_count > 0) {
    char marks[64];
    std::snprintf(marks, sizeof(marks), "%s%u marked", snapshot.item_marked ? "[marked]  " : "",
                  snapshot.marked_count);
    const ImVec2 size = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, marks);
    label(view.x + view.w - size.x - pad, view.y + pad, marks);
  }

  // A toggle that draws nothing looks broken, so say why there is nothing to see.
  float note_y = view.y + pad;
  const auto note = [&](const char* text_line) {
    label(view.x + pad, note_y, text_line);
    note_y += fs * 1.35f;
  };
  // AF quads are in the unedited frame; with an edit they would point at the
  // wrong place, so they wait until the edit is reset (PR 10).
  const edit::placement edited =
      current_image_ ? place_image(*current_image_) : edit::placement{};
  if (snapshot.af_points && snapshot.meta.af_count == 0) {
    note("AF points: none recorded in this file");
  } else if (snapshot.af_points && !edited.map.identity()) {
    note("AF points: hidden while the image is edited");
  }
  if (snapshot.eyedropper) {
    if (!current_image_) note("Eyedropper: stills only");
    else if (!snapshot.mouse_in_client) note("Eyedropper: move the cursor over the image");
  }

  const float pw = media_width();
  const float ph = media_height();
  const float zoom = camera_.zoom();
  const float cx = view.x + view.w * 0.5f;
  const float cy = view.y + view.h * 0.5f;
  if (snapshot.af_points && current_image_ && edited.map.identity() && pw > 0.0f && ph > 0.0f &&
      zoom > 0.0f) {
    const auto to_screen = [&](float ix, float iy) {
      return ImVec2(cx + (ix - camera_.pan_x()) * zoom, cy + (iy - camera_.pan_y()) * zoom);
    };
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

  std::string copy_text;  // what Ctrl+C puts on the clipboard; empty = nothing under the cursor
  if (snapshot.eyedropper && snapshot.mouse_in_client && current_image_ && zoom > 0.0f) {
    const float ix = camera_.pan_x() + (snapshot.mouse_x - cx) / zoom;
    const float iy = camera_.pan_y() + (snapshot.mouse_y - cy) / zoom;
    ID3D11Texture2D* tex = current_image_->texture.Get();
    D3D11_TEXTURE2D_DESC td{};
    if (tex) tex->GetDesc(&td);
    const bool readable = tex && ix >= 0.0f && iy >= 0.0f && ix < pw && iy < ph &&
                          (td.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                           td.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
    if (readable) {
      // Through the edit map (PR 10): output pixel -> source uv -> texel.
      const float ou = ix / pw, ov = iy / ph;
      const float* em = edited.map.m;
      const float su = std::clamp(em[0] * ou + em[1] * ov + em[2], 0.0f, 1.0f);
      const float sv = std::clamp(em[3] * ou + em[4] * ov + em[5], 0.0f, 1.0f);
      const auto tx = static_cast<std::uint32_t>(
          std::min<float>(su * static_cast<float>(td.Width), static_cast<float>(td.Width - 1)));
      const auto ty = static_cast<std::uint32_t>(
          std::min<float>(sv * static_cast<float>(td.Height), static_cast<float>(td.Height - 1)));
      ID3D11DeviceContext* ctx = device_.context();
      if (!eye_staging_) {
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = 1;
        sd.Height = 1;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_.d3d()->CreateTexture2D(&sd, nullptr, eye_staging_.GetAddressOf()))) {
          eye_staging_.Reset();
        }
      }
      // Collect the copy from an earlier frame without waiting for it.
      if (eye_staging_ && eye_.pending) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = ctx->Map(eye_staging_.Get(), 0, D3D11_MAP_READ,
                                    D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (SUCCEEDED(hr)) {
          std::memcpy(eye_.rgba, m.pData, 4);
          ctx->Unmap(eye_staging_.Get(), 0);
          eye_.pending = false;
          eye_.valid = true;
        } else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
          eye_.pending = false;
        }
      }
      if (eye_staging_ && !eye_.pending &&
          (eye_.texture != tex || eye_.x != tx || eye_.y != ty)) {
        const D3D11_BOX box{tx, ty, 0, tx + 1, ty + 1, 1};
        ctx->CopySubresourceRegion(eye_staging_.Get(), 0, 0, 0, 0, tex, 0, &box);
        eye_.texture = tex;
        eye_.x = tx;
        eye_.y = ty;
        eye_.pending = true;
        eye_.valid = false;  // until the copy lands; the readout never shows a stale texel
      }
      if (eye_.valid && eye_.texture == tex && eye_.x == tx && eye_.y == ty) {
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
        const float box_px = fs;
        float x = snapshot.mouse_x + 18.0f * scale;
        float y = snapshot.mouse_y + 18.0f * scale;
        if (x + box_px + 8.0f * scale + size.x + pad > view.x + view.w) {
          x = snapshot.mouse_x - (box_px + 8.0f * scale + size.x + 18.0f * scale);
        }
        if (y + fs + pad > view.y + view.h) y = snapshot.mouse_y - (fs + 18.0f * scale);
        fg->AddRectFilled(ImVec2(x - 6.0f * scale, y - 4.0f * scale),
                          ImVec2(x + box_px + 8.0f * scale + size.x + 6.0f * scale,
                                 y + fs + 4.0f * scale),
                          IM_COL32(0, 0, 0, 190), 4.0f * scale);
        fg->AddRectFilled(ImVec2(x, y), ImVec2(x + box_px, y + box_px),
                          IM_COL32(eye_.rgba[0], eye_.rgba[1], eye_.rgba[2], 255));
        fg->AddRect(ImVec2(x, y), ImVec2(x + box_px, y + box_px), text, 0.0f, 0, scale);
        label(x + box_px + 8.0f * scale, y, readout);
      }
    }
  }
  if (snapshot.eyedropper) {
    std::lock_guard<std::mutex> lock(eye_mutex_);
    eye_text_ = std::move(copy_text);
  } else {
    eye_.valid = false;
    eye_.texture = nullptr;
  }

  if (snapshot.info_overlay) {
    char line[400];
    const int zoom_pct = static_cast<int>(std::lround(camera_.zoom() * 100.0f));
    const auto w = static_cast<unsigned>(media_width());
    const auto h = static_cast<unsigned>(media_height());
    if (snapshot.item_count > 0) {
      std::snprintf(line, sizeof(line), "%s  -  %u / %u  -  %ux%u  -  %d %%", snapshot.item_name,
                    snapshot.item_index + 1, snapshot.item_count, w, h, zoom_pct);
    } else {
      std::snprintf(line, sizeof(line), "%ux%u  -  %d %%", w, h, zoom_pct);
    }
    float y = view.y + view.h - fs - pad;
    label(view.x + pad, y, line);
    // Whatever the property model filled, stacked upward; an empty field has no
    // line (docs/design/06).
    for (const char* extra : {snapshot.meta.exposure_line, snapshot.meta.camera_line,
                              snapshot.meta.date_line}) {
      if (!extra[0]) continue;
      y -= fs * 1.35f;
      label(view.x + pad, y, extra);
    }
  }

  // Issue #582: the histogram (measured at upload, carried on the texture: no
  // file read, no reduction here) top-right under the marks line, and the
  // cull HUD bottom-centre: up with O, flashed after a cull key.
  const bool still_up = current_image_ && !current_video_.texture && !anim_frame_;
  if (snapshot.info_overlay && still_up) {
    draw_histogram(fg, font, current_image_->histogram, view.x + view.w - pad,
                   view.y + pad + fs * 1.6f, snapshot.dpi_scale);
  }
  const float flash = cull_flash_alpha(steady_ms(), snapshot.cull_flash_until_ms);
  if (snapshot.meta.cull_known && (current_image_ || current_video_.texture) &&
      ((snapshot.info_overlay && still_up) || flash > 0.0f)) {
    draw_cull_hud(fg, font, cull_hud_of(snapshot.meta.rating, snapshot.meta.label), view.x + view.w * 0.5f,
                  view.y + view.h - pad, snapshot.dpi_scale, snapshot.info_overlay ? 1.0f : flash);
  }
  // Issue #581: what the view aids are showing, top-centre, while a still is up.
  if (still_up) {
    char aids[64];
    gfx::view_aids_line(static_cast<gfx::clipping_mode>(snapshot.clipping),
                        static_cast<gfx::view_mode>(snapshot.view_mode), aids, sizeof(aids));
    draw_view_aids_label(fg, font, aids, view.x + view.w * 0.5f, view.y + pad, snapshot.dpi_scale);
  }
}

void present_lab::draw_frame(const input_snapshot& snapshot, double elapsed_seconds) noexcept {
  // video_open_ and no texture is a clip still opening, not an empty window.
  // Painting "drop a photo here" over it is the bug that made an open clip
  // look like it had not opened at all.
  if (current_image_ || current_video_.texture || video_open_) {
    if (!sweep_mode_ && game_.active()) {  // a file opened over the runner
      game_.leave_now();
      animating_ = false;
    }
    return;
  }

  const auto w = static_cast<float>(snapshot.width);
  const auto h = static_cast<float>(snapshot.height);
  if (w <= 0.0f || h <= 0.0f) return;

  ImDrawList* bg = ImGui::GetBackgroundDrawList();
  const float chrome = static_cast<float>(snapshot.chrome_height_px);
  const float scale = snapshot.dpi_scale > 0.0f ? snapshot.dpi_scale : 1.0f;

  // A file is selected and it failed: say so. Never the welcome, which reads
  // as "nothing is open" while the chrome shows an item selected.
  if (open_error_ && !(sweep_mode_ && animating_)) {
    if (game_.active()) {
      game_.leave_now();
      animating_ = false;
    }
    draw_open_error(bg, ImGui::GetFont(), w, h, chrome, scale, open_error_status_,
                    "Left / Right  for another file", snapshot.home);
    return;
  }

  if (sweep_mode_ && animating_) {
    // Present-lab judder instrument. Space turns it on; the default empty
    // view is the welcome below, not this sweep.
    animation_phase_ = std::fmod(elapsed_seconds * 0.35, 1.0);
    const float bar_width = 6.0f * scale;
    const float x = static_cast<float>(animation_phase_) * (w - bar_width);
    bg->AddRectFilled(ImVec2(x, chrome), ImVec2(x + bar_width, h),
                      IM_COL32(230, 230, 235, 255));
    for (int i = 1; i < 10; ++i) {
      const float tx = w * (static_cast<float>(i) / 10.0f);
      bg->AddLine(ImVec2(tx, h - 24.0f * scale), ImVec2(tx, h),
                  IM_COL32(90, 95, 110, 255), 1.0f);
    }
    return;
  }

  const welcome_text text{
      .open_hint = "or press Ctrl+O to choose a file, Ctrl+Shift+O for a folder",
      .keys = "0 fit    1 100%    + / -  zoom    Space  play/pause    F  fullscreen    F3  frame-time"};
  const home_theme& theme = snapshot.home;
  // Issue #408: the built-in theme's ground, behind the card (and the runner).
  draw_home_ground(bg, w, h, scale, theme, ground_.time);
  if (!sweep_mode_ && game_.active()) {
    const float dt =
        last_game_elapsed_ > 0.0 ? static_cast<float>(elapsed_seconds - last_game_elapsed_) : 0.0f;
    last_game_elapsed_ = elapsed_seconds;
    game_.set_view_width(w / (3.0f * scale));
    game_.update(dt);
    // Game over or the outro finished: idle again, nothing moves.
    if (game_.state() == dino_game::phase::over || !game_.active()) animating_ = false;
    draw_welcome(bg, ImGui::GetFont(), w, h, chrome, scale, text, theme, welcome_alpha(game_),
                 &snapshot.recents);
    draw_dino(bg, ImGui::GetFont(), game_, w, h, chrome, scale, theme);
    return;
  }
  last_game_elapsed_ = 0.0;
  draw_welcome(bg, ImGui::GetFont(), w, h, chrome, scale, text, theme, 1.0f, &snapshot.recents);
}

void present_lab::draw_overlay(const input_snapshot& snapshot) noexcept {
  const auto stats = pacer_.stats();
  const float pad = 12.0f * snapshot.dpi_scale;
  const float top = static_cast<float>(snapshot.chrome_height_px) + pad;

  ImGui::SetNextWindowPos(ImVec2(pad, top), ImGuiCond_Always);
  ImGui::SetNextWindowBgAlpha(0.82f);
  ImGui::Begin("Frame time (F)", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                   ImGuiWindowFlags_NoNav);

  const double implied_hz =
      stats.refresh_interval_ms > 0.0 ? 1000.0 / stats.refresh_interval_ms : 0.0;

  if (current_video_.texture && session_) {
    mv_video_stats video{}; mv_video_info info{};
    (void)mv_video_get_stats(session_, &video); (void)mv_video_get_info(session_, &info);
    ImGui::Text("video %s | %s | %.2fx", info.codec_name,
        info.decoder == MV_DECODER_D3D11VA ? "D3D11VA" : "SOFTWARE DECODE", video.playback_rate);
    ImGui::Text("clock %s | error p50 %.2f p99 %.2f ms | drift %.3f ms/min",
        video.audio_master ? "audio" : "host fallback", video.err_ms_p50, video.err_ms_p99, video.drift_slope_ms_per_min);
    ImGui::Text("shown %llu dropped %llu cadence %llu starved %llu",
        video.frames_presented, video.frames_dropped_late, video.holds_cadence, video.holds_starved);
    ImGui::Separator();
  }
  ImGui::Text("%ls", device_.info().description);
  ImGui::Text("display   %.3f ms  (%.2f Hz)", stats.refresh_interval_ms, implied_hz);
  ImGui::Text("swapchain %ux%u  %s", swapchain_.width(), swapchain_.height(),
              swapchain_.tearing_supported() ? "tearing-capable" : "no tearing");
  ImGui::Separator();

  ImGui::Text("present-to-present");
  ImGui::Text("  last %6.3f ms   cpu %6.3f ms", stats.last_present_to_present_ms,
              stats.last_cpu_frame_ms);
  ImGui::Text("  mean %6.3f   p50 %6.3f   p99 %6.3f   max %6.3f", stats.mean_ms, stats.p50_ms,
              stats.p99_ms, stats.max_ms);
  ImGui::Text("cpu frame  mean %6.3f   p99 %6.3f   max %6.3f", stats.cpu_mean_ms,
              stats.cpu_p99_ms, stats.cpu_max_ms);

  ImGui::PlotLines("##frametimes", pacer_.history().data(),
                   static_cast<int>(gfx::pacer::history_size),
                   static_cast<int>(pacer_.history_cursor()), nullptr, 0.0f,
                   static_cast<float>(stats.refresh_interval_ms * 3.0),
                   ImVec2(240.0f * snapshot.dpi_scale, 48.0f * snapshot.dpi_scale));

  ImGui::Separator();

  // Colour the drop count, not the 60 s soak gate — interactively that gate
  // is almost always false and painted every empty window orange.
  const bool clean = stats.dropped_frames == 0 && stats.missed_refreshes == 0;
  const ImVec4 colour = clean ? ImVec4(0.45f, 0.85f, 0.45f, 1.0f)
                              : ImVec4(0.95f, 0.55f, 0.35f, 1.0f);
  ImGui::TextColored(colour, "dropped %llu  (%llu missed refreshes)",
                     static_cast<unsigned long long>(stats.dropped_frames),
                     static_cast<unsigned long long>(stats.missed_refreshes));
  ImGui::Text("source    %s", drop_source_label(stats.source));
  ImGui::Text("frames    %llu over %.1f s",
              static_cast<unsigned long long>(stats.frames), stats.elapsed_seconds);
  if (stats.source == gfx::drop_source::interval_heuristic) {
    ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f),
                       "DXGI frame statistics unavailable: this is inferred,");
    ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f),
                       "not the D6 gate.");
  }

  // A clip is not an image. current_image_ is null the whole time a video is
  // on the canvas, so the format/ICC/mip line belongs to the image branch
  // only — reading it under "image OR video" dereferenced null and took the
  // process down every time F3 was pressed on a clip, playing or paused.
  // media_width()/media_height() are floats; %u on a vararg float is garbage
  // even when the pointer happens to be live, so print the source dimensions.
  if (current_image_ || current_video_.texture) {
    ImGui::Separator();
    if (current_image_) {
      ImGui::Text("image    %ux%u  %s  %s  %u mips", current_image_->width,
                  current_image_->height, codec::format_name(current_image_->format),
                  current_image_->icc_tagged ? "ICC tagged" : "untagged (sRGB)",
                  current_image_->mip_levels);
      if (current_image_->tiles) {
        const auto t = mv::abi::tiles_stats(*current_image_);
        ImGui::Text("tiles    lod %u (overview %u)  drawn %u  resident %u  %.0f MB (peak %.0f)",
                    t.lod, t.overview_level, t.drawn, t.resident,
                    static_cast<double>(t.vram_bytes) / 1048576.0,
                    static_cast<double>(t.vram_peak_bytes) / 1048576.0);
        ImGui::Text("         pending %u  created %llu  evicted %llu  create %.2f ms (max %.2f)"
                    "  build %.2f ms  incomplete frames %llu",
                    t.requested, static_cast<unsigned long long>(t.created),
                    static_cast<unsigned long long>(t.evicted), t.last_create_us / 1000.0,
                    t.max_create_us / 1000.0, t.last_build_us / 1000.0,
                    static_cast<unsigned long long>(t.incomplete_frames));
      }
      {
        // Issue #166: an untiled still's whole-texture create, which the
        // device lock serialises with this thread's presents.
        const auto u = mv::abi::texture_upload_stats();
        ImGui::Text("texture  %llu creates  last %.2f ms  max %.2f ms (%.0f MB)  over %.1f ms %llu"
                    "  deferred %llu (max %.0f ms)",
                    static_cast<unsigned long long>(u.creates), u.last_create_us / 1000.0,
                    u.max_create_us / 1000.0,
                    static_cast<double>(u.max_create_bytes) / 1048576.0,
                    image::k_frame_upload_budget_us / 1000.0,
                    static_cast<unsigned long long>(u.over_budget),
                    static_cast<unsigned long long>(u.deferred), u.max_defer_us / 1000.0);
      }
      ImGui::Text("refine   %llu refinements  %llu stale previews dropped%s",
                  static_cast<unsigned long long>(refinements_),
                  static_cast<unsigned long long>(stale_drops_),
                  refine_base_ ? "  preview kept under tiles" : "");
      // The no-pop numbers, beside the ones they qualify: a cut fade, a jumped
      // view or a stutter inside the fade all show here as well as in --json.
      ImGui::Text("no-pop   fades %llu started / %llu completed / %llu cut  %llu frames"
                  "  %llu dropped  view shift %.2f px  scale x%.4f",
                  static_cast<unsigned long long>(refine_fades_started_),
                  static_cast<unsigned long long>(refine_fades_completed_),
                  static_cast<unsigned long long>(refine_fades_cancelled_),
                  static_cast<unsigned long long>(refine_fade_frames_),
                  static_cast<unsigned long long>(refine_fade_dropped_),
                  refine_max_edge_shift_px_, refine_max_scale_step_);
    } else {
      ImGui::Text("clip     %ux%u  %s", current_video_.width, current_video_.height,
                  current_video_.ten_bit ? "P010" : "NV12");
    }
    ImGui::Text("view     zoom %.2f  pan %.1f, %.1f  %s", camera_.zoom(), camera_.pan_x(),
                camera_.pan_y(), camera_.fit_mode() ? "fit" : (camera_.zoom() == 1.0f ? "100%" : ""));
    ImGui::Text("decode is off the render thread — pan must not start one");
    if (snapshot.clipping == 1 && current_image_) {
      ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f),
                         "blinkies on: presenting until C (docs/design/03 rule 4 exception)");
    }
    if (session_ && mv::abi::animation_open(session_, anim_generation_)) {
      const auto anim_stats = mv::abi::animation_stats_now(session_);
      // Review note B: worker uploads count against the pacing budget, so the
      // cost and the late frames are on the instrument, not guessed at.
      // "make" is colour conversion plus CreateTexture2D; "icc" is the first
      // part of it (review note 36).
      ImGui::Text("animation frame %u  ring %u/%u  make %.2f ms (icc %.2f)  late %u  %s",
                  anim_index_, anim_stats.queued, anim_stats.depth,
                  static_cast<double>(anim_stats.last_upload_us) / 1000.0,
                  static_cast<double>(anim_stats.last_icc_us) / 1000.0,
                  anim_schedule_.late(),
                  anim_schedule_.paused() ? "paused" : (anim_finished_ ? "finished" : "playing"));
      ImGui::Text("hold-previous texture changes %u (steady while an animation plays)",
                  previous_image_changes_);
    }
  }

  ImGui::Separator();
  // Space is the lab sweep, not "is a photo open". A still image is meant to
  // stop presenting; pan/zoom/the 500 ms input tail are presenting without
  // the sweep, and must not be labelled idle.
  const char* status = animating_          ? "animating (lab sweep)"
                       : live_presenting_  ? "presenting"
                                           : "idle (not presenting)";
  ImGui::Text("%s   [space] sweep   [R] reset   [F] overlay", status);
  if (current_image_ || current_video_.texture) {
    ImGui::Text("[0] fit   [1] 100%%   [+]/[-] zoom   wheel   drag   drop / Ctrl+O");
  }
  ImGui::End();
}

bool present_lab::write_json_report() const noexcept {
  if (options_.json_report_path.empty()) return true;

  FILE* f = nullptr;
  if (::_wfopen_s(&f, options_.json_report_path.c_str(), L"wb") != 0 || f == nullptr) {
    MV_LOG_ERROR("present_lab: cannot write %ls", options_.json_report_path.c_str());
    return false;
  }

  const auto s = pacer_.stats();
  // Review note 44: pacing alone passes a starved animation (the cost sits on
  // the decode thread), so the report carries the animation's own cadence.
  const auto anim = mv::abi::animation_stats_now(session_);
  const image::tile_stats tile_stats =
      current_image_ ? mv::abi::tiles_stats(*current_image_) : image::tile_stats{};
  const image::texture_upload_stats upload_stats = mv::abi::texture_upload_stats();
  const double mean_delay_ms =
      anim_frames_shown_ > 0
          ? static_cast<double>(anim_delay_sum_ms_) / static_cast<double>(anim_frames_shown_)
          : 0.0;
  const double nominal_fps = mean_delay_ms > 0.0 ? 1000.0 / mean_delay_ms : 0.0;
  std::fprintf(f,
               "{\n"
               "  \"schema\": 2,\n"
               "  \"warmup_seconds_discarded\": %.3f,\n"
               "  \"frames\": %llu,\n"
               "  \"elapsed_seconds\": %.6f,\n"
               "  \"refresh_interval_ms\": %.6f,\n"
               "  \"dropped_frames\": %llu,\n"
               "  \"missed_refreshes\": %llu,\n"
               "  \"statistics_discontinuities\": %llu,\n"
               "  \"mean_ms\": %.6f,\n"
               "  \"p50_ms\": %.6f,\n"
               "  \"p99_ms\": %.6f,\n"
               "  \"max_ms\": %.6f,\n"
               "  \"cpu_mean_ms\": %.6f,\n"
               "  \"cpu_p99_ms\": %.6f,\n"
               "  \"cpu_max_ms\": %.6f,\n"
               "  \"drop_source\": \"%s\",\n"
               "  \"statistics_unavailable_frames\": %llu,\n"
               "  \"displayed_presents\": %llu,\n"
               "  \"static\": %s,\n"
               "  \"measurement_complete\": %s,\n"
               "  \"idle_elapsed_seconds\": %.6f,\n"
               "  \"idle_cpu_percent\": %.6f,\n"
               "  \"idle_presents\": %llu,\n"
               "  \"idle_input_events\": %llu,\n"
               "  \"animation_frames_shown\": %llu,\n"
               "  \"animation_frames_made\": %llu,\n"
               "  \"animation_late\": %llu,\n"
               "  \"animation_mean_delay_ms\": %.3f,\n"
               "  \"animation_nominal_fps\": %.3f,\n"
               "  \"animation_last_make_ms\": %.3f,\n"
               "  \"animation_last_icc_ms\": %.3f,\n"
               "  \"still_first_pixel_s\": %.3f,\n"
               "  \"still_full_s\": %.3f,\n"
               "  \"still_tiles_complete_s\": %.3f,\n"
               "  \"still_refinements\": %llu,\n"
               "  \"refine_fades_started\": %llu,\n"
               "  \"refine_fades_completed\": %llu,\n"
               "  \"refine_fades_cancelled\": %llu,\n"
               "  \"refine_fade_frames\": %llu,\n"
               "  \"refine_fade_dropped\": %llu,\n"
               "  \"refine_max_edge_shift_px\": %.4f,\n"
               "  \"refine_max_scale_step\": %.6f,\n"
               "  \"tiles_created\": %llu,\n"
               "  \"tiles_evicted\": %llu,\n"
               "  \"tiles_vram_peak_mb\": %.1f,\n"
               "  \"tiles_max_create_ms\": %.3f,\n"
               "  \"tiles_incomplete_frames\": %llu,\n"
               "  \"compare_frames\": %llu,\n"
               "  \"texture_creates\": %llu,\n"
               "  \"texture_creates_over_budget\": %llu,\n"
               "  \"texture_max_create_ms\": %.3f,\n"
               "  \"texture_max_create_mb\": %.1f,\n"
               "  \"texture_creates_deferred\": %llu,\n"
               "  \"texture_max_defer_ms\": %.1f,\n"
               "  \"meets_pr1_gate\": %s\n"
               "}\n",
               kWarmupSeconds,
               static_cast<unsigned long long>(s.frames),
               s.elapsed_seconds,
               s.refresh_interval_ms,
               static_cast<unsigned long long>(s.dropped_frames),
               static_cast<unsigned long long>(s.missed_refreshes),
               static_cast<unsigned long long>(s.statistics_discontinuities),
               s.mean_ms, s.p50_ms, s.p99_ms, s.max_ms,
               s.cpu_mean_ms, s.cpu_p99_ms, s.cpu_max_ms,
               drop_source_label(s.source),
               static_cast<unsigned long long>(s.statistics_unavailable_frames),
               static_cast<unsigned long long>(s.displayed_presents),
               options_.start_animating ? "false" : "true",
               soak_complete_ && measurement_valid_ && exit_code_ == 0 ? "true" : "false",
               idle_stats_.elapsed_seconds, idle_stats_.cpu_percent,
               static_cast<unsigned long long>(idle_stats_.presents),
               static_cast<unsigned long long>(idle_stats_.input_events),
               static_cast<unsigned long long>(anim_frames_shown_),
               static_cast<unsigned long long>(anim.frames_made),
               static_cast<unsigned long long>(anim_late_total_),
               mean_delay_ms, nominal_fps,
               static_cast<double>(anim.last_upload_us) / 1000.0,
               static_cast<double>(anim.last_icc_us) / 1000.0,
               first_pixel_seconds_, full_seconds_, tiles_complete_seconds_,
               static_cast<unsigned long long>(refinements_),
               static_cast<unsigned long long>(refine_fades_started_),
               static_cast<unsigned long long>(refine_fades_completed_),
               static_cast<unsigned long long>(refine_fades_cancelled_),
               static_cast<unsigned long long>(refine_fade_frames_),
               static_cast<unsigned long long>(refine_fade_dropped_),
               refine_max_edge_shift_px_, refine_max_scale_step_,
               static_cast<unsigned long long>(tile_stats.created),
               static_cast<unsigned long long>(tile_stats.evicted),
               static_cast<double>(tile_stats.vram_peak_bytes) / 1048576.0,
               static_cast<double>(tile_stats.max_create_us) / 1000.0,
               static_cast<unsigned long long>(tile_stats.incomplete_frames),
               static_cast<unsigned long long>(compare_frames_),
               static_cast<unsigned long long>(upload_stats.creates),
               static_cast<unsigned long long>(upload_stats.over_budget),
               static_cast<double>(upload_stats.max_create_us) / 1000.0,
               static_cast<double>(upload_stats.max_create_bytes) / 1048576.0,
               static_cast<unsigned long long>(upload_stats.deferred),
               static_cast<double>(upload_stats.max_defer_us) / 1000.0,
               soak_complete_ && measurement_valid_ && exit_code_ == 0 &&
                   (options_.start_animating ? s.meets_pr1_gate() : idle_stats_.meets_pr1_gate())
                   ? "true" : "false");
  bool written = std::ferror(f) == 0;
  if (video_open_) {
    mv_video_stats v{};
    (void)mv_video_get_stats(session_, &v);
    written = write_video_report(options_.json_report_path,
        {v.frames_presented, v.frames_dropped_late, v.holds_cadence, v.holds_starved,
         v.err_ms_p99, v.audio_master != 0}) && written;
  }
  return std::fclose(f) == 0 && written;
}

}  // namespace mv::shell
