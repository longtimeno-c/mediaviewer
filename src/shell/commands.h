// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The command table: host keys, modes, command ids, and the default map.
//
// docs/design/16-commands.md: one router, one table. Dispatch is an array index, not a
// string lookup; the palette and `?` filter this same static table in memory.
//
// Nothing here includes <windows.h>. Win32 virtual keys are translated to
// `key` at the edge in main.cpp, so the table and the router are unit-tested
// without a window, and the bindings stay in the host (D9) — nothing below
// shell/ ever sees a key.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mv::shell {

// Host key codes. 0x21..0x7E are the character the key produced (letters are
// upper-case, symbols are resolved through the layout at the edge, so `?` is
// the key '?' with no Shift). Named keys live above 0xFF.
enum class key : std::uint16_t {
  none = 0,
  space = 0x100,
  backspace,
  enter,
  escape,
  tab,
  insert,
  del,
  home,
  end,
  page_up,
  page_down,
  left,
  right,
  up,
  down,
  f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12,
  // PR 12 (docs/design/16 Rate): the numeric keypad's digits, apart from the number
  // row, which stays zoom. Appended so every value above keeps its number.
  numpad0, numpad1, numpad2, numpad3, numpad4, numpad5, numpad6, numpad7, numpad8, numpad9,
  count
};

inline constexpr int kKeyCount = static_cast<int>(key::count);
// Settings key capture (IslandHost.Settings.cs) encodes these numbers by hand.
static_assert(static_cast<int>(key::f12) == 0x11A && static_cast<int>(key::numpad0) == 0x11B);

[[nodiscard]] constexpr key char_key(char c) noexcept {
  if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  if (c < 0x21 || c > 0x7E) return key::none;
  return static_cast<key>(static_cast<std::uint16_t>(c));
}

enum mod : std::uint8_t {
  mod_none = 0,
  mod_ctrl = 1 << 0,
  mod_shift = 1 << 1,
  mod_alt = 1 << 2,
};

// A symbol from the active layout. `base` is the key with Shift not applied,
// `ignored` is the platform's "modifiers ignored" character (on macOS that
// string still includes Shift, so Shift+/ is '?' there too), and `produced`
// is the glyph the event actually inserted. Letters are the caller's job:
// they keep Shift (Shift+O). A digit keeps `base` and Shift, matching the
// Windows virtual key. Any other ASCII glyph is the shifted character with
// Shift cleared, because the table binds `?` and `+` with no Shift.
[[nodiscard]] inline key resolve_layout_symbol(char32_t base, char32_t ignored, char32_t produced,
                                               bool command_or_control,
                                               std::uint8_t* mods) noexcept {
  if (base >= '0' && base <= '9') return char_key(static_cast<char>(base));
  const char32_t glyph = (!command_or_control && produced >= 0x21 && produced <= 0x7E) ? produced
                                                                                        : ignored;
  if (mods != nullptr) *mods = static_cast<std::uint8_t>(*mods & ~mod_shift);
  if (glyph >= 0x21 && glyph <= 0x7E) return char_key(static_cast<char>(glyph));
  return key::none;
}

inline constexpr int kModCombos = 8;

// docs/design/16 "Modes". Derived from state at keydown (key_router.h), never kept on
// a stack that can go stale when navigation lands somewhere else. Crop and the
// panes arrive with their PRs. `island` is the filmstrip or the gallery, where
// in-pane traversal keys fall through to XAML and letters are typeahead. The
// command bar and the transport keep the mode underneath (docs/design/12 2026-09-13).
enum class mode : std::uint8_t {
  browse = 0,
  video = 1,      // current item is a clip or an animation
  slideshow = 2,
  island = 3,     // focused thumbnail island; visible gallery takes precedence
  loupe = 4,      // Z held on the canvas: arrows nudge the loupe point
  gallery = 5,    // visible gallery owns navigation, even with canvas focus
  runner = 6,     // empty-window game; number keys do not change image zoom
  crop = 7,       // PR 10: crop / straighten on the canvas; arrows nudge the rect
  trim = 8,       // PR 13: trim armed on a clip; layers over video (key_router.cpp)
  // Issue #416 (was #361): a clip with the filmstrip hidden (T), paused or
  // playing. Layers over video like trim; only ← → differ (they skip ±2 s the
  // way Q / E do). With the strip up the arrows walk the folder.
  skim = 9,
  // docs/plans/edit-refresh.md S3: a canvas tool armed on a still (the Remove
  // brush, red-eye). Layers over browse: a key with no kTool row falls back to
  // the browse row unless key_router's blocked_in_tool refuses it.
  tool = 10,
  // #832 S2: a Clear-out review is on the canvas (the AI chrome opened its
  // list and said so). Layers over the mode underneath: only the review's own
  // keys differ, and key_router's blocked_in_review refuses walking, binning
  // and the geometry (the review walks the list itself).
  review = 11,
  // Issue #579: survey (Shift+G) over a still. Layers over browse: the arrows
  // and Enter move and open the focus ring; the cull keys fall through to
  // browse and act on the focused cell (the still the host keeps current).
  survey = 12,
  count
};

inline constexpr int kModeCount = static_cast<int>(mode::count);

// 16 bits since PR 13: crop took the last bit of a byte.
using mode_mask = std::uint16_t;
inline constexpr mode_mask kBrowse = 1 << 0;
inline constexpr mode_mask kVideo = 1 << 1;
inline constexpr mode_mask kSlideshow = 1 << 2;
inline constexpr mode_mask kIsland = 1 << 3;
inline constexpr mode_mask kLoupe = 1 << 4;
inline constexpr mode_mask kGallery = 1 << 5;
inline constexpr mode_mask kRunner = 1 << 6;
inline constexpr mode_mask kCrop = 1 << 7;
inline constexpr mode_mask kTrim = 1 << 8;
inline constexpr mode_mask kSkim = 1 << 9;
inline constexpr mode_mask kTool = 1 << 10;
inline constexpr mode_mask kReview = 1 << 11;
inline constexpr mode_mask kSurvey = 1 << 12;  // issue #579
inline constexpr mode_mask kAllModes = kBrowse | kVideo | kSlideshow | kIsland | kLoupe | kGallery | kRunner |
                                       kCrop | kTrim | kSkim | kTool | kReview | kSurvey;

[[nodiscard]] constexpr mode_mask mask_of(mode m) noexcept {
  return static_cast<mode_mask>(1u << static_cast<unsigned>(m));
}

// What typematic repeat and key-up mean for a binding.
enum class repeat_policy : std::uint8_t {
  edge,       // down edge only; repeats fall through unhandled
  repeat,     // every down, including typematic repeat
  tap_hold,   // `command` on down (a tap skips immediately); first typematic
              // repeat makes it a hold (`hold` per repeat, `release` on key-up)
  momentary,  // `command` on down, `release` on up (hold Z, hold `\`)
};

// One id space with the island's chrome_command (chrome_host.h). 1–19 predate
// the table and keep their values; 15, 16, 18, 19 and 20 are island → native
// notifications, not commands, and stay reserved here so the wire never
// renumbers. static_asserts in chrome_host.h pin the shared values.
enum class command_id : std::uint16_t {
  none = 0,
  open = 1,
  fit = 2,
  one_to_one = 3,
  zoom_in = 4,
  zoom_out = 5,
  zoom_preset = 6,       // island only, arg = factor
  overlay = 7,           // F3 frame-time overlay
  select_item = 8,       // island only, arg = index
  prev = 9,
  next = 10,
  open_folder = 11,
  toggle_gallery = 12,
  close_gallery = 13,    // island only; Esc reaches it through `back`
  gallery_activate = 14, // island only, arg = index
  // 15 set_settings, 16 folder_ready: notifications
  toggle_filmstrip = 17,
  // 18 video_active, 19 set_rate, 20 focus_changed: notifications
  back = 21,             // Esc walks out (docs/design/16)
  first,
  last,
  skip_back,
  skip_forward,
  play_pause,
  jump_back,
  pause,
  jump_forward,
  frame_back,
  frame_forward,
  rate_down,
  rate_up,
  skim_back,
  skim_forward,
  skim_settle,
  reset_stats,
  close_window,
  zoom_200,
  zoom_400,
  // 6b
  fullscreen,
  fill,
  reset_view,
  retired_background,  // was `B` (canvas background); issue #408 removed it. Keeps its id.
  sticky_zoom,
  clipping,
  loupe,
  loupe_release,
  hold_previous,
  hold_previous_release,
  always_on_top,
  info_overlay,
  pan_up,     // ↑ when zoomed, Shift+↑
  pan_down,   // ↓ when zoomed, Shift+↓
  pan_left,   // Shift+←
  pan_right,  // Shift+→
  loupe_nudge_left,   // arrows while Z is held (docs/design/16 "keyboard-nudgeable")
  loupe_nudge_right,
  loupe_nudge_up,
  loupe_nudge_down,
  // 6c
  toggle_mark,
  mark_all,
  unmark_all,
  copy_to,
  copy_to_pick,
  move_to,
  move_to_pick,
  delete_to_recycle_bin,
  // 6d
  slideshow_start,
  slideshow_pause,
  slideshow_faster,
  slideshow_slower,
  blackout,
  shuffle,
  // 6f
  help,
  palette,  // unused: Ctrl+K palette dropped; keep the id so later commands do not shift
  go_to,
  folder_tree,
  typeahead,  // `/` from the canvas: find an item by name
  reveal_in_explorer,  // Ctrl+E: open the folder and select the current file
  gallery_up,
  gallery_down,
  gallery_open_selected,
  open_settings,  // Ctrl+, and the Settings button: the settings screen
  gallery_larger,
  gallery_smaller,
  // PR 7 pairs (docs/design/04, docs/design/16)
  play_motion,  // `;`: play a Live Photo's motion once, back to the still
  open_raw,     // show the RAW half of a RAW+JPEG stop (unbound by default)
  open_jpeg,    // back to the JPEG / HEIC half (unbound by default)
  mute,         // Shift+M (docs/design/16 Video): toggle the clip's audio
  game_toggle_3d,  // 3 in the empty-window runner only
  // PR 9 (docs/design/16 View + Overlays)
  metadata_pane,  // `I`: summary card, full tree, clip stream inspector
  af_points,      // Shift+O: AF-point quads from the maker notes already read
  eyedropper,     // Shift+I: one-pixel readout under the cursor
  copy_clipboard, // Ctrl/Cmd+C: the eyedropper's readout if it is on, else the marked / current file(s)
  // PR 10 (docs/design/16 View + Crop mode). Appended; every id above keeps its value.
  rotate_ccw,       // `[`: −90°, a lossless file write on a JPEG
  rotate_cw,        // `]`: +90°
  flip_horizontal,  // H
  flip_vertical,    // V
  crop_mode,        // Shift+C: enter crop / straighten
  crop_commit,      // Enter in crop mode (Esc cancels through `back`)
  crop_move_left,   // arrows in crop mode move the rect
  crop_move_right,
  crop_move_up,
  crop_move_down,
  crop_narrower,    // Shift+arrows in crop mode move the bottom-right corner
  crop_wider,
  crop_shorter,
  crop_taller,
  straighten_ccw,   // `,` `.` in crop mode: ∓0.5°
  straighten_cw,
  export_image,     // Ctrl+S: bake the stack into a new file
  undo_edit,        // Ctrl+Z: pop the edit stack
  reset_edits,      // Ctrl+R: clear it — the original, exactly
  folder_up,        // Ctrl/Cmd+Up, open the enclosing folder. Appended so the ids above keep their values.
  folder_prev,      // Ctrl/Cmd+Left, open the previous sibling folder
  folder_next,      // Ctrl/Cmd+Right, open the next sibling folder
  // PR 11 (docs/design/16 Pane: adjust). Appended; every id above keeps its value.
  adjust_pane,         // Shift+A: show / hide the adjust pane, focus its first slider
  // Island-only, keyless: the pane's sliders post their value as the command's
  // float argument, one id per parameter (edit::adjust_param order).
  adjust_exposure,
  adjust_contrast,
  adjust_saturation,
  adjust_temperature,
  adjust_tint,
  adjust_reset,        // the pane's Reset button: every slider back to 0, one undo step
  // Milestone G (docs/design/18 "Commands"). Appended. Listed, routed and shown only
  // while the Import add-on is installed (set_addon_commands_available).
  open_import,      // Ctrl+Shift+I: the Import window
  import_now,       // Ctrl+Shift+F7: import the marked / current file(s), last preset
  // PR 12 (docs/design/16 Rate). Appended; every id above keeps its value. Numpad
  // 0-5 or Ctrl+Shift+0-5 (Cmd+Shift on a Mac, which has no keypad on a laptop).
  // 0 clears the rating. Written to the file, or its sidecar, on the I/O pool.
  set_rating_0,
  set_rating_1,
  set_rating_2,
  set_rating_3,
  set_rating_4,
  set_rating_5,
  edit_comment,  // Ctrl+I: show the metadata pane and put the keyboard in its comment field
  // PR 13 (docs/design/16 Video and trim, docs/design/08). Appended; every id above keeps its value.
  trim_mode,           // Ctrl+T on a clip: arm / disarm trim
  trim_in,             // `[` in trim: in marker at the playhead
  trim_out,            // `]` in trim: out marker at the playhead
  trim_clear,          // Backspace in trim: clear both markers
  trim_preview,        // P in trim: A-B loop over exactly what Path 1 will write
  trim_keyframe,       // Enter in trim: Path 1, keyframe stream copy
  trim_reencode,       // Shift+Enter in trim: Path 2, frame-accurate re-encode (slower)
  keyframe_prev,       // Ctrl+Left in trim: previous keyframe (docs/design/16)
  keyframe_next,       // Ctrl+Right in trim: next keyframe
  jobs_pane,           // Ctrl+J: the job queue panel (docs/design/08: keyboard-reachable)
  // PR 14 (docs/design/08 "Other operations"). Appended.
  clip_tools,          // Ctrl+S on a clip: rotate / split / remux / frame / audio / GIF flyout
  clip_split,          // Ctrl+B on a clip: split at the playhead's nearest keyframe
  trim_remove_middle,  // Ctrl+X in trim: a copy without [in, out)
  // PR 15 (docs/design/16 View, docs/design/10 "OS integration"). Appended.
  copy_path,           // Ctrl/Cmd+Shift+C: the marked / current path(s) as text
  copy_flattened,      // Ctrl+Alt+C / Cmd+Opt+C: the current still, edits baked, as a PNG
  share,               // Ctrl/Cmd+Shift+S: the OS share sheet with the marked / current file(s)
  // PR 29 (docs/design/20 the Edit workspace). Appended; every id above keeps its value.
  edit_workspace,         // Enter (Return) on a still or a clip: open / close the Edit workspace
  crop_aspect_cycle,      // A in crop: the next aspect preset (Free, Original, 1:1, 4:3, 3:2, 16:9, 5:4)
  crop_aspect_swap,       // X in crop: portrait <-> landscape for the locked preset
  show_original,          // Y held on a still: the original pixels, edits kept
  show_original_release,
  // Island-only, keyless: the Crop pane's preset buttons (argument = preset,
  // + 16 for portrait) and its straighten slider (argument = degrees).
  crop_aspect_set,
  crop_straighten_set,
  // Milestone H, PR 22 (docs/design/17 "UI and commands", docs/design/16). Appended. Listed,
  // routed and shown only while the AI pack is loaded.
  search_open,         // Ctrl+F: the search box, keyboard-focused
  search_similar,      // Ctrl+Shift+F: photos and moments like the one on screen
  search_next_match,   // N on a clip opened from results: the next matching moment
  search_prev_match,   // Shift+N: the previous one
  // Pages of a multi-page file — TIFF, PDF, DOCX (docs/plans/audio-and-documents.md
  // §2.3). Appended. One navigation stop per file; these move inside it.
  next_page,           // Ctrl/Cmd+PageDown
  prev_page,           // Ctrl/Cmd+PageUp
  // docs/design/25 (2026-10-03): rows an add-on's manifest contributes. Their name,
  // key and modes are set when the add-on loads (set_addon_commands) and the
  // row is listed, routed and shown only while it is. Eight is the ceiling;
  // a ninth command is dropped and the add-on told so in its log.
  addon_cmd_0,
  addon_cmd_1,
  addon_cmd_2,
  addon_cmd_3,
  addon_cmd_4,
  addon_cmd_5,
  addon_cmd_6,
  addon_cmd_7,
  // Ctrl/Cmd+N: another window, its own process (docs/design/16 "Window").
  // Appended after the add-on slots so every earlier wire id stays put.
  new_window,
  // Issue #210 (docs/design/16 "Marks, copy, move"): F2 renames the file on screen,
  // its pair and its sidecars with it. Appended.
  rename_file,
  // Issue #206 (docs/design/16 "Status, sort, filter, typeahead"): View > Show. Appended.
  // kind_filter_next cycles All / Photos / Videos / RAW / Marked and ships with
  // no key (Settings can give it one); kind_filter_set is the menus' and
  // carries the filter (io::kind_filter) as its argument.
  kind_filter_next,
  kind_filter_set,
  // Issue #207 (docs/design/16 "Rate", docs/design/06): culling. Appended. X toggles
  // reject (rating -1), numpad / Ctrl+Shift 6-9 set the colour label Lightroom
  // gives those keys (Red, Yellow, Green, Blue; the same key again clears),
  // U clears it. One file, the one on screen, through PR 12's writer.
  reject,
  label_red,
  label_yellow,
  label_green,
  label_blue,
  clear_label,
  // Issue #209 (docs/design/16 View): Shift+Z springs to 100 % centred on the
  // active AF point from the maker notes already read. Camera state only.
  // Appended after #207's ids so every earlier wire id stays put.
  zoom_af_point,
  // Issue #208 (docs/design/16 "View"): `|` toggles a two-up compare of the
  // previous still beside the current one, under one camera. Appended.
  // Appended after #207's ids so every earlier wire id stays put.
  compare_two_up,
  // Issue #429 (docs/design/16 "View"): the page sidebar of a PDF, DOCX or PPTX
  // with the filmstrip hidden. Appended. Shift+T, beside T: the two strips
  // share the job (the folder's files, this file's pages) and never show at once.
  toggle_page_sidebar,
  // Issue #614 (docs/design/16 "Print"): Ctrl+P / Cmd+P, the OS print dialog for
  // the photo on screen with its edits baked, or the marks as a contact sheet.
  // Appended.
  print,
  // docs/plans/edit-adjust.md slice 1: the full Adjust list. Island-only,
  // appended. The sliders carry their value, in edit::adjust_param order from
  // highlights; adjust_auto and adjust_reset_section carry an
  // edit::adjust_section.
  adjust_highlights,
  adjust_shadows,
  adjust_whites,
  adjust_blacks,
  adjust_vibrance,
  adjust_mono,
  adjust_mono_filter,
  adjust_mono_tone,
  adjust_vignette,
  adjust_vignette_radius,
  adjust_vignette_softness,
  adjust_auto,           // a section's Auto (edit/auto_adjust.h), one undo step
  adjust_reset_section,  // a section's sliders back to 0, one undo step
  // Slice 2: Levels, island-only sliders in edit::adjust_param order from
  // levels_black. (A curve travels as parked text, chrome_cmd_adjust_curve.)
  adjust_levels_black,
  adjust_levels_mid,
  adjust_levels_white,
  adjust_levels_red_black,
  adjust_levels_red_mid,
  adjust_levels_red_white,
  adjust_levels_green_black,
  adjust_levels_green_mid,
  adjust_levels_green_white,
  adjust_levels_blue_black,
  adjust_levels_blue_mid,
  adjust_levels_blue_white,
  // Slice 3: what the next click on the photo does; the argument is
  // shell::adjust_pick * 1000 + (the red-eye size + 100). Selective colour's
  // sliders travel as parked text (chrome_cmd_adjust_param).
  adjust_pick,
  // Slice 6: Open closed eyes (a new file beside the still). Island-only.
  adjust_open_eyes,
  // docs/design/17 "Reviewing a person" (2026-11-02): Ctrl+Shift+P, beside
  // Ctrl+Shift+F's "Find similar": the photos and moments of the person whose
  // face is largest in the still or paused frame on screen. Appended; only
  // while the AI pack is loaded.
  search_this_person,
  // docs/plans/edit-refresh.md S1: the right column 40 wider / narrower. No
  // default key: the View menu and Settings (remappable).
  pane_wider,
  pane_narrower,
  // docs/plans/edit-refresh.md S2: the Edit header's one-click ✦ Auto (tone,
  // then white balance; edit::kAutoEnhanceSections), one undo step; again
  // right after, it takes itself back. No default key: the Edit menu, the
  // header and Settings (remappable).
  auto_enhance,
  // docs/plans/edit-refresh.md S3: canvas tools (shell/canvas_tool.h). Appended.
  // In tool mode `[` `]` size the tool (they never rotate there), Ctrl/Cmd+Z
  // and Ctrl/Cmd+Shift+Z undo / redo one stroke or spot, Backspace / Delete
  // clear the strokes (never the Bin), Enter applies (Remove) or puts the
  // tool down, and Space held pans. `B` on a still arms the Remove brush.
  // tool_red_eye / tool_extend / tool_faces ship unbound (menus, the rail,
  // Settings).
  tool_smaller,
  tool_bigger,
  tool_undo,
  tool_redo,
  tool_clear,
  tool_apply,
  tool_pan,
  tool_pan_release,
  tool_brush,
  tool_red_eye,
  tool_extend,
  tool_faces,
  // docs/design/16 "Folder navigation" / "Drag and drop into folders". Appended.
  folder_back,     // Ctrl/Cmd+[: the folder before this one, its selection kept
  folder_forward,  // Ctrl/Cmd+]
  new_folder,      // Ctrl/Cmd+Shift+N: a new folder in the one on screen
  paste_files,     // Ctrl/Cmd+V: copy the files on the clipboard into the folder on screen
  // #814, #815 (docs/design/17 "Timeline"): Ctrl/Cmd+Shift+T, the Timeline (year, month, day,
  // On this day, trips) over Local search's index. Appended; only while the AI pack is loaded.
  timeline_open,
  // docs/plans/albums.md (#819): the Collections view and adding to an album. Appended.
  open_collections,   // Ctrl/Cmd+L: albums, kept collections and suggestions
  add_to_album,       // Ctrl/Cmd+Shift+L: the selection (or the item on screen) into an album
  album_from_folder,  // no default key: the folder on screen as an album (snapshot or kept in step)
  // The culling set (issues #578, #579, #581, #582, #602), one appended block.
  // Issue #578 (docs/design/16 "View"): P pins the still on screen as two-up
  // compare's left half, so a burst walks against one fixed pick; again unpins.
  compare_pin,
  // Issue #581 (docs/design/16 "View"): Shift+P cycles the view mode: focus
  // peaking, then red / green / blue / luma isolation, then back to normal.
  view_mode_cycle,
  // #832 S2: the AI pack's Clear-out review (unbound; the palette, Settings and the menus),
  // and its keys in mode::review (X / ← bin, K / → keep, ↓ / S skip, Ctrl+Z undo,
  // Shift+K keep all like this). The AI chrome does the work.
  clearout_open,
  clearout_bin,
  clearout_keep,
  clearout_skip,
  clearout_undo,
  clearout_keep_like,
  // Island argument, no key: the AI chrome says a review is on the canvas (1)
  // or over (0; 2 also leaves its list); the host keeps it in view_state.review.
  clearout_review,
  // Issue #579 (docs/design/16 "Survey"): Shift+G lays the marked stills (or
  // the still on screen and its neighbours) side by side; the arrows move the
  // focus ring (up / down reuse gallery_up / gallery_down, a grid's rows),
  // Enter opens the focused cell one-up at fit.
  survey_toggle,
  survey_left,
  survey_right,
  survey_open,
  // #813 (docs/design/06 "Geotagging from a GPX track"): Ctrl/Cmd+Shift+G opens
  // the geotag sheet for the marked files, or the folder's. Appended.
  geotag_gpx,
  count
};
inline constexpr int kAddonCommandSlots = 8;

inline constexpr int kCommandCount = static_cast<int>(command_id::count);

// set_rating_0..5 -> 0..5, else -1.
[[nodiscard]] constexpr int rating_of_command(command_id id) noexcept {
  const int v = static_cast<int>(id) - static_cast<int>(command_id::set_rating_0);
  return v >= 0 && v <= 5 ? v : -1;
}

// label_red..label_blue -> 1..4 (shell::colour_label), clear_label -> 0, else -1.
[[nodiscard]] constexpr int label_of_command(command_id id) noexcept {
  if (id == command_id::clear_label) return 0;
  const int v = static_cast<int>(id) - static_cast<int>(command_id::label_red);
  return v >= 0 && v <= 3 ? v + 1 : -1;
}

[[nodiscard]] constexpr bool is_reserved_notification(int id) noexcept {
  return id == 15 || id == 16 || id == 18 || id == 19 || id == 20;
}

// Ids that once were commands and are kept as holes so later ids keep their
// wire values. 76 is the dropped Ctrl+K palette (docs/design/12 2026-09-13);
// retired_background was `B`, the canvas background, removed with it by issue
// #408 (docs/design/12 2026-10-15). No binding, never dispatched.
[[nodiscard]] constexpr bool is_retired_command(int id) noexcept {
  return id == static_cast<int>(command_id::palette) ||
         id == static_cast<int>(command_id::retired_background);
}

// A row whose key is key::none is listed (Settings can give it one) but not
// routed. Only commands docs/design/16 names without a key ship that way (PR 7: Open
// RAW / Open JPEG, which docs/design/04 put in the dropped palette).
struct binding {
  key k = key::none;
  std::uint8_t mods = mod_none;
  mode_mask modes = 0;
  repeat_policy policy = repeat_policy::edge;
  command_id command = command_id::none;
  command_id hold = command_id::none;     // tap_hold only
  command_id release = command_id::none;  // tap_hold and momentary
};

struct command_info {
  command_id id = command_id::none;
  const char* name = "";  // palette label; unique
  // Island-only commands carry an argument (an index, a zoom factor) and have
  // no key by design. A retired command may also keep a keyless entry so its
  // wire id remains named without appearing in Settings or `?`.
  bool keyless = false;
};

[[nodiscard]] std::span<const binding> default_bindings() noexcept;
// The table the router, `?` and Settings share. Starts as default_bindings;
// remaps edit it in place so those three cannot drift.
[[nodiscard]] std::span<const binding> live_bindings() noexcept;
void reset_live_bindings() noexcept;
// Change row `index` to (k, mods). A collision in overlapping modes swaps the
// two rows so nothing is left unbound. False if index is out of range.
[[nodiscard]] bool rebind_live(int index, key k, std::uint8_t mods) noexcept;
// Set row `index` to (k, mods) exactly, `key::none` included, with no swap:
// how a saved table is put back (each row's saved key is its final key) and
// how a keymap pack (shell/keymap.h) writes the rows it names.
[[nodiscard]] bool set_live_key(int index, key k, std::uint8_t mods) noexcept;
// What Settings persists of the remaps, on both hosts (issue #153): one entry per
// built-in row whose key or modifiers differ from the default, in row order. A row a
// swap left unbound is carried as key::none, so a reload unbinds it instead of
// handing its default key back (two rows on one key). apply_key_remaps resets the
// live table and sets the listed rows as listed (not a rebind_live replay, whose
// swaps would move rows the list does not name). Out-of-range entries are skipped.
// Contributed add-on rows are never in the list, nor is a built-in row its add-on's
// own rows supersede (command_superseded): its missing key exists only while that
// add-on is loaded, so it is saved as its default (issue #357).
struct key_remap {
  int row = 0;
  key k = key::none;
  std::uint8_t mods = mod_none;
};
[[nodiscard]] std::vector<key_remap> live_key_remaps();
void apply_key_remaps(std::span<const key_remap> remaps) noexcept;
[[nodiscard]] std::span<const command_info> command_infos() noexcept;
[[nodiscard]] const command_info* find_command(command_id id) noexcept;
// Bound commands whose effect has not landed yet. Empty before PR 6 ships.
[[nodiscard]] std::span<const command_id> pending_commands() noexcept;

// Remaps of contributed add-on rows (owner, 2026-10-29: a Local search or
// Driftwire key changed in Settings came back on its default at the next launch).
// A contributed row's index moves as add-ons come and go, so it is kept by its
// name, "<add-on id>/<command id>", with the key it was given, key::none for a
// row left unbound. One entry per row off its manifest key. A remap of an
// add-on not loaded now is kept as it was, so it is back when the add-on is;
// set_addon_commands puts the kept keys on the rows it appends. Reset (and
// so apply_key_remaps and a keymap pack) forgets them; a reload calls
// apply_addon_key_remaps after apply_key_remaps.
struct addon_key_remap {
  std::string command;  // "<add-on id>/<command id>"
  key k = key::none;
  std::uint8_t mods = mod_none;
};
[[nodiscard]] std::vector<addon_key_remap> live_addon_key_remaps();
void apply_addon_key_remaps(std::span<const addon_key_remap> remaps);

// Add-on commands (docs/design/18: "They exist only while Import is installed").
// With the add-on absent, describe_commands() does not list them and the host
// does not run them, so the key falls through as if unbound.
// Milestone H: one flag per add-on family, so Import's keys and the AI pack's
// come and go independently. The bool overloads are Import's (Milestone G).
enum class addon_family : std::uint8_t { none = 0, import = 1, ai = 2 };
[[nodiscard]] addon_family addon_family_of(command_id id) noexcept;
[[nodiscard]] bool is_addon_command(command_id id) noexcept;
void set_addon_commands_available(addon_family family, bool available) noexcept;
[[nodiscard]] bool addon_commands_available(addon_family family) noexcept;
// Whether this add-on command may run now (always true for a base command).
[[nodiscard]] bool addon_command_available(command_id id) noexcept;
// Whether `id` is a built-in row of an add-on whose loaded manifest
// contributes rows of its own (set_addon_commands): such a row stays without
// a key, so the router never answers it ahead of the contributed one.
[[nodiscard]] bool command_superseded(command_id id) noexcept;
void set_addon_commands_available(bool available) noexcept;
[[nodiscard]] bool addon_commands_available() noexcept;

// A command an add-on's manifest contributes (docs/design/25, manifest_command),
// resolved by the host into a live row: `addon` and `id` name it to the
// add-on's chrome, `payload` says what rides along ("none", "marks",
// "marked_or_current", "screen").
struct addon_command_row {
  std::string addon;
  std::string id;
  std::string name;
  key k = key::none;
  std::uint8_t mods = mod_none;
  mode_mask modes = 0;
  std::string payload;
  // docs/design/25 PR 57: a row a script add-on (another maker's) contributes.
  // Its key never displaces the base app's: on a clash with a built-in row (or
  // an earlier contributed row) in an overlapping mode the key is dropped and
  // `note` says why, for Settings. The host's script runtime runs it, not a chrome.
  bool script = false;
  std::string note;
};
// Replaces every contributed row with `rows` (at most kAddonCommandSlots;
// the rest are dropped): they take addon_cmd_0.. in order and are appended
// to the live table after the built-in rows, so remaps of built-in rows keep
// their indices. The caller rebuilds the router and the chrome's table.
void set_addon_commands(std::span<const addon_command_row> rows);
// What set_addon_commands did with each script row's key, for Settings:
// [{"addon","id","note"}] for every row whose key was dropped (a clash, or no
// slot left). "[]" when none.
[[nodiscard]] std::string addon_command_notes_json();
// The row behind addon_cmd_n, or null when that slot is empty.
[[nodiscard]] const addon_command_row* addon_command(command_id id) noexcept;
// The slot `addon`'s command `id` is in now, or command_id::none (the add-on
// is not loaded). docs/plans/edit-adjust.md slice 5: the Edit strip's
// Enhance… runs Enhance's own "open" row.
[[nodiscard]] command_id find_addon_command(std::string_view addon, std::string_view id) noexcept;
// "Ctrl+Shift+I" / "Cmd+Shift+F7" (Cmd and Option are the Mac spellings of
// Ctrl and Alt) to a key and modifiers; false for anything else. The inverse
// of key_label for the keys it names.
[[nodiscard]] bool parse_key_label(std::string_view label, key& k, std::uint8_t& mods) noexcept;
// "viewing" | "video" | "browse" | "all" to a mode mask; 0 for anything else.
[[nodiscard]] mode_mask parse_modes(std::string_view modes) noexcept;

// "Ctrl+Shift+O", "Space", "F3", "?" — what `?` and the palette show.
[[nodiscard]] std::string key_label(key k, std::uint8_t mods);

// The table for the chrome (docs/design/16: the palette and `?` filter the same
// static table). One UTF-8 line per binding: "id\tmodes\tname\tkeys\n", where
// modes is the mode_mask the binding is live in and keys is its label
// ("hold Z" for a momentary key, "hold Q" for a tap/hold's hold command).
// Island-only and release commands are not listed. Bindings never cross the
// C ABI; this goes to the shell's own island.
[[nodiscard]] std::string describe_commands();

// Whether the palette may run `id` on its own. A palette entry has no key-up,
// so a momentary key's command, a tap/hold's hold, and any release are shown
// in `?` but not offered to run (review note 39). The fifth column of
// describe_commands() is this, as 1 or 0.
[[nodiscard]] bool palette_runnable(command_id id) noexcept;

// Host menu items that stand for a command (issue #182). Whether any live row
// runs `id` in a mode in `modes`: the Mac greys Open, Next and the rest where
// the table does not run them (mid-crop, walking away drops the draft).
[[nodiscard]] bool command_live_in(command_id id, mode_mask modes) noexcept;
// The chord a menu item for `id` shows and answers: the first live row of
// `id` with Ctrl (Cmd on the Mac) whose key and modifiers no row of another
// command holds, in any mode; null when there is none. A menu key equivalent
// fires in every mode, so a chord shared with another command stays the
// router's, which tells the modes apart.
[[nodiscard]] const binding* menu_chord(command_id id) noexcept;

}  // namespace mv::shell
