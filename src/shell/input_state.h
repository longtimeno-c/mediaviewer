// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The snapshot the UI thread publishes and the render thread consumes.
//
// docs/design/02-architecture.md: "The UI thread publishes a state snapshot; the
// render thread consumes one. They never share a mutable object. UI logic
// running long can never stall a frame."
//
// This is POD on purpose. It is also why the ImGui Win32 backend is not used:
// that backend mutates ImGuiIO from inside the window procedure, which puts the
// UI thread inside the render thread's ImGui context. Feeding ImGui from this
// snapshot on the render thread costs about fifteen lines and keeps the
// threading model the one the plan describes.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>

#include "edit/clip_look.h"
#include "gfx/adjust_kernel.h"
#include "shell/home_theme.h"
#include "shell/remove_brush.h"
#include "shell/welcome_layout.h"

namespace mv::shell {

enum class mouse_button : std::uint32_t { left = 0, right = 1, middle = 2, count = 3 };

// PR 9: what the info overlay and the AF quads need from the property model,
// formatted by the UI thread when the selection's metadata arrives. The render
// thread only draws these bytes — it never sees a `metadata`, a path or a file,
// which is what makes toggling the overlays free of I/O (docs/design/16).
struct meta_overlay {
  static constexpr int kMaxAf = 16;
  char camera_line[160] = {};    // "Canon EOS R5  |  RF85mm F1.2 L USM"
  char exposure_line[128] = {};  // "1/250 s   f/2.8   ISO 400   85 mm"
  char date_line[96] = {};       // "2024-05-01 14:03:22   48.85837 N, 2.29448 E"
  // AF quads, normalised 0..1 in the *displayed* image (orientation already
  // applied by the host): x, y, w, h, in_focus (1 / 0).
  std::uint8_t af_count = 0;
  float af[kMaxAf][5] = {};
  // Issue #582: the cull HUD's values (shell/cull_hud.h). `rating` -1 is
  // rejected, 0 none, 1..5 stars; `label` is shell::colour_label (0 none).
  // `cull_known` false until the host has the item's record or a key wrote
  // one: an unknown rating draws nothing rather than a wrong "No rating".
  std::int8_t rating = 0;
  std::uint8_t label = 0;
  bool cull_known = false;
};

// Text in images (Live Text, docs/design/16): the selected text's highlight,
// one box per selected line, normalised 0..1 in the *displayed* image (as the
// AF quads): x0, y0, x1, y1. The host owns the words and the selection
// (shell/text_select.h); the render thread only draws these. A change bumps
// activity_seq for its one redraw.
struct text_highlight {
  static constexpr int kMaxRects = 48;
  std::uint8_t count = 0;
  float rect[kMaxRects][4] = {};
};

// The other way: where the still on screen is, published by the render thread
// after each frame that drew one, so the host can turn the pointer into a
// place in the image without a camera of its own. `valid` is false while no
// still is drawn (a clip, an animation, a document, the gallery, nothing).
struct canvas_map {
  bool valid = false;
  float centre_x = 0.0f;  // the view's centre, physical pixels in the client
  float centre_y = 0.0f;
  float zoom = 1.0f;      // screen pixels per image pixel
  float pan_x = 0.0f;     // the image pixel at the centre
  float pan_y = 0.0f;
  float width = 0.0f;     // the displayed (edited) image, in its texture's pixels
  float height = 0.0f;
  // Screen pixel -> 0..1 across the displayed image (may fall outside 0..1).
  [[nodiscard]] bool to_uv(float sx, float sy, float& u, float& v) const noexcept {
    if (!valid || zoom <= 0.0f || width <= 0.0f || height <= 0.0f) return false;
    u = (pan_x + (sx - centre_x) / zoom) / width;
    v = (pan_y + (sy - centre_y) / zoom) / height;
    return true;
  }
  [[nodiscard]] float aspect() const noexcept { return height > 0.0f ? width / height : 1.0f; }
  // docs/plans/edit-refresh.md S3: the shown picture's long side on screen, in
  // physical pixels (a tool's ring and dabs are sized against it).
  [[nodiscard]] float screen_long_px() const noexcept {
    return valid && zoom > 0.0f ? (width > height ? width : height) * zoom : 0.0f;
  }
};

// S3: the clock both threads read for the tools' overlay deadlines
// (edit_view::tool_label_until_ms, tool_pulse_until_ms).
[[nodiscard]] inline std::uint64_t steady_ms() noexcept {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

// S3: the red-eye spots an edit_view carries (edit::kRedEyeSpots; asserted in
// shell/canvas_tool.h, which this header must not include).
inline constexpr int kToolSpots = 8;
// docs/plans/edit-refresh.md S8: the faces the Faces tool draws (and chooses
// from), and the bytes of each one's name label.
inline constexpr int kToolFaces = 16;
inline constexpr int kToolFaceName = 24;

// PR 10: the edit geometry for one opened item, as the render thread needs it
// (edit::geometry flattened to POD). The render thread places it against the
// texture it actually holds, so the UI never needs the decoded size to turn a
// picture. `item` names the image the geometry belongs to: the id
// present_lab_mac::open_item returned on Mac, the path's item_key on Windows,
// where `generation` (the session's view generation after the select) tells a
// rewritten file's new pixels from the old texture still on screen.
// shell/edit_view.h matches a texture to a slot.
struct edit_view {
  std::uint64_t item = 0;  // 0 = no geometry
  std::uint32_t generation = 0;
  std::int8_t d4[4] = {1, 0, 0, 1};
  float straighten = 0.0f;
  float crop[4] = {0.0f, 0.0f, 1.0f, 1.0f};  // x, y, w, h in the straightened frame
  bool keep_frame = false;                   // crop mode: whole frame, no auto-crop
  bool crop_overlay = false;                 // crop mode: draw the draft rect
  float overlay[4] = {0.0f, 0.0f, 1.0f, 1.0f};  // normalised to the output frame
  // PR 11: the item's colour adjust as the blit's uniforms
  // (edit::adjust_uniforms a0 .. a5). `adjust` false = no colour op: the blit
  // skips the kernel. A change is a redraw, never a refit or a decode.
  bool adjust = false;
  gfx::adjust_vectors adjust_u;
  gfx::adjust_table adjust_t;  // slices 2-3: read when gfx::reads_table(adjust_u)
  // Slice 7: the Remove brush, drawn over the photo. `brush_rev` changes with
  // every dab added or stroke undone (and every mask build landing); the cursor ring is at brush_cursor
  // (the shown image's u, v, and the radius over its long side; u < 0 none).
  bool brush_on = false;
  std::uint32_t brush_rev = 0;
  std::uint32_t brush_count = 0;
  float brush_cursor[3] = {-1.0f, -1.0f, 0.0f};
  brush_dab brush[kBrushDabs] = {};
  // docs/plans/edit-refresh.md S4a: `brush` holds only the dabs the lab's tint
  // texture lacks (the stroke in progress, a build still in flight). The
  // texture (shell/brush_mask.h, built on a worker, created immutable) holds
  // the rest; it is drawn when `brush_mask` is set and it was built for this
  // item and `brush_mask_epoch`.
  std::uint8_t brush_mask = 0;
  std::uint32_t brush_mask_epoch = 0;
  // docs/plans/edit-refresh.md S3: the canvas tool's overlay (shell/tool_overlay.h).
  // `tool` is shell::canvas_tool. The ring under the pointer is brush_cursor's
  // u, v drawn at `tool_ring_px` (physical pixels, sized on screen, not in
  // the picture), dashed while the brush erases. The red-eye spots are in
  // the shown picture's uv with radii over its long side; `tool_hover_spot` is
  // the one a click would remove (-1 none). The pulse marks a fix just made
  // (until `tool_pulse_until_ms`), the size label shows `tool_label_px` until
  // `tool_label_until_ms` (shell::steady_ms). Every change bumps brush_rev.
  std::uint8_t tool = 0;
  std::uint8_t tool_erase = 0;
  std::uint8_t tool_dim = 0;  // put down with strokes kept: drawn dimmed
  std::int8_t tool_hover_spot = -1;
  float tool_ring_px = 0.0f;
  float tool_label_px = 0.0f;
  std::uint64_t tool_label_until_ms = 0;
  std::uint32_t tool_spot_count = 0;
  float tool_spots[kToolSpots][3] = {};
  float tool_pulse[3] = {-1.0f, -1.0f, 0.0f};
  std::uint64_t tool_pulse_until_ms = 0;
  // docs/plans/edit-refresh.md S8: the Faces tool's boxes (shell/faces_tool.h),
  // each face's edit region as the shown picture's uv x, y, w, h. Bit i of
  // `tool_face_chosen` marks face i chosen, of `tool_face_busy` a fix running
  // on it; `tool_face_hover` is the one under the pointer (-1 none). A named
  // face carries its People name (UTF-8, NUL-terminated, cut whole). Every
  // change bumps brush_rev.
  std::uint32_t tool_face_count = 0;
  std::uint32_t tool_face_chosen = 0;
  std::uint32_t tool_face_busy = 0;
  std::int8_t tool_face_hover = -1;
  float tool_faces[kToolFaces][4] = {};
  char tool_face_names[kToolFaces][kToolFaceName] = {};
  // docs/plans/edit-refresh.md S6: Extend's frame (tool == extend): left, top,
  // right, bottom past the shown picture's edges as fractions of its width /
  // height (negative inside: a crop), the edge(s) under the pointer or held
  // (shell::extend_handle bits), a side past the 25 % warning, and the
  // readout: the result's pixels and its growth in permille.
  float tool_extend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  std::uint8_t tool_extend_handle = 0;
  std::uint8_t tool_extend_warn = 0;
  std::uint32_t tool_extend_w = 0;
  std::uint32_t tool_extend_h = 0;
  std::int32_t tool_extend_growth = 0;
  // One-click Enhance (docs/design/29 "One click"): the working glow over the
  // photo (tool_overlay.h draw_work_glow), on since `work_glow_on_ms` (0 off),
  // fading out from `work_glow_off_ms` (0 none). shell::steady_ms.
  std::uint64_t work_glow_on_ms = 0;
  std::uint64_t work_glow_off_ms = 0;
};

struct input_snapshot {
  // Client-area size in physical pixels, and the DPI scale to divide by for
  // layout. PerMonitorV2, so both change on WM_DPICHANGED.
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t chrome_height_px = 0;  // command-bar strip; overlay sits below it
  std::uint32_t chrome_bottom_px = 0;  // filmstrip strip; canvas sits above it
  // Folder tree strip (docs/design/16: a left island, hidden by default). 0 until the
  // tree lands (PR 8); the canvas maths already takes it.
  std::uint32_t chrome_left_px = 0;
  // PR 29 (docs/design/20): a docked right pane (the Edit workspace on Mac). The
  // canvas frames the picture in the rect left of it, so the pane never
  // covers the image. 0 = nothing docked.
  std::uint32_t chrome_right_px = 0;
  float dpi_scale = 1.0f;

  float mouse_x = 0.0f;
  float mouse_y = 0.0f;
  // Cumulative native wheel units. Coalescing publications cannot lose deltas.
  std::int64_t wheel_total = 0;
  std::uint64_t activity_seq = 0;
  bool mouse_down[3] = {false, false, false};
  bool mouse_in_client = false;

  // Latched edge-triggered commands. The render thread compares the counter to
  // the one it last saw, so a keypress can never be missed between frames and
  // can never be double-counted.
  std::uint32_t toggle_overlay_seq = 0;   // F / F3
  std::uint32_t toggle_animation_seq = 0; // Space
  std::uint32_t game_exit_seq = 0;        // Esc with nothing to close: leave the empty-window runner
  std::uint32_t game_view_seq = 0;        // 3: toggle the runner's 2D/3D camera
  std::uint32_t reset_stats_seq = 0;      // R
  std::uint32_t fit_seq = 0;              // 0
  std::uint32_t one_to_one_seq = 0;       // 1
  std::uint32_t zoom_in_seq = 0;          // +
  std::uint32_t zoom_out_seq = 0;         // -
  std::uint32_t zoom_preset_seq = 0;
  float zoom_preset = 1.0f;               // applied when zoom_preset_seq bumps
  std::uint32_t fill_seq = 0;             // 4
  // Keyboard pan, in steps. Cumulative like the wheel, so coalesced key-repeat
  // publications lose none (docs/design/16: ↑ ↓ when zoomed, Shift+arrows).
  std::int64_t pan_steps_x = 0;
  std::int64_t pan_steps_y = 0;
  // Document scrolling (docs/design/04 "Pages"): the wheel or trackpad over a
  // PDF or DOCX with the filmstrip hidden pans, in screen pixels (positive
  // moves the view down / right). Cumulative like the wheel. The host decides
  // per event whether a delta zooms (wheel_total) or scrolls (these).
  std::int64_t scroll_px_x = 0;
  std::int64_t scroll_px_y = 0;
  // The same from a trackpad (canvas/document_scroll.h): the view follows at
  // once instead of on the spring, so the page stays under the fingers.
  std::int64_t scroll_direct_px_x = 0;
  std::int64_t scroll_direct_px_y = 0;
  // A page turned by scrolling past an edge: the next still that lands (not a
  // refinement) keeps the zoom and lands at the top (+1) or bottom (-1)
  // instead of fitting. Latched by page_land_seq.
  std::uint32_t page_land_seq = 0;
  std::int32_t page_land = 0;

  // docs/design/16 view state. Levels, not edges: the render thread draws what these
  // say, and redraws once when any of them changes.
  // Issue #408: the chrome's resolved theme tokens (Default = the system's,
  // high contrast = the system's contrast colours). `home.canvas` is the clear
  // on every screen, behind a still and a video too; the welcome card draws
  // with the rest, and the home's ground effect with `home.effect`. There is
  // no canvas background of its own. A change is one redraw.
  home_theme home;
  // The ground's rest rule (home_ground.h): Reduce Motion on the Mac, Windows
  // animations off. And a count of pointer moves and keys that the host bumps
  // without asking for a frame (at most a few a second): a bump wakes the
  // render thread, which restarts the ground's five seconds.
  bool reduce_motion = false;
  std::uint32_t pointer_seq = 0;
  // One-click Enhance: the host opened a run's result at this steady_ms (0
  // never). The next new still to land within canvas::k_result_fade_window_ms
  // cross-fades in over the one it replaces (canvas/refinement.h), once per
  // stamp; nothing with reduce_motion.
  std::uint64_t result_fade_ms = 0;
  // The welcome card's recent folders (labels only; the host keeps the paths
  // and hit-tests the rows). count 0 once anything is open. A change bumps
  // activity_seq for its one redraw.
  welcome_recents recents;
  bool sticky_zoom = false;     // S
  // C (issue #581: gfx::clipping_mode, 0 off, 1 blink, 2 steady; only blink
  // animates) and Shift+P (gfx::view_mode: normal, peaking, R, G, B, luma).
  std::uint8_t clipping = 0;
  std::uint8_t view_mode = 0;
  bool loupe = false;           // held Z
  // Arrow nudges since Z went down, in steps of a twentieth of the canvas.
  std::int32_t loupe_steps_x = 0;
  std::int32_t loupe_steps_y = 0;
  bool hold_previous = false;   // held backslash
  // `|` (issue #208, shell/compare.h): the previous still beside the current
  // one under one camera. A level; the render thread splits only over a still.
  bool compare = false;
  // Issue #578: P pins the still on screen as the left half. `compare_pinned`
  // is the level; each bump of `compare_pin_seq` with it set takes the still
  // on screen as the pin (a share of its texture, never a decode), and with it
  // clear drops the pin.
  bool compare_pinned = false;
  std::uint32_t compare_pin_seq = 0;
  // Issue #579 (shell/survey.h): survey's grid. `survey_token` names the
  // host's request for its textures (mv::abi::request_survey on Windows,
  // present_lab_mac::load_survey); a new one drops the cells held. The focused
  // cell is the item the host keeps current. `survey_marks` are each cell's
  // rating / label for the overlay (the focused one follows `meta`).
  struct survey_mark {
    std::int8_t rating = 0;  // -1 rejected
    std::uint8_t label = 0;  // cull_label_of
    bool known = false;
  };
  bool survey = false;
  std::uint8_t survey_count = 0;
  std::uint8_t survey_focus = 0;
  std::uint64_t survey_token = 0;
  std::array<survey_mark, 9> survey_marks{};
  // docs/design/20 "Compare" (shell/compare_source.h): the before/after split
  // of the still on screen. `before_after` 0 off; 1 the before is this item
  // with no edit (its own texture, an identity placement, no colour); 2 the
  // before is the lab's side still `before_token` (an Enhance result's
  // source), laid onto the picture's frame by `before_layout`
  // (compare_layout) and `before_rect` (its place in the picture's uv, w 0 =
  // by size). The divider sits `before_split` across the picture's visible
  // span; `before_whole` (Y held) shows the before alone, with no divider;
  // `before_hot`: the divider is hovered or held (the accent). Not over the
  // `|` two-up or crop mode. A change is one redraw, never a refit.
  std::uint8_t before_after = 0;
  std::uint8_t before_layout = 0;
  bool before_whole = false;
  bool before_hot = false;
  float before_split = 0.5f;
  std::uint64_t before_token = 0;
  float before_rect[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  bool info_overlay = false;    // O
  // Issue #582: after a rate, label, reject or clear key in fullscreen or a
  // slideshow (chrome hidden), the cull HUD shows until this steady_ms, the
  // last shell::kCullFadeMs fading. 0 none. With `O` it is up regardless.
  std::uint64_t cull_flash_until_ms = 0;
  bool af_points = false;       // Shift+O: quads from `meta`, no file read
  bool eyedropper = false;      // Shift+I: one-pixel readout at the cursor
  meta_overlay meta;
  // Text in images: what is selected, and whether the left button went down
  // on text (it selects, so the render thread does not pan for it).
  text_highlight text;
  bool text_press = false;
  // PR 10: [0] is the item on the canvas, [1] the one before it. A lossless
  // rotate reloads the file under a new item id; until its pixels land the
  // old texture keeps the old geometry, so the turn never flashes back.
  edit_view edit[2];
  // Bumped by the UI thread whenever `meta` is replaced, so an idle render
  // thread draws one frame for it (the struct is too big to compare).
  std::uint32_t meta_seq = 0;
  // Issue #209 (Shift+Z): spring to 100 % on the AF point `af_focus.h` picks from
  // `meta`. The host bumps it only once `meta` holds the item's record, so the
  // render thread acts on the quads published with it.
  std::uint32_t af_focus_seq = 0;
  // For the info overlay, filled by the UI thread when the selection changes.
  // The render thread never calls into the folder model.
  std::uint32_t item_index = 0;
  std::uint32_t item_count = 0;
  char item_name[260] = {};     // UTF-8, NUL-terminated
  // Marks (docs/design/16): whether the current item is marked, and how many are.
  bool item_marked = false;
  std::uint32_t marked_count = 0;
  // Slideshow `.`: the canvas goes black and idles; nothing is drawn over it.
  bool blackout = false;
  // An animated item: Space toggles play / pause, `,` `.` step (cumulative).
  std::uint32_t anim_toggle_seq = 0;
  std::int64_t anim_steps = 0;
  // Clip transport beyond play/pause and frame step (docs/design/16 "Video"): skips in
  // milliseconds (cumulative, so coalesced key-repeat loses none), speed-ladder
  // rungs (cumulative), and a mute edge. Space and `,` `.` reuse the two fields
  // above, exactly as an animation does.
  std::int64_t video_skip_ms = 0;
  std::int32_t video_speed_steps = 0;
  std::uint32_t video_mute_seq = 0;
  // Volume in 10 % steps (cumulative, like the speed rungs): Up / Down on a clip.
  std::int32_t video_volume_steps = 0;
  // Absolute volume from the transport strip's slider (docs/design/16 "More" panel).
  // Edge-triggered like the seek pair: seq bumps, value is read alongside it.
  std::uint32_t video_volume_set_seq = 0;
  float video_volume_set_value = 1.0f;
  // Absolute seek from the transport strip's scrubber. `exact` is false while the
  // thumb is being dragged (nearest keyframe, instant) and true on release.
  std::uint32_t video_seek_seq = 0;
  std::int64_t video_seek_ms = 0;
  bool video_seek_exact = true;
  // PR 13: a seek to an exact nanosecond (a keyframe, trim's in point); used
  // instead of video_seek_ms when >= 0. A keyframe at 433.333 ms sought as
  // 433 ms would show the frame before it.
  std::int64_t video_seek_ns = -1;
  // PR 13: the A-B loop trim previews with (docs/design/08 "Preview the cut").
  // Edge-triggered like the seek pair; b < 0 clears it.
  std::uint32_t video_loop_seq = 0;
  std::int64_t video_loop_a_ns = 0;
  std::int64_t video_loop_b_ns = -1;

  bool window_visible = true;
  bool window_active = true;
  // Issue #44: the gallery covers the canvas, so no clip plays under it
  // (player/playback_hold.h). `video_hold_resume` is read as the hold lifts:
  // false when the grid closed for something new rather than back to the clip.
  bool video_hold = false;
  bool video_hold_resume = true;
  // Gallery jump: drop the still on the canvas so the previous item does not
  // flash under the closing grid. Sequential A/D still keep the last frame.
  std::uint32_t discard_media_seq = 0;

  // Bumped by the UI thread when the swapchain must be rebuilt: a resize, a DPI
  // change, or the window moving to a monitor on a different adapter.
  // Only a real window, DPI or backing change bumps it (docs/design/12,
  // 2026-11-04 "refit_seq").
  std::uint32_t resize_seq = 0;
  // The chrome moved the canvas rectangle (chrome_* above) without the
  // window changing: a pane docked or undocked, the right column's edge
  // dragged, the filmstrip or the bar's height. The render thread re-fits or
  // re-fills the picture into the new rect and never touches the swapchain
  // (no resize, no ResizeBuffers, no drawable size, no refresh probe).
  std::uint32_t refit_seq = 0;
  // docs/plans/edit-refresh.md S6: what fit frames, in the shown picture's uv
  // (x, y, w, h): {0, 0, 1, 1} the picture; while Extend is armed, the photo
  // and its frame past the edges with room around (shell/edit_workspace.h
  // extend_fit). The host bumps refit_seq with a change; the render thread
  // hands it to the camera (canvas::camera::set_fit_frame).
  float fit_rect_uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  // Non-zero while the user drags the right column's edge: the picture
  // tracks the edge exactly (an immediate fit); on release it springs.
  std::uint8_t chrome_live_resize = 0;
  std::uint32_t display_change_seq = 0;
  // PR 30 (docs/design/21): the window the canvas presents into, as an opaque host
  // handle (an HWND on Windows); 0 = the viewer's own window. The Video Editor
  // sets it to its preview window, and the render thread moves the one
  // swapchain there. The Mac host moves its view instead and leaves this 0.
  std::uint64_t canvas_window = 0;
  // The Video Editor's look on the clip on the canvas (edit/clip_look.h,
  // docs/plans/video-editor-look.md): its extra quarter turns, mirror (1
  // left-right, 2 upside down) and crop (edit::clip::crop_ratio). All 0 when
  // no editor is open.
  std::uint8_t video_look_turns = 0;
  std::uint8_t video_look_mirror = 0;
  std::uint8_t video_look_crop = 0;
  // Its light and colour (edit::colour values, PR 11's five sliders).
  std::array<float, edit::kAdjustParamCount> video_look_light{};
};

// The look as the canvas needs it (geometry, light and colour).
[[nodiscard]] inline edit::clip::look canvas_look_of(const input_snapshot& s) noexcept {
  edit::clip::look l;
  l.turns = static_cast<std::uint8_t>(s.video_look_turns & 3u);
  l.flip_h = (s.video_look_mirror & 1u) != 0;
  l.flip_v = (s.video_look_mirror & 2u) != 0;
  l.crop = s.video_look_crop < static_cast<std::uint8_t>(edit::clip::crop_ratio::count)
               ? static_cast<edit::clip::crop_ratio>(s.video_look_crop)
               : edit::clip::crop_ratio::original;
  l.light.v = s.video_look_light;
  return l;
}

// Consumer-owned state: repeated reads of a snapshot never replay input.
struct input_cursor {
  std::int64_t wheel_total = 0;
  std::uint64_t activity_seq = 0;

  float consume_wheel(const input_snapshot& s) noexcept {
    const auto delta = s.wheel_total - wheel_total;
    wheel_total = s.wheel_total;
    return static_cast<float>(delta) / 120.0f;
  }
  std::int64_t pan_steps_x = 0;
  std::int64_t pan_steps_y = 0;

  // True when there are pan steps to apply; `dx` / `dy` are the steps since
  // the last call.
  bool consume_pan(const input_snapshot& s, std::int64_t& dx, std::int64_t& dy) noexcept {
    dx = s.pan_steps_x - pan_steps_x;
    dy = s.pan_steps_y - pan_steps_y;
    pan_steps_x = s.pan_steps_x;
    pan_steps_y = s.pan_steps_y;
    return dx != 0 || dy != 0;
  }
  std::int64_t scroll_px_x = 0;
  std::int64_t scroll_px_y = 0;

  // Document scroll since the last call, in screen pixels.
  bool consume_scroll(const input_snapshot& s, float& dx, float& dy) noexcept {
    dx = static_cast<float>(s.scroll_px_x - scroll_px_x);
    dy = static_cast<float>(s.scroll_px_y - scroll_px_y);
    scroll_px_x = s.scroll_px_x;
    scroll_px_y = s.scroll_px_y;
    return dx != 0.0f || dy != 0.0f;
  }
  std::int64_t scroll_direct_px_x = 0;
  std::int64_t scroll_direct_px_y = 0;

  // Trackpad document scroll since the last call, in screen pixels.
  bool consume_scroll_direct(const input_snapshot& s, float& dx, float& dy) noexcept {
    dx = static_cast<float>(s.scroll_direct_px_x - scroll_direct_px_x);
    dy = static_cast<float>(s.scroll_direct_px_y - scroll_direct_px_y);
    scroll_direct_px_x = s.scroll_direct_px_x;
    scroll_direct_px_y = s.scroll_direct_px_y;
    return dx != 0.0f || dy != 0.0f;
  }
  bool consume_activity(const input_snapshot& s) noexcept {
    const bool changed = s.activity_seq != activity_seq;
    activity_seq = s.activity_seq;
    return changed;
  }
};

}  // namespace mv::shell
