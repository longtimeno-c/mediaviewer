// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Loads the C# WinUI chrome and attaches a DesktopWindowXamlSource island.
//
// docs/design/10 PR 3, D1 amendment: the Win32 window and D3D11 swapchain stay the
// app; chrome is hosted inside them. C++ never talks to WinUI types — it loads
// MediaViewer.Chrome.dll through hostfxr and calls a handful of entry points.
// Canvas mouse-move does not cross this boundary (docs/design/02).
#pragma once

#include <windows.h>

#include <cstdint>
#include <iterator>
#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#include "core/result.h"
#include "meta/meta.h"
#include "shell/adjust_pane.h"
#include "shell/commands.h"
#include "shell/key_router.h"

namespace mv::shell {

// Commands the island posts back. The C# side uses the same integers.
enum chrome_command : int {
  chrome_cmd_open = 1,         // media picker: photos and clips
  chrome_cmd_fit = 2,
  chrome_cmd_one_to_one = 3,
  chrome_cmd_zoom_in = 4,
  chrome_cmd_zoom_out = 5,
  chrome_cmd_zoom_preset = 6,  // arg is the zoom factor (0.5, 1, 2, 4)
  chrome_cmd_overlay = 7,
  chrome_cmd_select_item = 8,  // arg is the folder index
  chrome_cmd_prev = 9,
  chrome_cmd_next = 10,
  chrome_cmd_open_folder = 11,     // folder picker
  chrome_cmd_toggle_gallery = 12,
  chrome_cmd_close_gallery = 13,
  chrome_cmd_gallery_activate = 14,  // arg is the folder index: select and leave the gallery
  chrome_cmd_set_settings = 15,      // arg is a view_settings flag word
  chrome_cmd_folder_ready = 16,      // arg is the item count the island just listed
  chrome_cmd_toggle_filmstrip = 17,
  chrome_cmd_video_active = 18,      // arg != 0 while a clip is open: show the transport
  chrome_cmd_set_rate = 19,          // arg is the playback rate the dropdown picked
  chrome_cmd_focus_changed = 20,     // arg is a focus_kind (key_router.h): which island, or text
  // Island notifications added after the command table filled the low ids
  // live above every command id, so the two ranges never meet.
  chrome_cmd_popup = 1000,           // arg != 0 while a `?` / go-to / find flyout is up
  chrome_cmd_rebind = 1001,          // packed: row | (key << 8) | (mods << 20)
  chrome_cmd_reset_keys = 1002,      // restore the default map
  // PR 8 updater. Chrome, not a command: no key, no row in `?` or Settings
  // (docs/design/16 — an update affordance is chrome). arg 0: the user clicked
  // "Update ready — restart"; arg 1: Update.exe is armed, close now; arg 2:
  // an add-on update waits on a restart (through Update.exe when an app
  // update is staged too, else MediaViewer starts again after it exits).
  chrome_cmd_update_restart = 1003,
  // PR 9. tree_open: the user chose a folder in the tree; native pulls the path
  // with take_tree_path (the callback carries only a float). set_sort: arg is the
  // packed sort order (io/sort_order.h pack_sort).
  chrome_cmd_tree_open = 1004,
  chrome_cmd_set_sort = 1005,
  // PR 10. The export dialog was confirmed; arg is the packed choice
  // (edit_session.h pack_export). Cancel sends nothing.
  chrome_cmd_export = 1006,
  // PR 26 folder tiles. Chrome, not keyed commands: the gallery posts these.
  chrome_cmd_open_subfolder = 1007,   // arg is the child-folder index
  chrome_cmd_open_crumb = 1008,       // arg is the breadcrumb index
  chrome_cmd_gallery_columns = 1009,  // arg is cells per row
  // Milestone G. arg 1: the Import add-on is installed and loaded, so its
  // commands exist (docs/design/18 "Commands"); arg 0: it is not.
  chrome_cmd_addon_state = 1010,
  // Milestone G. Open a file in the viewer (Import's Enter); native pulls the
  // path with take_tree_path, as for the tree.
  chrome_cmd_open_path = 1011,
  // PR 12. The metadata pane's comment field was committed (Return or leaving
  // it); native pulls the text with take_parked_text. Revert puts the fields
  // back to the session's first snapshot. The stars post set_rating_0..5.
  chrome_cmd_meta_comment = 1012,
  chrome_cmd_meta_revert = 1013,
  // PR 14. The clip tools flyout was confirmed; arg is the packed choice
  // (shell/trim_state.h pack_clip_choice). Cancel sends nothing.
  chrome_cmd_clip_tool = 1014,
  // PR 13. The island drained MV_COMPLETION_CLIP_INDEX (the island owns the
  // drain); arg is the request id, which native reads with mv_clip_index_get.
  chrome_cmd_clip_index = 1015,
  // Appearance only: WinUI sends the theme's canvas token (Default: the
  // system window colour) as an exact 24-bit integer carried by float (all
  // integers up to 2^24 are exact). Issue #408: it is the clear on every
  // screen, and it comes last: it publishes the tokens sent before it
  // (chrome_cmd_home_surface .. home_effect_size), which only store.
  chrome_cmd_home_colour = 1016,
  // Issue #38: arg != 0 while the transport is held open by something the
  // host cannot see from the canvas -- a scrub drag, the More flyout, a
  // dropdown. Release restarts the idle clock.
  chrome_cmd_transport_hold = 1017,
  // The transport row's natural width in DIPs (it grows while trim is armed).
  // Native sizes the bar to it, so the island hugs its controls instead of
  // being a long empty box around them.
  chrome_cmd_transport_width = 1018,
  // PR 29 (docs/design/20): the Edit workspace (moved up one again, 2026-09-27, when
  // main's transport_width took 1018). edit_tab: arg is the shell::edit_tab
  // the strip's tab row picked. edit_action: arg is a chrome_edit_action.
  chrome_cmd_edit_tab = 1019,
  chrome_cmd_edit_action = 1020,
  // PR 29 (owner, 2026-09-26): every tag editable. meta_tags: native pulls
  // the parked edits with take_parked_text, one per line: "S\tkey\tvalue"
  // sets, "R\tkey" removes; #352: "L\ttext" is the Location editor's text as
  // typed (meta::parse_location; blank removes the location). meta_date: the parked "YYYY-MM-DD HH:MM:SS" goes
  // into every capture-time tag; arg 1 removes them all (nothing parked).
  chrome_cmd_meta_tags = 1021,
  chrome_cmd_meta_date = 1022,
  // PR 30 (docs/design/21): the Video Editor window's timeline. editor_seek: arg is
  // the program time in milliseconds (exact to 4.6 h in a float), and selects
  // the piece there; editor_action: arg is a chrome_editor_action.
  chrome_cmd_editor_seek = 1023,
  chrome_cmd_editor_action = 1024,
  // Drag-out (the Mac's FolderStore.dragFiles). drag_items: a gallery or
  // filmstrip cell started a drag; arg is its folder index. Native answers at
  // once, inside the call, with set_drag_paths: every marked item in listing
  // order, pairs expanded, when that cell is marked; else nothing, and the
  // cell drags itself (and its pair).
  // drag_ended: that drag finished (dropped or cancelled). While one of our
  // own drags is in flight, our own drop targets refuse it.
  chrome_cmd_drag_items = 1025,
  chrome_cmd_drag_ended = 1026,
  // Open > Recent folders (the Mac's File > Open Recent): arg is the row in
  // the list set_recent_folders last pushed. A folder that is gone beeps and
  // leaves the list, as a welcome-card click does.
  chrome_cmd_open_recent = 1027,
  // A piece's edge dragged on the timeline. trim_grab: arg is index * 2 +
  // edge (0 in, 1 out), or -1 to let go; trim_to: arg is the edge's new
  // source time in milliseconds (exact to 4.6 h in a float). One undo a drag.
  chrome_cmd_editor_trim_grab = 1028,
  chrome_cmd_editor_trim_to = 1029,
  // A document's "Open in <app>" (docs/design/20): arg is the row of the apps
  // set_edit_view last listed, or -1 for the default.
  chrome_cmd_open_in_app = 1030,
  // Issue #214: the transport's More flyout. Native owns volume, mute, the
  // audio track and the A-B loop, as it owns the rate, so the flyout and the
  // keys (Up / Down, Shift+M, trim's P) cannot drift; native pushes the result
  // back with apply_audio. video_volume: arg is 0..1. video_muted: arg != 0
  // mutes. video_track: arg is the audio track index. video_loop: arg is a
  // chrome_loop_action.
  chrome_cmd_video_volume = 1031,
  chrome_cmd_video_muted = 1032,
  chrome_cmd_video_track = 1033,
  chrome_cmd_video_loop = 1034,
  // docs/design/25 PR 56: Settings applied a keymap pack. Native pulls the pack's
  // JSON (mv_open_addon_keymap_json) with take_tree_path, applies it to the
  // live table (shell/keymap.h), persists and republishes. 1050, not the next
  // free number, so the add-on PRs beside it (57-59) keep theirs.
  chrome_cmd_apply_keymap = 1050,
  // Issue #210: the rename popup was confirmed (Enter); native pulls the new
  // name (no extension) with take_parked_text. Esc sends nothing.
  chrome_cmd_rename = 1035,
  // Issue #413: the gallery's shift-click range. Native pulls the folder
  // indices (comma-separated, in the grid's order) with take_parked_text; arg
  // is the anchor, the cell selected when it was made. While the gallery is up
  // and the anchor is still selected, copy, F7/F8, Delete, copy path, Share and
  // drag-out act on the range.
  chrome_cmd_gallery_range = 1036,
  // Issue #408: the rest of the theme the native empty window draws with,
  // sent by RefreshTheme before chrome_cmd_home_colour. Tokens are 0xRRGGBB
  // in the float, as home_colour. home_effect: arg is a shell::home_effect
  // (0 none); then its ink (0xRRGGBB) and an intensity, a speed and a size in
  // 0.01 .. 1. 1070 up, clear of the next free numbers other branches take.
  chrome_cmd_home_surface = 1070,
  chrome_cmd_home_title = 1071,
  chrome_cmd_home_body = 1072,
  chrome_cmd_home_hairline = 1073,
  chrome_cmd_home_accent = 1074,
  chrome_cmd_home_effect = 1075,
  chrome_cmd_home_effect_rgb = 1076,
  chrome_cmd_home_effect_intensity = 1077,
  chrome_cmd_home_effect_speed = 1078,
  chrome_cmd_home_effect_size = 1079,
  // The pointer moved or a key went down over an island (the bar, a pane):
  // the empty window's ground restarts its clock (input_snapshot::pointer_seq).
  // The chrome sends it a few times a second at most; no frame by itself.
  chrome_cmd_home_ground_input = 1080,
  // The "Press T" filmstrip hint card's "Got it" (shell/filmstrip_hint.h): the
  // hint is learned, as T hiding the strip over a document teaches it.
  chrome_cmd_hint_learned = 1081,
  // Issue #429: a page sidebar row was clicked; arg is the page (0-based).
  // Native turns to it as Ctrl+PageDown would.
  chrome_cmd_select_page = 1082,
  // Issue #429: the island drained MV_COMPLETION_IMAGE_OPENED (native does not
  // drain while it is attached), so the page count of what is on screen is
  // known: native shows or updates the page sidebar.
  chrome_cmd_image_opened = 1083,
  // docs/plans/edit-adjust.md slice 2: a curve from the adjust pane. Native
  // pulls "channel\tx,y;x,y;..." (0 image, 1 red, 2 green, 3 blue; x and y
  // 0..1, at most 8 points) with take_parked_text. 1090 up for edit-adjust.
  chrome_cmd_adjust_curve = 1090,
  // Slice 3: one adjust parameter as parked "param\tvalue" (edit::adjust_param;
  // selective colour's sliders, which have no command of their own).
  chrome_cmd_adjust_param = 1091,
  // Slice 5b: a typed request (edit/prompt.h), parked as UTF-8 text.
  chrome_cmd_adjust_prompt = 1092,
  // Slice 7: the Remove brush; the argument 0 the last stroke off, 1 all of
  // them, 2 Remove (Enhance's sheet takes what is brushed).
  chrome_cmd_adjust_brush = 1093,
  // docs/plans/edit-refresh.md S2 (ids reserved in that plan). edit_strip_height:
  // the Edit header's own height in DIPs (it is intrinsic: one row or two,
  // labels or icons, the type scale); native clamps it to [72, 220] and lays
  // the panes out under it, re-laying only on a change of more than 1 DIP.
  chrome_cmd_edit_strip_height = 1094,
  // The other way, through notify(): native tells the panes the column edge's
  // state, arg 0 idle, 1 hot (the pointer is on it), 2 dragged. The pane on
  // top turns its left border to the accent at 2 px (the Mac's MvPaneEdgeView).
  chrome_cmd_pane_edge_state = 1095,
  // docs/plans/edit-refresh.md S3: the canvas tools (shell/canvas_tool.h).
  // canvas_tool: arg >= 0 arms a tool, tool x 1000 + size in DIP (size 0
  // keeps the tool's own; tool 0 puts it down, the bar's Done); arg < 0 is one
  // of the context bar's buttons, -(shell::tool_bar_action + 1). tool_size_set:
  // the bar's size slider, DIP. tool_erase_set: the Paint / Erase toggle, 1 / 0.
  chrome_cmd_canvas_tool = 1096,
  chrome_cmd_tool_size_set = 1097,
  chrome_cmd_tool_erase_set = 1098,
  // inspector_min: the narrowest
  // inspector the island lays out unclipped, in DIPs (300 x the theme's type
  // scale; shell/pane_width.h theme_min). Sent with the theme; native re-clamps.
  chrome_cmd_inspector_min = 1099,
  // The Video Editor's light and colour (docs/plans/video-editor-look.md
  // slice 2): one id per slider, arg the value (exposure in EV, the rest
  // -100..100); chrome_cmd_editor_light_drag arg 1 starts a drag (one undo
  // step), 0 ends it.
  chrome_cmd_editor_light_exposure = 1100,
  chrome_cmd_editor_light_contrast = 1101,
  chrome_cmd_editor_light_saturation = 1102,
  chrome_cmd_editor_light_temperature = 1103,
  chrome_cmd_editor_light_tint = 1104,
  chrome_cmd_editor_light_drag = 1105,
  // Its sound (slice 3): volume (0..2), fade in and fade out (ms); a drag is
  // chrome_cmd_editor_light_drag's too.
  chrome_cmd_editor_sound_volume = 1106,
  chrome_cmd_editor_sound_fade_in = 1107,
  chrome_cmd_editor_sound_fade_out = 1108,
  // docs/plans/edit-refresh.md S8: the Faces panel's controls (IslandHost.Faces.cs),
  // arg = shell::pack_faces_op (op x 100000 + (face + 1) x 100 + (action + 1)).
  chrome_cmd_faces = 1109,
  // docs/plans/desktop-client.md: a pairing worked or a server was forgotten in
  // the tree (IslandHost.Remote.cs); native pins the new server with the
  // folders and drops the pins of servers gone (mv_remote_pair_state_json, mv_remote_servers_json).
  chrome_cmd_remote_changed = 1110,
  // Open > Home (owner 2026-11-18): back to the welcome card, nothing open.
  chrome_cmd_go_home = 1111,
  // docs/design/16 "Folder navigation": one click on a folder tile selects it
  // (arg: the tile's index, -1 the images); two open it (open_subfolder).
  chrome_cmd_folder_cursor = 1112,
  // Issue #813: the geotag sheet wrote or undid locations. Native pulls the
  // files it changed, with their stamps before and after, with take_parked_text
  // and refreshes what it cached for them.
  chrome_cmd_geotag_changed = 1113,
  // #604 "What this file reveals" (IslandHost.Privacy.cs): Remove one kind in
  // place (arg: meta::privacy_kind, -1 every removable one), and Save a copy
  // without these (meta::save_private_copy). Ids kept clear of 1113+ for other work.
  chrome_cmd_privacy_remove = 1140,
  chrome_cmd_privacy_copy = 1141,
};
static_assert(chrome_cmd_privacy_remove >= kCommandCount && chrome_cmd_privacy_copy >= kCommandCount);

// chrome_cmd_video_loop's argument. The C# side mirrors it.
enum class chrome_loop_action : std::int32_t {
  set_a = 0,  // remember the playhead as A
  set_b = 1,  // loop A..playhead (A and B are normalised by the player)
  clear = 2,
};

// chrome_cmd_editor_action's argument; 1-6 are mv_chrome_editor_edit's codes
// on the Mac bridge. The C# side mirrors it.
enum class chrome_editor_action : std::int32_t {
  split = 1,         // at the playhead
  remove = 2,        // the selected piece
  set_in = 3,        // cut everything before the playhead
  set_out = 4,       // cut everything after it
  undo = 5,
  redo = 6,
  toggle_play = 7,
  step_back = 8,     // a frame
  step_forward = 9,
  export_keyframe = 10,  // keep_ranges, cut on keyframes (instant)
  export_exact = 11,     // keep_ranges, re-encoded (frame-accurate)
  close = 12,        // asks first when the edit has not been exported
  show = 13,         // the viewer's "Editing in the Video Editor" card: raise the window
  mark_in = 14,      // I: marks, cuts nothing (the Mac bridge's codes too)
  mark_out = 15,     // O
  clear_marks = 16,  // X
  // The look (docs/plans/video-editor-look.md); the Mac bridge's codes too.
  turn_left = 17,
  turn_right = 18,
  mirror_h = 19,     // left to right
  mirror_v = 20,     // upside down
  crop_original = 21,  // 21-26: original, 16:9, 9:16, 1:1, 4:3, 4:5
  crop_16_9 = 22,
  crop_9_16 = 23,
  crop_1_1 = 24,
  crop_4_3 = 25,
  crop_4_5 = 26,
  save_frame = 27,   // the frame at the playhead as a JPEG, with the look
  auto_light = 28,   // auto tone on the frame at the playhead (exposure, contrast)
  reset_light = 29,  // every light and colour slider back to 0
  toggle_mute = 30,  // the edit's sound off / on
  speed_half = 31,   // the edit at 0.5x, 1x, 2x (slice 4)
  speed_normal = 32,
  speed_double = 33,
};

// chrome_cmd_edit_action's argument. The C# side mirrors it.
enum class chrome_edit_action : std::int32_t {
  cancel_crop = 0,   // the Crop pane's Cancel: drop the draft
  original_off = 1,  // the strip's Original toggle
  original_on = 2,
  save_copy = 3,     // applies a crop draft, then the PR 10 export dialog
  enhance = 4,       // slice 5: Enhance's sheet for the photo, with the edit in its copy
  restyle = 5,       // the wand menu: Enhance's sheet, started on Restyle with words
  // docs/plans/edit-refresh.md S2: the Enhance tab's Remove card and the
  // wand's Remove row: the Remove brush on (Adjust shows its Remove section).
  arm_brush = 6,
  arm_red_eye = 7,   // the rail's Red-eye: Adjust, with the red-eye picker on
  show_enhance = 8,  // the rail's Faces, the flyout's last row: the Enhance tab
  // docs/plans/edit-refresh.md S5 (owner call B): Enhance's docked panel
  // (place "edit") on a tool, under its card on the Enhance tab; the sheet
  // when the Enhance installed has no docked panel.
  enhance_remove = 9,
  enhance_restyle = 10,
  enhance_detail = 11,
  enhance_extend = 12,
  // The docked panel's result row: Show (Edit closes) and Keep editing (Edit
  // stays on the Enhance tab). Native pulls the new file's path with
  // take_tree_path, as for chrome_cmd_open_path.
  enhance_result_show = 13,
  enhance_result_keep = 14,
  // docs/plans/edit-refresh.md S10: the Faces card's and the flyout's Restore
  // faces: Enhance's docked panel on Restore faces (its tool "faces"), else its
  // sheet started on Restore faces (its "faces" command).
  restore_faces = 15,
  // One-click Enhance (docs/design/29 "One click"): the cards' run node as the
  // chrome read it, parked as a tree path "<state>\t<id>\t<result>"
  // (shell/enhance_run.h parse_enhance_run): the glow, the tool bar's band,
  // the result opened once.
  enhance_run = 16,
};

static_assert(chrome_cmd_popup >= kCommandCount);
static_assert(chrome_cmd_adjust_curve >= kCommandCount && chrome_cmd_adjust_param >= kCommandCount &&
              chrome_cmd_adjust_prompt >= kCommandCount && chrome_cmd_adjust_brush >= kCommandCount);
static_assert(chrome_cmd_edit_strip_height >= kCommandCount && chrome_cmd_pane_edge_state >= kCommandCount &&
              chrome_cmd_inspector_min >= kCommandCount);

// Which flyout ShowPopup opens (0 closes whatever is up). The C# side mirrors it.
enum class chrome_popup : std::int32_t {
  close = 0,
  help = 1,
  palette = 2,  // unused; keep the value so go_to / find / settings stay put
  go_to = 3,
  find = 4,
  settings = 5,
  export_image = 6,  // PR 10; mode_mask carries the last packed choice to preselect
  clip_tools = 7,    // PR 14; mode_mask carries clip flags (trim_state.h kClipFlag*)
  rename = 8,        // issue #210; mode_mask carries the folder index of the stop to rename
};
// chrome_popup::settings's mode_mask: bring Settings → Phone access into view
// (docs/plans/self-hosted.md "Tray": the host's Open Phone access settings row).
// IslandHost.Settings.cs mirrors it.
inline constexpr std::int32_t kSettingsRevealPhone = 1;

struct chrome_popup_args {
  std::int32_t kind;       // chrome_popup
  std::int32_t mode_mask;  // `?` lists the bindings live in these modes
};

static_assert(sizeof(chrome_popup_args) == 8, "keep in sync with ChromePopupArgs");

// File search (docs/design/16 "File search", 2026-09-28): find by name over the
// gallery, base app, no index. The island answers whether it took the key;
// if not, native does what it did without it. Mirrored by
// IslandHost.FileSearch.cs (entry GallerySearch).
enum class gallery_search_action : std::int32_t {
  open = 0,    // Ctrl+F without the Local search command: see gallery_search_answer
  escape = 1,  // Esc while a text control has focus: clear the field, then close it
  step = 2,    // Left / Right (arg -1 / +1): walk the name filter's matches
  timeline = 3,  // #814: Ctrl+Shift+T without the pack loaded: it loads, All photos opens on attach
};
enum class gallery_search_answer : std::int32_t {
  took = 0,           // done: the field has the keyboard, or Local search's panel opens
  declined = 1,       // not taken (also: no chrome entry, nothing listed)
  needs_gallery = 2,  // open: show the gallery; the field opens once it is shown
};

struct chrome_table_args {
  std::uint64_t utf8;  // describe_commands() text, valid for the call only
  std::int32_t length;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_table_args) == 16, "keep in sync with ChromeTableArgs");

// Text in images: one still for Windows.Media.Ocr (IslandHost.TextRecognition.cs).
// The pixels are BGRA8, opaque, row stride width * 4; the island writes the
// words it read, UTF-8, one record per line (shell/text_in_image.h
// parse_word_records), into `out_utf8` and says how many bytes in
// `out_length`. Both buffers are valid for the call only. Back: 0 read (the
// text may be empty), 1 no OCR language for the user's profile, 2 no OCR on
// this system, anything else failed.
struct chrome_text_recognition_args {
  std::uint64_t pixels;
  std::int32_t width;
  std::int32_t height;
  std::uint64_t out_utf8;
  std::int32_t out_capacity;
  std::int32_t out_length;
};

static_assert(sizeof(chrome_text_recognition_args) == 32,
              "keep in sync with IslandHost.RecognizeText");

// Commands and island notifications share one id space (docs/design/16). These pin
// the values the island already sends; commands.h reserves the notifications.
static_assert(chrome_cmd_open == static_cast<int>(command_id::open));
static_assert(chrome_cmd_fit == static_cast<int>(command_id::fit));
static_assert(chrome_cmd_one_to_one == static_cast<int>(command_id::one_to_one));
static_assert(chrome_cmd_zoom_in == static_cast<int>(command_id::zoom_in));
static_assert(chrome_cmd_zoom_out == static_cast<int>(command_id::zoom_out));
static_assert(chrome_cmd_zoom_preset == static_cast<int>(command_id::zoom_preset));
static_assert(chrome_cmd_overlay == static_cast<int>(command_id::overlay));
static_assert(chrome_cmd_select_item == static_cast<int>(command_id::select_item));
static_assert(chrome_cmd_prev == static_cast<int>(command_id::prev));
static_assert(chrome_cmd_next == static_cast<int>(command_id::next));
static_assert(chrome_cmd_open_folder == static_cast<int>(command_id::open_folder));
static_assert(chrome_cmd_toggle_gallery == static_cast<int>(command_id::toggle_gallery));
static_assert(chrome_cmd_close_gallery == static_cast<int>(command_id::close_gallery));
static_assert(chrome_cmd_gallery_activate == static_cast<int>(command_id::gallery_activate));
static_assert(chrome_cmd_toggle_filmstrip == static_cast<int>(command_id::toggle_filmstrip));
// The panes' close buttons and the View menu send these keyed commands.
static_assert(static_cast<int>(command_id::folder_tree) == 78);
static_assert(static_cast<int>(command_id::metadata_pane) == 92);
static_assert(static_cast<int>(command_id::folder_up) == 115);
// PR 11: the adjust pane's close button and its sliders (arg = the value).
static_assert(static_cast<int>(command_id::adjust_pane) == 118);
static_assert(static_cast<int>(command_id::adjust_exposure) == 119);
static_assert(static_cast<int>(command_id::adjust_tint) == 123);
static_assert(static_cast<int>(command_id::adjust_reset) == 124);
static_assert(static_cast<int>(command_id::set_rating_0) == 127);
static_assert(static_cast<int>(command_id::set_rating_5) == 132);
static_assert(chrome_cmd_tree_open >= kCommandCount && chrome_cmd_set_sort >= kCommandCount);
static_assert(chrome_cmd_export >= kCommandCount);
static_assert(chrome_cmd_open_subfolder >= kCommandCount && chrome_cmd_gallery_columns >= kCommandCount);
static_assert(chrome_cmd_addon_state >= kCommandCount);
static_assert(chrome_cmd_open_path >= kCommandCount);
static_assert(chrome_cmd_meta_comment >= kCommandCount && chrome_cmd_meta_revert >= kCommandCount);
static_assert(chrome_cmd_clip_tool >= kCommandCount && chrome_cmd_clip_index >= kCommandCount);
// PR 13 / 14: the jobs pane's close button and the trim chips send these.
static_assert(static_cast<int>(command_id::trim_mode) == 134);
static_assert(static_cast<int>(command_id::trim_keyframe) == 139);
static_assert(static_cast<int>(command_id::trim_reencode) == 140);
static_assert(static_cast<int>(command_id::jobs_pane) == 143);
static_assert(static_cast<int>(command_id::clip_tools) == 144);
// Issue #220: the Open and View flyouts post these (IslandHost.FileMenu.cs).
static_assert(static_cast<int>(command_id::first) == 22 && static_cast<int>(command_id::last) == 23);
static_assert(static_cast<int>(command_id::toggle_mark) == 61);
static_assert(static_cast<int>(command_id::copy_to_pick) == 65 &&
              static_cast<int>(command_id::move_to_pick) == 67);
static_assert(static_cast<int>(command_id::delete_to_recycle_bin) == 68 &&
              static_cast<int>(command_id::slideshow_start) == 69);
static_assert(static_cast<int>(command_id::copy_path) == 147 &&
              static_cast<int>(command_id::copy_flattened) == 148 &&
              static_cast<int>(command_id::share) == 149);
// PR 29: the Edit workspace's buttons send these (the Mac bridge pins 150 too; PR 15 took 147-149).
static_assert(static_cast<int>(command_id::edit_workspace) == 150);
static_assert(static_cast<int>(command_id::rotate_ccw) == 96 && static_cast<int>(command_id::rotate_cw) == 97);
static_assert(static_cast<int>(command_id::flip_horizontal) == 98 &&
              static_cast<int>(command_id::flip_vertical) == 99);
static_assert(static_cast<int>(command_id::crop_mode) == 100 && static_cast<int>(command_id::crop_commit) == 101);
static_assert(static_cast<int>(command_id::undo_edit) == 113 && static_cast<int>(command_id::reset_edits) == 114);
static_assert(static_cast<int>(command_id::trim_in) == 135 && static_cast<int>(command_id::trim_out) == 136);
static_assert(static_cast<int>(command_id::trim_clear) == 137 && static_cast<int>(command_id::trim_preview) == 138);
static_assert(static_cast<int>(command_id::clip_split) == 145 &&
              static_cast<int>(command_id::trim_remove_middle) == 146);
static_assert(static_cast<int>(command_id::crop_aspect_set) == 155);
static_assert(static_cast<int>(command_id::crop_straighten_set) == 156);
// Keyed commands whose live key the island's menus and tooltips name (KeyOf).
static_assert(static_cast<int>(command_id::skim_back) == 34 &&
              static_cast<int>(command_id::skim_forward) == 35);
static_assert(static_cast<int>(command_id::zoom_200) == 39 && static_cast<int>(command_id::zoom_400) == 40);
static_assert(static_cast<int>(command_id::crop_aspect_cycle) == 151 &&
              static_cast<int>(command_id::crop_aspect_swap) == 152);
static_assert(static_cast<int>(command_id::show_original) == 153);
static_assert(static_cast<int>(command_id::search_open) == 157);
// Issue #206: View > Show's items (arg = io::kind_filter).
static_assert(static_cast<int>(command_id::kind_filter_set) == 174);
// Issue #614: the Open flyout's Print… (IslandHost.Command.Print).
static_assert(static_cast<int>(command_id::print) == 184);
// #832 S2: Clear out… (IslandHost.Command.ClearoutOpen).
static_assert(static_cast<int>(command_id::clearout_open) == 238);
// docs/plans/edit-refresh.md S1 / S2 (IslandHost.cs Command.PaneWider .. AutoEnhance); 212 is
// search_this_person (#642), appended first.
static_assert(static_cast<int>(command_id::pane_wider) == 213 &&
              static_cast<int>(command_id::pane_narrower) == 214 &&
              static_cast<int>(command_id::auto_enhance) == 215);
// docs/plans/edit-refresh.md S3 (IslandHost.cs Command.ToolSmaller .. ToolFaces).
static_assert(static_cast<int>(command_id::tool_smaller) == 216 && static_cast<int>(command_id::tool_bigger) == 217 &&
              static_cast<int>(command_id::tool_undo) == 218 && static_cast<int>(command_id::tool_redo) == 219 &&
              static_cast<int>(command_id::tool_clear) == 220 && static_cast<int>(command_id::tool_apply) == 221 &&
              static_cast<int>(command_id::tool_pan) == 222 && static_cast<int>(command_id::tool_pan_release) == 223 &&
              static_cast<int>(command_id::tool_brush) == 224 && static_cast<int>(command_id::tool_red_eye) == 225 &&
              static_cast<int>(command_id::tool_extend) == 226 && static_cast<int>(command_id::tool_faces) == 227);
static_assert(chrome_cmd_canvas_tool >= kCommandCount && chrome_cmd_tool_erase_set >= kCommandCount);
static_assert(chrome_cmd_faces >= kCommandCount && chrome_cmd_remote_changed >= kCommandCount &&
              chrome_cmd_go_home >= kCommandCount && chrome_cmd_folder_cursor >= kCommandCount);
static_assert(chrome_cmd_edit_tab >= kCommandCount && chrome_cmd_edit_action >= kCommandCount);
static_assert(chrome_cmd_meta_tags >= kCommandCount && chrome_cmd_meta_date >= kCommandCount);
static_assert(chrome_cmd_editor_seek >= kCommandCount && chrome_cmd_editor_action >= kCommandCount);
static_assert(chrome_cmd_drag_items >= kCommandCount && chrome_cmd_drag_ended >= kCommandCount);
static_assert(chrome_cmd_open_recent >= kCommandCount);
static_assert(chrome_cmd_editor_trim_grab >= kCommandCount && chrome_cmd_editor_trim_to >= kCommandCount);
static_assert(chrome_cmd_open_in_app >= kCommandCount);
static_assert(chrome_cmd_video_volume >= kCommandCount && chrome_cmd_video_loop >= kCommandCount);
static_assert(chrome_cmd_rename >= kCommandCount);
static_assert(chrome_cmd_gallery_range >= kCommandCount);
static_assert(chrome_cmd_geotag_changed >= kCommandCount);
static_assert(is_reserved_notification(chrome_cmd_set_settings));
static_assert(is_reserved_notification(chrome_cmd_folder_ready));
static_assert(is_reserved_notification(chrome_cmd_video_active));
static_assert(is_reserved_notification(chrome_cmd_set_rate));
static_assert(is_reserved_notification(chrome_cmd_focus_changed));

// The island's Command constants, hashed in declaration order. IslandHost.Probe
// computes the same over its own constants; a drift on either side fails
// tests/test_chrome_host.cpp instead of a menu item that runs the wrong thing.
[[nodiscard]] constexpr std::int32_t chrome_command_checksum() noexcept {
  constexpr int ids[] = {
      chrome_cmd_open, chrome_cmd_fit, chrome_cmd_one_to_one, chrome_cmd_zoom_in,
      chrome_cmd_zoom_out, chrome_cmd_zoom_preset, chrome_cmd_overlay, chrome_cmd_select_item,
      chrome_cmd_prev, chrome_cmd_next, chrome_cmd_open_folder, chrome_cmd_toggle_gallery,
      chrome_cmd_close_gallery, chrome_cmd_gallery_activate, chrome_cmd_set_settings,
      chrome_cmd_folder_ready, chrome_cmd_toggle_filmstrip, chrome_cmd_video_active,
      chrome_cmd_set_rate, chrome_cmd_focus_changed, chrome_cmd_popup, chrome_cmd_rebind,
      chrome_cmd_reset_keys, chrome_cmd_update_restart, chrome_cmd_tree_open,
      chrome_cmd_set_sort, chrome_cmd_export, chrome_cmd_open_subfolder, chrome_cmd_open_crumb,
      chrome_cmd_gallery_columns,
      chrome_cmd_addon_state, chrome_cmd_open_path, chrome_cmd_meta_comment,
      chrome_cmd_meta_revert, chrome_cmd_clip_tool, chrome_cmd_clip_index,
      chrome_cmd_edit_tab, chrome_cmd_edit_action, chrome_cmd_meta_tags, chrome_cmd_meta_date,
      chrome_cmd_editor_seek, chrome_cmd_editor_action,
      chrome_cmd_drag_items, chrome_cmd_drag_ended, chrome_cmd_open_recent,
      chrome_cmd_editor_trim_grab, chrome_cmd_editor_trim_to, chrome_cmd_open_in_app,
      chrome_cmd_video_volume, chrome_cmd_video_muted, chrome_cmd_video_track,
      chrome_cmd_video_loop, chrome_cmd_rename, chrome_cmd_gallery_range,
      chrome_cmd_edit_strip_height, chrome_cmd_pane_edge_state, chrome_cmd_inspector_min,
      chrome_cmd_canvas_tool, chrome_cmd_tool_size_set, chrome_cmd_tool_erase_set,
      chrome_cmd_faces, chrome_cmd_remote_changed, chrome_cmd_go_home, chrome_cmd_folder_cursor,
      chrome_cmd_geotag_changed};
  std::uint32_t h = 17;
  for (const int id : ids) h = h * 31u + static_cast<std::uint32_t>(id);
  return static_cast<std::int32_t>(h);
}

using chrome_command_fn = void (*)(void* context, int command, float arg);

// Blittable attach payload. Layout is asserted against the C# struct; a silent
// drift here is a function-pointer read as a HWND.
struct chrome_attach_args {
  std::uint64_t parent_hwnd;
  std::uint64_t context;
  std::uint64_t on_command;
  std::int32_t  client_width;
  std::int32_t  client_height;
  std::int32_t  dpi;
  std::int32_t  reserved;
};

static_assert(sizeof(chrome_attach_args) == 40, "keep in sync with ChromeAttachArgs");

struct chrome_resize_args {
  std::int32_t width;
  std::int32_t height;
  std::int32_t dpi;
  std::int32_t y;  // client-pixel top of the island (0 for the command bar)
};

static_assert(sizeof(chrome_resize_args) == 16, "keep in sync with ChromeResizeArgs");

struct chrome_filmstrip_args {
  std::uint64_t parent_hwnd;
  std::uint64_t context;
  std::uint64_t on_command;
  std::uint64_t session;  // borrowed mv_session_t
  std::int32_t  client_width;
  std::int32_t  client_height;
  std::int32_t  dpi;
  std::int32_t  reserved;
};

static_assert(sizeof(chrome_filmstrip_args) == 48, "keep in sync with ChromeFilmstripArgs");

// Show/hide plus the geometry for the state being entered. Native owns the
// layout maths for both states so the island never has to guess where
// "offscreen" is: hiding moves the bridge below the client area, which is the
// one place a stray child window cannot eat a click meant for the canvas.
struct chrome_show_args {
  std::int32_t visible;
  std::int32_t width;
  std::int32_t height;
  std::int32_t y;
};

static_assert(sizeof(chrome_show_args) == 16, "keep in sync with ChromeShowArgs");

// Issue #444: IslandHost.ShareMenu's header, followed by `bytes` of UTF-8 JSON.
struct chrome_share_args {
  std::int64_t hwnd;
  std::int32_t target;  // shell::share_target
  std::int32_t from;    // shell::share_from
  std::int32_t bytes;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_share_args) == 24, "keep in sync with IslandHost.ShareMenu");

// PR 9 panes. Native owns the geometry: x/y/width/height are client pixels, and a
// hidden pane is parked below the client area (the gallery's rule).
struct chrome_panel_args {
  std::int32_t visible;
  std::int32_t x;
  std::int32_t y;
  std::int32_t width;
  std::int32_t height;
  std::int32_t focus;  // non-zero: move keyboard focus into the pane (I, Ctrl+Shift+E)
};

static_assert(sizeof(chrome_panel_args) == 24, "keep in sync with ChromePanelArgs");

// Issue #429: what the page sidebar lists. `count` 0 when there is nothing to
// list; `current` the page on screen (0-based); `stop` changes whenever the
// document does, so two documents of the same length are told apart.
struct chrome_page_sidebar_args {
  std::int32_t count;
  std::int32_t current;
  std::int32_t stop;
};

static_assert(sizeof(chrome_page_sidebar_args) == 12, "keep in sync with ChromePageSidebarArgs");

// PR 13: trim mode on the transport's scrub bar (shell/trim_state.h). Times in
// ns on the player's timeline; -1 = unset. `cut_*` is what Path 1 will write
// (the keyframe-snapped range). Pointers are valid for the call only.
struct chrome_trim_args {
  std::int32_t armed;
  std::int32_t index_ready;
  std::int64_t duration_ns;
  std::int64_t in_ns;
  std::int64_t out_ns;
  std::int64_t cut_in_ns;
  std::int64_t cut_out_ns;
  std::uint64_t keyframes;  // const int64_t*
  std::int32_t keyframe_count;
  std::int32_t label_len;
  std::uint64_t label_utf8;  // trim_state::label()
  std::int32_t previewing;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_trim_args) == 80, "keep in sync with ChromeTrimArgs");

// The metadata pane's three tables (meta/tables.h), valid for the call only.
struct chrome_meta_args {
  std::uint64_t summary;
  std::uint64_t properties;
  std::uint64_t streams;
  std::int32_t summary_len;
  std::int32_t properties_len;
  std::int32_t streams_len;
  std::int32_t loading;
  // #290 (docs/design/06, 14): the record's provenance and position as numbers,
  // for the map (#344) and the AI badge (#345). The summary table already
  // carries the "Made with" row; these are the same facts, not re-derived.
  double where_lat;           // valid when facts & kMetaFactWhere
  double where_lon;
  double where_altitude_m;    // valid when facts & kMetaFactAltitude
  std::uint64_t made_with;    // UTF-8 summary.made_with, valid for the call only
  std::int32_t made_with_len;
  std::int32_t facts;         // kMetaFact*
  // The summary's header (owner, 2026-12-22): UTF-8 shell::pane_file_name of the
  // item the record describes, valid for the call only; empty with no record and
  // for an unsaved clipboard image. On screen only, never logged.
  std::uint64_t file_name;
  std::int32_t file_name_len;
  std::int32_t reserved;
};

inline constexpr std::int32_t kMetaFactWhere = 1 << 0;
inline constexpr std::int32_t kMetaFactAltitude = 1 << 1;
inline constexpr std::int32_t kMetaFactAiGenerated = 1 << 2;
// #352: what the Summary's Location row may do (meta::location_rights_of).
inline constexpr std::int32_t kMetaFactLocationSet = 1 << 3;         // Edit can save a position
inline constexpr std::int32_t kMetaFactLocationClear = 1 << 4;       // a blank save can remove it
inline constexpr std::int32_t kMetaFactLocationInOriginal = 1 << 5;  // the original's own: never removed

static_assert(sizeof(chrome_meta_args) == 96, "keep in sync with ChromeMetaArgs");

// #345 (docs/design/06 "The AI badge"): the canvas's AI-generated badge, a small
// island of its own in the bottom-right (shell/ai_badge.h decides the text).
// Strings are UTF-8, valid for the call only. Hidden: the island is parked at
// x, y with no content.
struct chrome_ai_badge_args {
  std::int32_t visible;
  std::int32_t x;
  std::int32_t y;
  std::int32_t width;
  std::int32_t height;
  std::int32_t title_len;
  std::uint64_t title;     // "Made with ChatGPT"
  std::uint64_t evidence;  // "Content Credentials (C2PA): AI-generated (trainedAlgorithmicMedia)"
  std::int32_t evidence_len;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_ai_badge_args) == 48, "keep in sync with ChromeAiBadgeArgs");

// PR 12: what the pane's rating, comment and Revert show. A change still in the
// write queue already counts, so a key or a click shows at once.
struct chrome_meta_edit_args {
  std::uint64_t comment;     // UTF-8, valid for the call only
  std::int32_t comment_len;
  std::int32_t rating;       // -1 rejected, 0 none, 1..5
  std::int32_t flags;        // kMetaEdit*
  std::int32_t reserved;
};

static_assert(sizeof(chrome_meta_edit_args) == 24, "keep in sync with ChromeMetaEditArgs");

// PR 29 (docs/design/20): what the Edit workspace's strip, its Crop / Trim pane and
// the command bar's Edit button show -- the Mac bridge's mv_edit_view plus the
// item's name and the trim state. Pointers are valid for the call only.
struct chrome_edit_args {
  std::int32_t open;           // the workspace is up
  std::int32_t tab;            // shell::edit_tab
  std::int32_t subject;        // shell::edit_subject: 0 none, 1 still, 2 clip
  std::int32_t crop_active;    // a crop draft is on the canvas
  std::int32_t aspect;         // shell::crop_aspect
  std::int32_t portrait;       // the locked preset is portrait
  float straighten;            // degrees: the draft's angle, else the committed one
  std::int32_t edit_count;     // ops on the item's stack
  std::int32_t show_original;  // Y held, or the strip's Original toggle
  std::int32_t crop_width;     // what Apply would keep, in pixels (0 = not known yet)
  std::int32_t crop_height;
  std::int32_t trim_flags;     // kEditTrim*
  std::uint64_t name_utf8;     // the item's file name, display only
  std::uint64_t trim_label_utf8;  // trim_state::label() while armed
  std::int32_t name_len;
  std::int32_t trim_label_len;
  // A PDF or DOCX: nothing to edit; the bar offers "Open in <app>" instead.
  // open_apps: the apps' names, one a line, default first ("" until known).
  std::uint64_t open_apps_utf8;
  std::int32_t open_apps_len;
  std::int32_t document;
  // edit-adjust slice 5: the Enhance add-on is loaded; the strip offers Enhance….
  std::int32_t enhance;
  // The wand menu (adjust_pane.h kWand*): the Remove brush and what Enhance offers.
  std::int32_t wand;
  // docs/plans/edit-refresh.md S2: the header's chip (kEditChip*), and the
  // inspector folded to the rail (edit_workspace::collapsed).
  std::int32_t chips;
  std::int32_t collapsed;
  // docs/design/20 "Compare" (shell::compare_kind): 0 nothing to compare (no
  // edits), 1 the edits, 2 an Enhance result and the photo it was made from,
  // 3 a result whose photo is not beside it, 4 that photo being looked for.
  // Compare is enabled on 1 and 2; show_original is the split up or Y held.
  std::int32_t compare;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_edit_args) == 112, "keep in sync with IslandHost.Edit EditArgsSize");

// docs/plans/edit-refresh.md S2: what the Edit header's chip says about the item
// (the Mac bridge's mv_edit_view.chips too).
inline constexpr std::int32_t kEditChipLibrary = 1;  // a Photos-library item (the Mac only)
inline constexpr std::int32_t kEditChipCloud = 2;    // in the cloud: reading it downloads it

// docs/plans/edit-refresh.md S2: native to the island, a notification with one
// number (chrome_command ids used the other way; chrome_cmd_pane_edge_state).
struct chrome_notify_args {
  std::int32_t id;
  float value;
};

static_assert(sizeof(chrome_notify_args) == 8, "keep in sync with IslandHost.Notify");

// docs/plans/edit-refresh.md S3: the canvas tool's context bar, a capsule in the
// transport's island (a still has no transport) in the band the canvas leaves
// below the photo (shell/canvas_tool.h kToolBarBand). Field for field
// shell::tool_bar (main.cpp static_asserts it) and the Mac's mv_tool_bar_view.
struct chrome_tool_bar_args {
  std::int32_t visible;
  std::int32_t tool;     // shell::canvas_tool: 1 Remove brush, 2 red-eye, 3 white-balance picker, 5 Extend
  float size_px;         // the ring's diameter, DIP
  std::int32_t erase;    // the Paint / Erase toggle
  std::int32_t strokes;  // the brush's strokes
  std::int32_t spots;    // red-eye fixes on the photo
  std::int32_t can_apply;  // Remove / Find eyes can run
  std::int32_t busy;       // Find eyes is reading the photo
  std::int32_t progress_permille;
  std::int32_t extend_w;  // S6
  std::int32_t extend_h;
  std::int32_t full;      // the brush holds all it can
  std::int32_t can_redo;
  std::int32_t eyes;      // red-eye: eyes the AI pack found (People on)
  std::int32_t can_undo;  // S4a: a stroke or a Clear to undo
  std::int32_t extend_growth;  // S6: Extend's readout, the growth in permille
  std::int32_t extend_warn;    // S6: a side past the 25 % warning
  std::int32_t extend_preset;  // S6: the chip the frame is (0 Original .. 3 All round), -1 none
  std::int32_t extend_aspect;    // Extend's ratio held (shell::crop_aspect, 0 Free)
  std::int32_t extend_portrait;  // ... turned portrait
  std::int32_t extend_short;     // the frame falls short of it (the 50 % stop, Enhance's caps)
};

static_assert(sizeof(chrome_tool_bar_args) == 84, "keep in sync with IslandHost.ToolBar ToolBarArgsSize");

// docs/plans/edit-refresh.md S8: the Faces tool's panel in the Enhance tab
// (IslandHost.Faces.cs; the Mac's FacesPanelView), pushed with SetFacesPanel
// whenever shell::faces_tool's revision moves. The pointers live for the call
// only: the island copies what it keeps.
struct chrome_face_card_args {
  const std::uint8_t* rgba;  // thumb_w x thumb_h RGBA8 sRGB (null: none)
  const char* name;          // UTF-8, NUL-terminated; "" unnamed
  const char* source;        // "from 37 photos of Anna", "" none
  std::int64_t person;       // People's cluster, 0 none
  std::int32_t thumb_w;
  std::int32_t thumb_h;
  std::int32_t actions;  // bit per shell::face_action the face offers
  std::int32_t shut;     // the eyes look shut
};
static_assert(sizeof(chrome_face_card_args) == 48, "keep in sync with IslandHost.Faces FaceCardSize");

struct chrome_faces_args {
  const chrome_face_card_args* cards;
  std::int32_t count;
  std::int32_t armed;           // the Faces tool is armed on a still
  std::int32_t status;          // shell::faces_status
  std::int32_t chosen;          // bit i: face i chosen
  std::int32_t running;         // a fix is on the pool
  std::int32_t running_face;    // -1 the chosen faces
  std::int32_t running_action;  // shell::face_action, -1 Do all
  std::uint32_t revision;
};
static_assert(sizeof(chrome_faces_args) == 40, "keep in sync with IslandHost.Faces FacesArgsSize");

// The bar's geometry (ToolBarView.swift): 44 DIP high, at most 640 wide,
// centred on the canvas, 8 above the filmstrip or the bottom edge.
inline constexpr int kToolBarDip = 44;
inline constexpr int kToolBarMaxWidthDip = 640;
inline constexpr int kToolBarMarginDip = 8;

// PR 30 (docs/design/21): the Video Editor window. Its timeline is an island on the
// editor's own top-level window; the card that says where the picture went is
// an island on the viewer's. Native owns both rects, as for the panes.
struct chrome_editor_attach_args {
  std::uint64_t editor_hwnd;  // the Video Editor window
  std::uint64_t viewer_hwnd;  // the viewer's window, for the "away" card
};

static_assert(sizeof(chrome_editor_attach_args) == 16, "keep in sync with IslandHost.VideoEditor");

struct chrome_editor_layout_args {
  std::int32_t x;  // the timeline, in the editor's client pixels
  std::int32_t y;
  std::int32_t width;
  std::int32_t height;
  std::int32_t away_visible;  // the card, in the viewer's client pixels
  std::int32_t away_x;
  std::int32_t away_y;
  std::int32_t away_width;
  std::int32_t away_height;
  std::int32_t focus;  // non-zero: move keyboard focus into the timeline
};

static_assert(sizeof(chrome_editor_layout_args) == 40, "keep in sync with IslandHost.VideoEditor");

// What the timeline shows: the Mac bridge's mv_editor_view, plus the pieces and
// the name. `generation` bumps on every edit; between edits only the playhead
// and `playing` move. Pointers are valid for the call only.
struct chrome_editor_view_args {
  std::int32_t open;
  std::int32_t ready;          // the clip is probed; the strip may still be empty
  std::int64_t length_ns;      // the program
  std::int64_t playhead_ns;    // on the program
  std::int64_t source_ns;      // the clip
  std::int32_t playing;
  std::int32_t piece_count;
  std::int32_t selected;       // -1 none
  std::int32_t can_undo;
  std::int32_t can_redo;
  std::int32_t edited;         // anything cut: Export has something to write
  std::uint64_t generation;
  std::uint64_t pieces;        // const int64_t*: (in, out) source pairs, program order
  std::uint64_t name_utf8;
  std::int32_t name_len;
  std::int32_t frame_rate_milli;  // the clip's rate x 1000 (29970); 0 unknown
  std::int64_t mark_in_ns;        // the marked range on the program; -1 unset
  std::int64_t mark_out_ns;
  // The look: extra quarter turns, mirror (1 left-right, 2 upside down), crop
  // (chrome_editor_action crop_* - 21), whether Export on keyframes carries it.
  std::int32_t look_turns;
  std::int32_t look_mirror;
  std::int32_t look_crop;
  std::int32_t look_copyable;
  // Light and colour: exposure (EV), contrast, saturation, temperature, tint.
  float look_light[5];
  std::int32_t look_mute;       // sound (slice 3)
  float look_volume;            // 0..2
  std::int32_t look_fade_in_ms;
  std::int32_t look_fade_out_ms;
  float look_speed;             // 0.5, 1 or 2 (slice 4)
};

static_assert(sizeof(chrome_editor_view_args) == 160, "keep in sync with IslandHost.VideoEditor");

// One timeline thumbnail (edit/clip_strip.h strip_frame): RGBA8, sRGB.
struct chrome_editor_thumb {
  std::int64_t shown_ns;  // the frame's own source time
  std::int32_t width;
  std::int32_t height;
  std::uint64_t rgba;     // const uint8_t*, width * height * 4
};

static_assert(sizeof(chrome_editor_thumb) == 24, "keep in sync with IslandHost.VideoEditor");

// The strip and the waveform, pushed once per clip. Valid for the call only.
struct chrome_editor_strip_args {
  std::uint64_t thumbs;  // const chrome_editor_thumb*
  std::int32_t thumb_count;
  std::int32_t peak_count;
  std::uint64_t peaks;   // const float*, 0..1 across the source
};

static_assert(sizeof(chrome_editor_strip_args) == 24, "keep in sync with IslandHost.VideoEditor");

inline constexpr std::int32_t kEditTrimArmed = 1;
inline constexpr std::int32_t kEditTrimPreviewing = 2;
inline constexpr std::int32_t kEditTrimHasMarker = 4;

inline constexpr std::int32_t kMetaEditCanEdit = 1;    // an item is open
inline constexpr std::int32_t kMetaEditCanRevert = 2;  // a write to it landed this session
inline constexpr std::int32_t kMetaEditFocus = 4;      // Ctrl+I: the comment field takes the keyboard
inline constexpr std::int32_t kMetaEditDropDraft = 8;  // Esc: forget what was typed, show the file's

struct chrome_flags_args {
  std::int32_t flags;
  // PR 9: packed sort order, so Settings and View > Sort by show the truth.
  // Issue #206 / #207: bits 8-11 are the kind filter View > Show applied
  // (io::kind_filter), so its marker is native's choice too.
  std::int32_t sort;
};

static_assert(sizeof(chrome_flags_args) == 8, "keep in sync with ChromeFlagsArgs");

// Native owns the playback rate: the keyboard is the only router (docs/design/16), so
// the dropdown is a view of the rate rather than a second place it is decided.
// Same one-direction rule as the settings flags — the menu changes only after
// native has applied the change.
struct chrome_rate_args {
  float        rate;
  std::int32_t reserved;
};

static_assert(sizeof(chrome_rate_args) == 8, "keep in sync with ChromeRateArgs");

// Issue #214: the same rule for the More flyout's volume, mute and audio track.
struct chrome_audio_args {
  float        volume;  // 0..1
  std::int32_t muted;   // non-zero = muted
  std::int32_t track;   // audio track index
  std::int32_t reserved;
};

static_assert(sizeof(chrome_audio_args) == 16, "keep in sync with ChromeAudioArgs");

struct chrome_navigate_args {
  std::int32_t reverse;  // non-zero = Shift+Tab
  std::int32_t reserved;
};

// PR 26: breadcrumb trail + gallery folder-tile cursor. crumbs_utf8 is
// "name\tpath\n" lines, valid for the call only (same rule as the command table).
// query_bytes is -1 when folder-find is idle; 0 or more is the live query.
struct chrome_browse_args {
  std::int32_t folder_cursor;  // -1 = on images
  std::int32_t can_go_up;
  std::int32_t crumbs_bytes;
  std::int32_t query_bytes;
  std::uint64_t crumbs_utf8;
  std::uint64_t query_utf8;
};

static_assert(sizeof(chrome_browse_args) == 32, "keep in sync with ChromeBrowseArgs");

// #814 (docs/design/16 "Gallery"): the grid the arrow keys walk while the gallery
// draws date groups. Native owns both buffers (`capacity` int32 slots each); the
// island fills each shown position's listing index (file search narrows what is
// shown) and io::section_starts of the shown photos, and the columns it lays out.
// Mirrored by ChromeGalleryGridArgs (IslandHost.GalleryGroups.cs, entry GalleryGrid).
struct chrome_gallery_grid_args {
  std::int32_t capacity;     // in
  std::int32_t count;        // out: shown photos
  std::int32_t start_count;  // out: groups
  std::int32_t columns;      // out: tiles per row
  std::uint64_t items;       // int32_t*: listing index at each shown position
  std::uint64_t starts;      // int32_t*: where each group starts, in shown positions
};

static_assert(sizeof(chrome_gallery_grid_args) == 32, "keep in sync with ChromeGalleryGridArgs");

// What chrome_host::gallery_grid hands back: the shown photos and their groups.
struct gallery_grid_model {
  std::vector<std::int32_t> items;   // listing index at each shown position
  std::vector<std::size_t> starts;   // io::section_starts over those positions
  std::int32_t columns = 0;          // 0: the reported gallery_columns
};

using chrome_entry_fn = int (*)(void* arg, std::int32_t arg_size_in_bytes);

// DIP height of the command-bar strip. Physical pixels = this * dpi / 96.
inline constexpr int kChromeBarDip = 48;
// The Mac's strip height (FilmstripView.swift, issue #201).
inline constexpr int kFilmstripDip = 88;
// The transport bar. Issue #38 (docs/design/12 2026-09-26): it floats over the bottom
// of the video, centred and above the filmstrip, like the Mac's, and leaves
// after an idle interval while the clip plays (shell/transport_autohide.h). It
// no longer reserves canvas, so showing or hiding it never refits the video.
// 44 DIPs, the Mac's strip height (TransportView.swift, issue #195).
inline constexpr int kTransportDip = 44;
// The island reports the width it wants (chrome_cmd_transport_width): the Mac's
// 720 bar, wider only while trim's controls need it, and the scrubber flexes
// inside. This is only its width before the island has reported one.
inline constexpr int kTransportMaxWidthDip = 720;
inline constexpr int kTransportPadDip = 14;     // each side, between the bar's edge and its controls
inline constexpr int kTransportMarginDip = 10;  // above the filmstrip / bottom edge
inline constexpr int kTransportSideDip = 16;    // minimum gap to the window's sides

[[nodiscard]] inline int chrome_bar_height_px(std::uint32_t dpi) noexcept {
  if (dpi == 0) dpi = 96;
  return static_cast<int>((kChromeBarDip * static_cast<int>(dpi) + 48) / 96);
}

[[nodiscard]] inline int chrome_filmstrip_height_px(std::uint32_t dpi) noexcept {
  if (dpi == 0) dpi = 96;
  return static_cast<int>((kFilmstripDip * static_cast<int>(dpi) + 48) / 96);
}

[[nodiscard]] inline int chrome_transport_height_px(std::uint32_t dpi) noexcept {
  if (dpi == 0) dpi = 96;
  return static_cast<int>((kTransportDip * static_cast<int>(dpi) + 48) / 96);
}

// #345: the AI badge, the Mac's size (AIBadgeView.swift): a 44 x 20 DIP capsule,
// 16 DIP in from the right (or from a right-hand pane), 10 DIP above the
// filmstrip or the bottom edge, and above a clip's transport bar.
inline constexpr int kAiBadgeWidthDip = 44;
inline constexpr int kAiBadgeHeightDip = 20;
inline constexpr int kAiBadgeSideDip = 16;
inline constexpr int kAiBadgeGapDip = 8;  // above the transport bar

struct chrome_rect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

// Pure, for the host test. `bottom_px`: the filmstrip's height or 0; `right_px`:
// a right-hand pane's width or 0; `clip`: the transport bar is up.
[[nodiscard]] inline chrome_rect ai_badge_rect(int width, int height, int bottom_px, int right_px, bool clip,
                                               std::uint32_t dpi) noexcept {
  if (dpi == 0) dpi = 96;
  const auto px = [dpi](int dip) { return static_cast<int>((dip * static_cast<int>(dpi) + 48) / 96); };
  chrome_rect r;
  r.width = px(kAiBadgeWidthDip);
  r.height = px(kAiBadgeHeightDip);
  int above = bottom_px + px(kTransportMarginDip);
  if (clip) above += chrome_transport_height_px(dpi) + px(kAiBadgeGapDip);
  r.x = std::max(width - right_px - px(kAiBadgeSideDip) - r.width, 0);
  r.y = std::max(height - above - r.height, 0);
  return r;
}

// IslandWindow ids of the islands that classify as focus_kind::pane, past the
// focus kinds: metadata, folder tree (PR 9), adjust (PR 11), Edit workspace
// (PR 29), Jobs (PR 13). The C# side numbers them the same (IslandHost.cs).
// A pane missing here falls through to command_bar and the router runs viewer
// commands on keys meant for it (issue #213).
// docs/plans/edit-refresh.md S2: 11, the Edit workspace's icon rail.
inline constexpr std::int32_t kPaneIslandIds[] = {6, 7, 8, 9, 10, 11};
inline constexpr int kPaneIslandCount = static_cast<int>(std::size(kPaneIslandIds));

// classify_focus over explicit bridge windows. `islands` is indexed by
// focus_kind [command_bar .. transport] (index 0 unused); `panes` are the pane
// islands' roots. Split out so a host test can drive it with plain HWNDs.
[[nodiscard]] focus_kind classify_island_focus(HWND focus, HWND canvas, const HWND* islands,
                                               int island_count, const HWND* panes,
                                               int pane_count) noexcept;

class chrome_host {
 public:
  chrome_host() = default;
  ~chrome_host();

  chrome_host(const chrome_host&) = delete;
  chrome_host& operator=(const chrome_host&) = delete;

  // Finds MediaViewer.Chrome.dll beside this exe, starts the runtime, and
  // resolves the entry points. Safe to call when the dll is missing — returns
  // an error and leaves the host idle.
  [[nodiscard]] expected load() noexcept;

  // Issue #486: starts load() on its own thread, so the .NET runtime and the
  // entry points come up while the UI thread makes the session, the window and
  // waits for the render thread's device. load() (and every call below that
  // can run before it) joins it and returns its result. Call at most once,
  // before anything else on this object.
  void preload() noexcept;

  [[nodiscard]] bool loaded() const noexcept { return probe_ != nullptr; }
  [[nodiscard]] bool attached() const noexcept { return attached_; }

  // Returns the C# sizeof(ChromeAttachArgs) so a layout drift fails a test
  // rather than a window that never appears.
  [[nodiscard]] int probe() const noexcept;

  // The island's command-id checksum (chrome_command_checksum), or 0.
  [[nodiscard]] std::int32_t probe_commands() const noexcept;

  // Caches each island's bridge HWND. Call after the islands attach; it is one
  // managed hop per island, never per key.
  void refresh_island_windows() noexcept;

  // Which island holds `focus`. The canvas only when `focus` is the canvas
  // window itself: a flyout's popup, a null or a foreign HWND is an island.
  [[nodiscard]] focus_kind classify_focus(HWND focus, HWND canvas) const noexcept;

  // True when the cursor is over a visible island's bridge window. Cheap
  // (GetCursorPos + GetWindowRect); asked by a timer, never per mouse-move.
  [[nodiscard]] bool cursor_over_island() const noexcept;
  // The same, for the transport bar alone (issue #38: hovering it holds it up).
  [[nodiscard]] bool cursor_over_transport() const noexcept;

  // `parent` is the top-level canvas HWND. The island is MoveAndResize'd into
  // the 48 DIP strip so flyouts are siblings of the swapchain, not clipped by
  // a short child window.
  [[nodiscard]] expected attach(HWND parent, void* context, chrome_command_fn on_command,
                                int width, int height, std::uint32_t dpi) noexcept;

  void resize(int width, int height, std::uint32_t dpi) noexcept;

  // Fullscreen hides the command bar: move its bridge below the client area,
  // the same "offscreen" the other strips park in. resize() brings it back.
  void park_bar(int client_height) noexcept;

  [[nodiscard]] expected attach_filmstrip(HWND parent, void* context, chrome_command_fn on_command,
                                          void* session, int width, int height,
                                          std::uint32_t dpi) noexcept;
  void resize_filmstrip(int width, int client_height, std::uint32_t dpi) noexcept;
  [[nodiscard]] bool filmstrip_attached() const noexcept { return filmstrip_attached_; }

  // The strip stays attached when hidden: it owns the completion drain that
  // feeds both it and the gallery, so tearing it down to hide 88 DIP would
  // also stop the folder listening ([12](12-decision-log.md) 2026-09-07).
  void show_filmstrip(bool visible, int width, int client_height, std::uint32_t dpi) noexcept;
  [[nodiscard]] bool filmstrip_visible() const noexcept {
    return filmstrip_attached_ && filmstrip_visible_;
  }

  // Full-client thumbnail grid, below the command bar. Same island model as
  // the filmstrip — chrome over the swapchain, never a XAML canvas (rule 2).
  [[nodiscard]] expected attach_gallery(HWND parent, void* context, chrome_command_fn on_command,
                                        void* session, int width, int height,
                                        std::uint32_t dpi) noexcept;
  void resize_gallery(int width, int client_height, std::uint32_t dpi) noexcept;
  void show_gallery(bool visible, int width, int client_height, std::uint32_t dpi) noexcept;
  [[nodiscard]] bool gallery_attached() const noexcept { return gallery_attached_; }
  [[nodiscard]] bool gallery_visible() const noexcept {
    return gallery_attached_ && gallery_visible_;
  }

  // PR 9: the metadata pane (right) and folder tree (left), two islands that
  // float over the canvas and never inset it. Optional: an older chrome without
  // them still loads, and every call below is then a no-op.
  [[nodiscard]] expected attach_panels(HWND parent, void* context, chrome_command_fn on_command,
                                       void* session, int width, int height,
                                       std::uint32_t dpi) noexcept;
  [[nodiscard]] bool panels_attached() const noexcept { return panels_attached_; }
  void show_meta_pane(bool visible, int x, int y, int width, int height,
                      bool focus = false) noexcept;
  void show_folder_tree(bool visible, int x, int y, int width, int height,
                        bool focus = false) noexcept;
  [[nodiscard]] bool meta_pane_visible() const noexcept { return panels_attached_ && meta_visible_; }
  [[nodiscard]] bool folder_tree_visible() const noexcept { return panels_attached_ && tree_visible_; }
  // Issue #429: the page sidebar, a panel island on the left edge that does
  // inset the canvas (input.chrome_left_px). Optional like the panes: an older
  // chrome without it makes these no-ops and page_sidebar_supported() false.
  void show_page_sidebar(bool visible, int x, int y, int width, int height) noexcept;
  void set_page_sidebar(std::int32_t count, std::int32_t current, std::int32_t stop) noexcept;
  [[nodiscard]] bool page_sidebar_supported() const noexcept {
    return panels_attached_ && show_page_sidebar_ && set_page_sidebar_;
  }
  [[nodiscard]] bool page_sidebar_visible() const noexcept {
    return panels_attached_ && page_sidebar_visible_;
  }
  // #604: meta::privacy_table for the pane's record ("" while the pass runs or
  // when nothing is found); `copy_busy` greys Save a copy. Optional entry.
  void set_meta_privacy(const std::string& table, bool copy_busy) noexcept;
  // The record's tables, formatted once by the host; the pane re-renders from them.
  // #290: `facts` (null while loading) supplies made_with, ai_generated and where.
  void set_meta_data(bool loading, const std::string& summary, const std::string& properties,
                     const std::string& streams, const meta::summary* facts = nullptr,
                     std::int32_t extra_facts = 0,  // #352: kMetaFactLocation*
                     const std::string& file_name = {}) noexcept;
  void set_tree_root(const std::string& utf8_dir) noexcept;
  // The folder the user chose in the tree ("" if none pending).
  [[nodiscard]] std::string take_tree_path() noexcept;
  // The string the island parked for the last notification that carries one
  // (the tree, Import's open, PR 12's comment). False when nothing could be
  // read, which is not the same as an empty string: "" clears a comment.
  [[nodiscard]] bool take_parked_text(std::string& out) noexcept;
  // PR 12: the pane's rating / comment / Revert state (chrome_meta_edit_args).
  // #352: true when a kMetaEditDropDraft only closed an in-pane confirmation
  // (the Location remove): the pane keeps the keyboard, so Esc stops there.
  bool set_meta_edit(std::int32_t rating, const std::string& comment, std::int32_t flags) noexcept;
  // #345: the AI badge (chrome_ai_badge_args). Optional like the panes; a call
  // that changes nothing is not sent. Never touches the canvas or a present.
  void show_ai_badge(bool visible, const chrome_rect& at, const std::string& title,
                     const std::string& evidence) noexcept;
  [[nodiscard]] bool ai_badge_visible() const noexcept { return panels_attached_ && ai_badge_visible_; }

  // PR 11: the adjust pane, a third panel island on the right (it and the
  // metadata pane share that edge; the host shows one at a time). Optional
  // like the other panes: an older chrome without it makes these no-ops.
  void show_adjust_pane(bool visible, int x, int y, int width, int height,
                        bool focus = false) noexcept;
  [[nodiscard]] bool adjust_pane_visible() const noexcept {
    return panels_attached_ && adjust_visible_;
  }
  // Readiness, slider values, histogram and clipping (shell/adjust_pane.h),
  // as one blittable struct; the pane re-renders from it.
  // Shown with `focus`, the first slider takes the keyboard (Shift+A); the
  // island reports it as pane focus, so the arrows are the slider's and Esc
  // returns to the canvas, like the metadata pane.
  void set_adjust_view(const adjust_view& view) noexcept;

  // PR 13 / 14: the Jobs pane, a fourth panel island on the right edge (the
  // host shows one right pane at a time). The pane polls the clip job queue
  // through the ABI itself. Optional like the other panes.
  void show_jobs_pane(bool visible, int x, int y, int width, int height, bool focus = false) noexcept;
  [[nodiscard]] bool jobs_pane_visible() const noexcept { return panels_attached_ && jobs_visible_; }
  // PR 13: trim mode's markers, keyframe grid and label on the scrub bar.
  // Optional: an older chrome ignores it.
  void set_trim(const chrome_trim_args& args) noexcept;

  // PR 29 (docs/design/20): the Edit workspace, a fifth panel island at the top of
  // the right column: its strip, and under it the Crop or Trim pane (the
  // Colour / Info / Jobs tabs are the panes above, placed under the strip by
  // the host). Optional like the other panes.
  void show_edit_pane(bool visible, int x, int y, int width, int height, bool focus = false) noexcept;
  [[nodiscard]] bool edit_pane_visible() const noexcept { return panels_attached_ && edit_visible_; }
  // The strip, its pane and the command bar's Edit button read this. Pushed
  // whether or not the pane is up, so the button follows the item.
  void set_edit_view(const chrome_edit_args& args) noexcept;
  // docs/plans/edit-refresh.md S2: the workspace's 44 DIP icon rail, its own
  // island at the right edge (Crop, Adjust, Enhance, Info, the tools, Undo,
  // Compare, Done). It reads set_edit_view. Optional like the panes.
  void show_edit_rail(bool visible, int x, int y, int width, int height) noexcept;
  [[nodiscard]] bool edit_rail_visible() const noexcept { return panels_attached_ && rail_visible_; }
  // docs/plans/edit-refresh.md S3: the canvas tool's context bar, in the
  // transport's island while a tool is armed on a still. set_tool_bar
  // refreshes its content in place; show_tool_bar shows it at (x, y, w, h) or
  // parks it (visible 0). Optional (SetToolBar): an older chrome has no bar.
  void set_tool_bar(const chrome_tool_bar_args& args) noexcept;
  void show_tool_bar(const chrome_tool_bar_args& args, int x, int y, int width, int height,
                     int client_height) noexcept;
  [[nodiscard]] bool tool_bar_visible() const noexcept { return tool_bar_visible_; }
  // docs/plans/edit-refresh.md S8: the Faces panel's content (SetFacesPanel).
  // Optional: an older chrome shows the Enhance tab without it.
  void set_faces_panel(const chrome_faces_args& args) noexcept;
  // A notification to the islands (chrome_notify_args). Optional: an older
  // chrome ignores it.
  void notify(chrome_command id, float value) noexcept;

  // PR 30 (docs/design/21): the Video Editor window's islands -- its timeline, on the
  // editor's own window, and the card on the viewer's that says where the
  // picture went. Attached when the window opens, detached when it closes.
  // Optional: an older chrome without them fails attach_editor, and the host
  // then does not open the window.
  [[nodiscard]] bool attach_editor(HWND editor, HWND viewer) noexcept;
  void layout_editor(const chrome_editor_layout_args& args) noexcept;
  void set_editor_view(const chrome_editor_view_args& args) noexcept;
  void set_editor_strip(const chrome_editor_strip_args& args) noexcept;
  void detach_editor() noexcept;
  [[nodiscard]] bool editor_attached() const noexcept { return editor_attached_; }

  // The playback transport: a centred bar floating over the bottom of the
  // canvas, shown only while a clip is open. `filmstrip_px` is how much bottom
  // chrome is already spoken for, so the bar sits above the filmstrip.
  // park_transport() is issue #38's auto-hide: the bar keeps its content and
  // moves below the client area, so the canvas gets the pointer back and a
  // click there cannot press a button nobody can see.
  [[nodiscard]] expected attach_transport(HWND parent, void* context, chrome_command_fn on_command,
                                          void* session, int width, int height,
                                          std::uint32_t dpi) noexcept;
  void resize_transport(int width, int client_height, int filmstrip_px, std::uint32_t dpi) noexcept;
  void show_transport(bool visible, int width, int client_height, int filmstrip_px,
                      std::uint32_t dpi) noexcept;
  void park_transport(bool parked, int width, int client_height, int filmstrip_px,
                      std::uint32_t dpi) noexcept;
  // The row's natural width in DIPs (chrome_cmd_transport_width); 0 until the
  // island reports it, which falls back to kTransportMaxWidthDip. Returns
  // whether it changed, so the caller relays out only then.
  bool set_transport_content(int dip) noexcept;
  [[nodiscard]] bool transport_parked() const noexcept { return transport_parked_; }
  [[nodiscard]] bool transport_attached() const noexcept { return transport_attached_; }
  [[nodiscard]] bool transport_visible() const noexcept {
    return transport_attached_ && transport_visible_;
  }

  // Push the persisted toggles into the settings menu so the menu and the
  // keyboard cannot disagree about what is on.
  void apply_settings(std::int32_t flags, std::int32_t sort = 0) noexcept;
  // Issue #206: the kind filter every later apply_settings carries (bits 8-11
  // of its sort word). Set once the core has applied it; not saved.
  void set_kind_filter(std::int32_t filter) noexcept { kind_filter_ = filter & 15; }

  // Push the current playback rate into the command bar's speed dropdown.
  void apply_rate(float rate) noexcept;
  // Issue #214: push volume, mute and the audio track into the More flyout.
  // Optional entry point: a chrome without it ignores the call.
  void apply_audio(float volume, bool muted, std::uint32_t track) noexcept;

  // The command table for `?` (describe_commands). Once at attach.
  void set_command_table(const std::string& utf8) noexcept;
  // Milestone G: open the Import window (kind 0), or import `paths_json` now
  // with the last preset (kind 1, Ctrl+Shift+F7). Optional entry point: a
  // chrome without it ignores the call.
  void show_import(std::int32_t kind, const std::string& paths_json) noexcept;
  // docs/plans/albums.md (#819): the Collections sheet (IslandHost.Collections.cs), opened for
  // the view (kind 0), adding the selection to an album (1) or the folder on screen as an
  // album (2). `json` is {"paths":[the selection, for 1],"folder":"<the folder on screen on
  // this computer, or ''>"}. False when the chrome has no such entry or did not open it.
  [[nodiscard]] bool show_collections(std::int32_t kind, const std::string& json) noexcept;
  // Issue #813: open the geotag sheet on `json` ({"files": [...], "scope":
  // "12 marked"}). False when the chrome has no such entry.
  bool show_geotag(const std::string& json) noexcept;
  // Issue #444 (docs/design/16 "Share"): the one share command's files are
  // gathered. `target` and `from` are shell::share_target / share_from: the
  // menu (Driftwire, Windows Share) anchored where it was asked, or the entry
  // picked from a right-click Share submenu. `files_json` is
  // {"files": [...stops with pair halves...], "media": [...system sheet's...]}.
  // False when the chrome cannot share.
  bool share_menu(HWND window, std::int32_t target, std::int32_t from, const std::string& files_json) noexcept;
  // Text in images: the island's Windows.Media.Ocr entry
  // (chrome_text_recognition_args). It runs the recognition synchronously on
  // the thread that calls it, so only a worker calls it: the UI thread reads
  // the pointer here and hands it to the job. Null without a chrome or on a
  // chrome without the entry.
  [[nodiscard]] chrome_entry_fn text_recognition_entry() const noexcept {
    return attached_ ? recognize_text_ : nullptr;
  }
  // Milestone H: an add-on command by family (commands.h addon_family; 2 is
  // the AI pack, kinds 0 search / 1 similar / 2 next match / 3 previous
  // match). `json` is what is on screen. True when the add-on ran it; false
  // when there is no such entry, no add-on, or nothing to do.
  [[nodiscard]] bool show_addon(std::int32_t family, std::int32_t kind,
                                const std::string& json) noexcept;
  // docs/design/25 (2026-10-03): a command an add-on's manifest contributed
  // (commands.h addon_command_row), with the payload its row asked for as
  // JSON. The chrome hands it to the add-on's chrome. False when there is
  // no such entry or the add-on declined.
  [[nodiscard]] bool run_addon_command(const std::string& addon, const std::string& id,
                                       const std::string& json) noexcept;
  // #452: an add-on's screen, opened or brought forward (the notification-area
  // icon's Open <screen>). none when the chrome has no such entry. A
  // settings-place screen is no window (docs/plans/vpn-addon.md): the chrome
  // wants its add-on's page and answers settings_page; the host opens Settings.
  enum class addon_screen_opened { none, window, settings_page };
  [[nodiscard]] addon_screen_opened open_addon_screen(const std::string& addon, const std::string& screen) noexcept;
  // docs/design/25: an add-on package (*.mvaddon) handed to the app. The chrome
  // shows what it is in Settings and asks; nothing is installed without the
  // answer. False when the chrome has no such entry.
  [[nodiscard]] bool offer_addon(const std::string& path_utf8) noexcept;
  // docs/design/25, issue #402: a right-click on the canvas at (x, y), client
  // pixels of the main window. The chrome shows the add-ons' context-menu
  // entries for the file on screen, as its gallery tile lists them. False when
  // it showed nothing (no entry, no file, or no such entry point).
  [[nodiscard]] bool show_canvas_menu(std::int32_t x, std::int32_t y) noexcept;

  // Drag-out. The answer to chrome_cmd_drag_items: the files to drag, one
  // UTF-8 path per line (empty: drag the cell alone). `own_drag` tells the
  // islands one of our drags is in flight (true with the answer, and around
  // the canvas's own drag), so they refuse to take it back; false when it ends.
  void set_drag_paths(const std::string& utf8_lines, bool own_drag) noexcept;
  // Open > Recent folders: "label\tpath\n" lines, most recent first. Pushed
  // at attach and whenever the list changes.
  void set_recent_folders(const std::string& utf8_lines) noexcept;
  // docs/design/25 PR 56: what applying a key layout did, for Settings to say
  // (shell/keymap.h keymap_report_json: {"changed","displaced","skipped"}).
  // Answered inside chrome_cmd_apply_keymap. Optional: an older chrome lacks it.
  void set_keymap_report(const std::string& json) noexcept;
  // The "Press T" filmstrip hint card (shell/filmstrip_hint.h): shows `utf8`
  // in the bottom-right card for a few seconds, or hides it when empty.
  void show_hint(const std::string& utf8) noexcept;

  // Opens a flyout on the command bar, or closes any (chrome_popup::close).
  void show_popup(chrome_popup kind, std::int32_t mode_mask) noexcept;
  // PR 10 export dialog (a flyout like `?`), preselecting `last_choice`
  // (pack_export). Confirming posts chrome_cmd_export.
  void show_export_dialog(std::int32_t last_choice) noexcept {
    show_popup(chrome_popup::export_image, last_choice);
  }
  void navigate_gallery(std::int32_t direction, std::int32_t index) noexcept;
  // File search. Optional entry: a chrome without it declines everything,
  // and every caller falls back to its old behaviour.
  [[nodiscard]] gallery_search_answer gallery_search(gallery_search_action action,
                                                     std::int32_t arg = 0) noexcept;
  void scale_gallery(std::int32_t direction, std::int32_t index) noexcept;
  // #814: the date-grouped grid on screen, for the arrow keys (io::step_row). False
  // when no groups are drawn, or with a chrome without the entry: the keys keep the
  // uniform grid's arithmetic. `capacity` bounds both buffers (the listing's count).
  [[nodiscard]] bool gallery_grid(gallery_grid_model& out, std::uint32_t capacity) noexcept;
  // `moves`: bit 0 Up, bit 1 Back, bit 2 Forward.
  void apply_browse(std::int32_t folder_cursor, std::int32_t moves, const std::string& crumbs,
                    bool finding = false, const std::string& query = {}) noexcept;

  // True when the island consumed the message (do not Translate/Dispatch).
  [[nodiscard]] bool pre_translate(MSG* msg) noexcept;

  // Tab / Shift+Tab into the island. True if the island took focus.
  [[nodiscard]] bool navigate_focus(bool reverse) noexcept;

  // PR 8 updater. Hands the restart arguments (NUL-separated UTF-16) to the
  // managed updater, which arms Update.exe off the UI thread and then posts
  // chrome_cmd_update_restart(1). False if the entry is missing.
  bool request_update_restart(const std::wstring& args_blob) noexcept;

  // After the message loop (window gone): a staged update is applied once this
  // process exits. No restart. No-op in a dev build.
  void updater_exit() noexcept;

  void detach() noexcept;

  // Process exit only, after detach(): disposes the XAML runtime for this
  // thread (WindowsXamlManager, then the dispatcher queue). The chrome cannot
  // attach again in this process afterwards.
  void shutdown_for_exit() noexcept;

 private:
  [[nodiscard]] bool resolve_paths() noexcept;
  [[nodiscard]] bool load_hostfxr() noexcept;
  [[nodiscard]] bool load_runtime() noexcept;
  [[nodiscard]] chrome_entry_fn get_entry(const wchar_t* method) noexcept;
  [[nodiscard]] expected load_now() noexcept;
  void join_preload() noexcept;

  std::thread preload_thread_;
  status preload_error_ = status::ok;

  HMODULE hostfxr_ = nullptr;
  void* context_ = nullptr;  // hostfxr_handle
  using load_assembly_fn = int (*)(const wchar_t*, const wchar_t*, const wchar_t*, const wchar_t*,
                                   void*, void**);
  load_assembly_fn load_fn_ = nullptr;
  chrome_entry_fn probe_ = nullptr;
  chrome_entry_fn attach_ = nullptr;
  chrome_entry_fn resize_ = nullptr;
  chrome_entry_fn detach_ = nullptr;
  chrome_entry_fn navigate_ = nullptr;
  chrome_entry_fn attach_filmstrip_ = nullptr;
  chrome_entry_fn resize_filmstrip_ = nullptr;
  chrome_entry_fn detach_filmstrip_ = nullptr;
  chrome_entry_fn show_filmstrip_ = nullptr;
  chrome_entry_fn attach_gallery_ = nullptr;
  chrome_entry_fn resize_gallery_ = nullptr;
  chrome_entry_fn show_gallery_ = nullptr;
  chrome_entry_fn detach_gallery_ = nullptr;
  chrome_entry_fn attach_transport_ = nullptr;
  chrome_entry_fn resize_transport_ = nullptr;
  chrome_entry_fn show_transport_ = nullptr;
  chrome_entry_fn detach_transport_ = nullptr;
  chrome_entry_fn apply_settings_ = nullptr;
  std::int32_t kind_filter_ = 0;
  chrome_entry_fn apply_rate_ = nullptr;
  chrome_entry_fn apply_audio_ = nullptr;
  chrome_entry_fn set_command_table_ = nullptr;
  chrome_entry_fn show_import_ = nullptr;
  chrome_entry_fn show_collections_ = nullptr;  // optional: the Collections sheet
  chrome_entry_fn show_geotag_ = nullptr;
  chrome_entry_fn share_menu_ = nullptr;
  chrome_entry_fn recognize_text_ = nullptr;  // text in images, optional
  chrome_entry_fn show_addon_ = nullptr;  // Milestone H
  chrome_entry_fn offer_addon_ = nullptr;  // docs/design/25, optional
  chrome_entry_fn show_canvas_menu_ = nullptr;  // issue #402, optional
  chrome_entry_fn run_addon_command_ = nullptr;  // docs/design/25, optional
  chrome_entry_fn open_addon_screen_ = nullptr;  // #452, optional
  chrome_entry_fn set_drag_paths_ = nullptr;
  chrome_entry_fn set_recent_folders_ = nullptr;
  chrome_entry_fn set_keymap_report_ = nullptr;  // PR 56, optional
  chrome_entry_fn show_hint_ = nullptr;  // optional: the filmstrip hint card
  chrome_entry_fn show_popup_ = nullptr;
  chrome_entry_fn attach_panels_ = nullptr;
  chrome_entry_fn detach_panels_ = nullptr;
  chrome_entry_fn show_meta_pane_ = nullptr;
  chrome_entry_fn show_folder_tree_ = nullptr;
  chrome_entry_fn show_page_sidebar_ = nullptr;  // issue #429, optional
  chrome_entry_fn set_page_sidebar_ = nullptr;
  bool page_sidebar_visible_ = false;
  chrome_page_sidebar_args page_sidebar_sent_{-1, -1, -1};
  chrome_entry_fn set_meta_data_ = nullptr;
  chrome_entry_fn set_meta_privacy_ = nullptr;  // #604, optional
  chrome_entry_fn set_tree_root_ = nullptr;
  chrome_entry_fn take_tree_path_ = nullptr;
  chrome_entry_fn show_adjust_pane_ = nullptr;
  chrome_entry_fn set_adjust_view_ = nullptr;
  chrome_entry_fn set_meta_edit_ = nullptr;
  chrome_entry_fn show_ai_badge_ = nullptr;  // #345, optional
  bool ai_badge_visible_ = false;
  bool ai_badge_sent_ = false;
  chrome_rect ai_badge_at_{};
  std::string ai_badge_title_;
  std::string ai_badge_evidence_;
  chrome_entry_fn show_jobs_pane_ = nullptr;  // PR 13 / 14
  chrome_entry_fn set_trim_ = nullptr;        // PR 13
  chrome_entry_fn show_edit_pane_ = nullptr;  // PR 29
  chrome_entry_fn set_edit_view_ = nullptr;   // PR 29
  chrome_entry_fn show_edit_rail_ = nullptr;  // docs/plans/edit-refresh.md S2
  chrome_entry_fn notify_ = nullptr;          // S2
  chrome_entry_fn set_tool_bar_ = nullptr;    // S3
  chrome_entry_fn set_faces_panel_ = nullptr; // S8
  chrome_entry_fn attach_editor_ = nullptr;   // PR 30
  chrome_entry_fn layout_editor_ = nullptr;
  chrome_entry_fn set_editor_view_ = nullptr;
  chrome_entry_fn set_editor_strip_ = nullptr;
  chrome_entry_fn detach_editor_ = nullptr;
  bool editor_attached_ = false;
  chrome_entry_fn navigate_gallery_ = nullptr;
  chrome_entry_fn gallery_search_ = nullptr;  // optional: file search
  chrome_entry_fn gallery_grid_ = nullptr;    // optional: #814 date groups
  chrome_entry_fn scale_gallery_ = nullptr;
  chrome_entry_fn apply_browse_ = nullptr;
  chrome_entry_fn update_restart_ = nullptr;
  chrome_entry_fn updater_exit_ = nullptr;
  bool transport_attached_ = false;
  bool transport_visible_ = false;
  bool transport_parked_ = false;  // issue #38: auto-hidden, content kept
  int transport_content_dip_ = 0;  // 0: not reported yet
  bool filmstrip_attached_ = false;
  bool filmstrip_visible_ = false;
  bool gallery_attached_ = false;
  bool gallery_visible_ = false;
  bool panels_attached_ = false;
  bool meta_visible_ = false;
  bool tree_visible_ = false;
  bool adjust_visible_ = false;
  bool jobs_visible_ = false;
  bool edit_visible_ = false;
  bool rail_visible_ = false;  // S2
  bool tool_bar_visible_ = false;  // S3: the transport's island holds the tool bar
  chrome_entry_fn island_window_ = nullptr;
  chrome_entry_fn begin_detach_ = nullptr;  // unhooks static XAML events first
  chrome_entry_fn shutdown_for_exit_ = nullptr;
  // Indexed by focus_kind: [command_bar .. transport]. Refreshed after attach.
  HWND island_hwnds_[static_cast<int>(focus_kind::transport) + 1]{};
  HWND pane_hwnds_[kPaneIslandCount]{};  // in kPaneIslandIds order
  using pre_translate_fn = BOOL(WINAPI*)(const MSG*);
  pre_translate_fn pre_translate_ = nullptr;
  bool attached_ = false;
  wchar_t chrome_dir_[MAX_PATH]{};
  wchar_t chrome_dll_[MAX_PATH]{};
  wchar_t runtime_config_[MAX_PATH]{};
  wchar_t hostfxr_path_[MAX_PATH]{};
  wchar_t dotnet_root_[MAX_PATH]{};
};

}  // namespace mv::shell
