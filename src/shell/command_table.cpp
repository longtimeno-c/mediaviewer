// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The default map (docs/design/16-commands.md "Default map"). FastStone / IrfanView
// muscle memory. Later slices add rows here; they do not grow a second router.
#include "shell/commands.h"

#include "core/json.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <vector>

namespace mv::shell {
namespace {

using enum command_id;
using enum repeat_policy;

constexpr mode_mask kViewing = kBrowse | kVideo | kIsland | kGallery;  // not slideshow
constexpr mode_mask kImageZoom = kBrowse | kVideo | kIsland;
// mode::loupe layers over browse / video: the router falls back to them for any
// key without a kLoupe row, so only the arrows and Z / \ are bound there.
constexpr mode_mask kWalk = kBrowse | kVideo | kSlideshow;  // arrows: island traverses itself

constexpr binding row(key k, std::uint8_t mods, mode_mask modes, repeat_policy policy,
                      command_id command, command_id hold = none,
                      command_id release = none) noexcept {
  return binding{k, mods, modes, policy, command, hold, release};
}

constexpr key C(char c) noexcept { return char_key(c); }

// Crop mode (PR 10) owns its keys: walking the folder mid-crop would throw
// the crop away, so A/D stop there; Esc, `?`, F3, fullscreen still work.
constexpr mode_mask kNotCrop = kAllModes & static_cast<mode_mask>(~kCrop);
// #832 S2: the Clear-out review walks its own list and opens nothing else over
// it (key_router's blocked_in_review refuses the rows that remain, too).
constexpr mode_mask kNotCropOrReview = kNotCrop & static_cast<mode_mask>(~kReview);

constexpr binding kBindings[] = {
    // Browse. A/D walk the folder in every mode, including on a clip and with
    // the filmstrip focused (the strip only handles its own arrows).
    row(key::left, mod_none, kWalk, repeat, prev),
    row(key::right, mod_none, kWalk, repeat, next),
    row(C('A'), mod_none, kNotCropOrReview, repeat, prev),
    row(C('D'), mod_none, kNotCropOrReview, repeat, next),
    row(key::backspace, mod_none, kWalk, repeat, prev),
    // Space is next on a still, play/pause on a clip or animation, pause in a
    // slideshow. It is never the lab sweep.
    row(key::space, mod_none, kBrowse, repeat, next),
    row(key::space, mod_none, kVideo, edge, play_pause),
    row(key::space, mod_none, kSlideshow, edge, slideshow_pause),
    row(key::home, mod_none, kWalk, edge, first),
    row(key::end, mod_none, kWalk, edge, last),
    row(key::page_up, mod_none, kWalk, repeat, skip_back),
    row(key::page_down, mod_none, kWalk, repeat, skip_forward),
    // Esc walks out (key_router's resolve_back): ... gallery, fullscreen, the
    // canvas, and last a result list's "Back to folder" (Milestone H).
    row(key::escape, mod_none, kAllModes, edge, back),
    row(key::f5, mod_none, kBrowse | kVideo, edge, slideshow_start),
    row(C('F'), mod_none, kAllModes, edge, fullscreen),
    row(key::f11, mod_none, kAllModes, edge, fullscreen),
    row(key::enter, mod_none, kGallery, edge, gallery_open_selected),
    row(C('W'), mod_none, kGallery, repeat, gallery_up),
    row(C('S'), mod_none, kGallery, repeat, gallery_down),
    row(key::up, mod_none, kGallery, repeat, gallery_up),
    row(key::down, mod_none, kGallery, repeat, gallery_down),
    row(key::left, mod_none, kGallery, repeat, prev),
    row(key::right, mod_none, kGallery, repeat, next),
    row(C('O'), mod_ctrl, kNotCropOrReview, edge, open),
    row(C('O'), mod_ctrl | mod_shift, kNotCropOrReview, edge, open_folder),
    row(C('E'), mod_ctrl, kAllModes, edge, reveal_in_explorer),
    row(C('W'), mod_ctrl, kAllModes, edge, close_window),
    row(C('N'), mod_ctrl, kAllModes, edge, new_window),

    // View. Number row is zoom; ratings never take these keys.
    row(C('0'), mod_none, kViewing, edge, fit),
    row(C('1'), mod_none, kViewing, edge, one_to_one),
    row(C('2'), mod_none, kViewing, edge, zoom_200),
    row(C('3'), mod_none, kViewing, edge, zoom_400),
    row(C('4'), mod_none, kViewing, edge, fill),
    row(C('0'), mod_ctrl, kViewing, edge, reset_view),
    row(C('+'), mod_none, kImageZoom, repeat, zoom_in),
    row(C('='), mod_none, kImageZoom, repeat, zoom_in),  // the unshifted +/= key
    row(C('-'), mod_none, kImageZoom, repeat, zoom_out),
    // docs/design/16 Browse: when zoomed ↑ ↓ pan and ← → still navigate; Shift+arrows
    // pan in all four directions.
    row(key::up, mod_none, kBrowse | kVideo, repeat, pan_up),
    row(key::down, mod_none, kBrowse | kVideo, repeat, pan_down),
    row(key::up, mod_shift, kBrowse | kVideo, repeat, pan_up),
    row(key::down, mod_shift, kBrowse | kVideo, repeat, pan_down),
    row(key::left, mod_shift, kBrowse | kVideo, repeat, pan_left),
    row(key::right, mod_shift, kBrowse | kVideo, repeat, pan_right),
    row(key::f3, mod_none, kAllModes, edge, overlay),
    row(C('R'), mod_none, kViewing, edge, reset_stats),
    row(C('G'), mod_none, kNotCrop, edge, toggle_gallery),
    row(C('T'), mod_none, kAllModes, edge, toggle_filmstrip),
    // Issue #408: `B` cycled a canvas background, which is gone. The row stays,
    // keyless and in no mode, because saved rebinds name rows by index (Windows
    // settings.ini [keys], the Mac's mv.keys): never routed, never listed.
    row(key::none, mod_none, 0, edge, retired_background),
    row(C('S'), mod_none, kBrowse | kVideo | kIsland, edge, sticky_zoom),
    row(C('C'), mod_none, kViewing, edge, clipping),
    row(C('O'), mod_none, kViewing, edge, info_overlay),
    row(C('Z'), mod_none, kBrowse | kVideo | kLoupe, momentary, loupe, none, loupe_release),
    row(C('\\'), mod_none, kBrowse | kVideo | kLoupe, momentary, hold_previous, none,
        hold_previous_release),
    // While Z is held the arrows move the loupe point, so it works with no
    // cursor at all. A / D still walk the folder.
    row(key::left, mod_none, kLoupe, repeat, loupe_nudge_left),
    row(key::right, mod_none, kLoupe, repeat, loupe_nudge_right),
    row(key::up, mod_none, kLoupe, repeat, loupe_nudge_up),
    row(key::down, mod_none, kLoupe, repeat, loupe_nudge_down),
    row(C('A'), mod_ctrl | mod_shift, kAllModes, edge, always_on_top),

    // Video (PR 5c). Q/E: tap skips ±2 s, hold skims, release settles.
    // Speed stays on the command-bar dropdown (one owner; native pushes it).
    row(C('J'), mod_none, kVideo, edge, jump_back),
    row(C('K'), mod_none, kVideo, edge, pause),
    row(C('L'), mod_none, kVideo, edge, jump_forward),
    row(C(','), mod_none, kVideo, edge, frame_back),
    row(C('.'), mod_none, kVideo, edge, frame_forward),
    row(C('Q'), mod_none, kVideo, tap_hold, skim_back, skim_back, skim_settle),
    row(C('E'), mod_none, kVideo, tap_hold, skim_forward, skim_forward, skim_settle),
    row(C('Q'), mod_shift, kVideo, edge, rate_down),
    row(C('E'), mod_shift, kVideo, edge, rate_up),

    // Marks, copy, move.
    row(key::insert, mod_none, kBrowse | kVideo, edge, toggle_mark),
    row(key::space, mod_shift, kBrowse | kVideo, edge, toggle_mark),
    row(C('A'), mod_ctrl, kViewing, edge, mark_all),
    row(C('D'), mod_ctrl, kViewing, edge, unmark_all),
    row(key::f7, mod_none, kViewing, edge, copy_to),
    row(key::f7, mod_shift, kViewing, edge, copy_to_pick),
    row(key::f8, mod_none, kViewing, edge, move_to),
    row(key::f8, mod_shift, kViewing, edge, move_to_pick),
    // Issue #413: in the gallery too, for its shift-click range (or the cell).
    row(key::del, mod_none, kBrowse | kVideo | kGallery, edge, delete_to_recycle_bin),

    // Slideshow.
    row(C('+'), mod_none, kSlideshow, repeat, slideshow_faster),
    row(C('='), mod_none, kSlideshow, repeat, slideshow_faster),
    row(C('-'), mod_none, kSlideshow, repeat, slideshow_slower),
    row(C('.'), mod_none, kSlideshow, edge, blackout),
    row(C('R'), mod_none, kSlideshow, edge, shuffle),

    // Help and find. The Ctrl+K palette was dropped (docs/design/12 2026-09-13): a
    // TextBox in the island flyout fail-fasts, and bound keys never reach it.
    row(C('?'), mod_none, kAllModes, edge, help),
    row(C(','), mod_ctrl, kNotCrop, edge, open_settings),
    row(C('G'), mod_ctrl, kViewing, edge, go_to),
    row(C('E'), mod_ctrl | mod_shift, kNotCrop, edge, folder_tree),
    // docs/design/16 typeahead (docs/design/12 2026-09-13): `/` opens find from the canvas;
    // with the filmstrip or gallery focused, plain typing jumps by name.
    // In the gallery, `/` with the folder row active finds a folder tile.
    row(C('/'), mod_none, kBrowse | kVideo | kGallery, edge, typeahead),
    // Append rows so existing Settings row indices keep their meaning.
    row(C('+'), mod_none, kGallery, repeat, gallery_larger),
    row(C('='), mod_none, kGallery, repeat, gallery_larger),
    row(C('-'), mod_none, kGallery, repeat, gallery_smaller),
    // PR 7. `;` plays a Live Photo's motion once (docs/design/16 View). Edge only:
    // hold-to-play on a repeating key is forbidden (docs/design/04). Video mode too,
    // because the motion playing *is* a clip on screen and `;` again stops it.
    row(C(';'), mod_none, kBrowse | kVideo, edge, play_motion),
    // docs/design/04: "Open RAW" / "Open JPEG" stay reachable so a paired file is never
    // trapped. The palette that was to hold them is gone (docs/design/12 2026-09-13)
    // and docs/design/16 gives no key, so they are listed in Settings, unbound.
    row(key::none, mod_none, kBrowse | kVideo, edge, open_raw),
    row(key::none, mod_none, kBrowse | kVideo, edge, open_jpeg),
    // docs/design/16 Video: Shift+M is mute (M itself stays free for a Move preset).
    row(C('M'), mod_shift, kVideo, edge, mute),
    // Append: Settings persists the existing row indices.
    row(key::space, mod_none, kRunner, edge, next),
    row(C('3'), mod_none, kRunner, edge, game_toggle_3d),
    // PR 9. Appended, like every row before it, so saved Settings indices keep
    // their meaning. docs/design/16 gives `I` the metadata pane; the two overlays are
    // Shift twins of the keys they sit beside (`O` info, `I` pane) because
    // every other letter on the canvas already has a job.
    row(C('I'), mod_none, kViewing, edge, metadata_pane),
    row(C('O'), mod_shift, kViewing, edge, af_points),
    row(C('I'), mod_shift, kViewing, edge, eyedropper),
    // Ctrl+C (docs/design/16): with the eyedropper on it copies the colour; otherwise it
    // copies the marked (or current / gallery-selected) files.
    row(C('C'), mod_ctrl, kViewing, edge, copy_clipboard),
    // PR 10 (docs/design/16 View, Crop mode). Appended. `[` `]` H V act on a still in
    // browse (a clip takes `[` `]` for trim in PR 13); on a JPEG with nothing
    // else in its stack they rewrite the file losslessly, no pane needed.
    row(C('['), mod_none, kBrowse | kCrop, edge, rotate_ccw),
    row(C(']'), mod_none, kBrowse | kCrop, edge, rotate_cw),
    row(C('H'), mod_none, kBrowse | kCrop, edge, flip_horizontal),
    row(C('V'), mod_none, kBrowse | kCrop, edge, flip_vertical),
    // Shift+C: C is clipping; the Shift twin, as PR 9 did for O and I.
    row(C('C'), mod_shift, kBrowse, edge, crop_mode),
    row(key::enter, mod_none, kCrop, edge, crop_commit),
    row(key::left, mod_none, kCrop, repeat, crop_move_left),
    row(key::right, mod_none, kCrop, repeat, crop_move_right),
    row(key::up, mod_none, kCrop, repeat, crop_move_up),
    row(key::down, mod_none, kCrop, repeat, crop_move_down),
    row(key::left, mod_shift, kCrop, repeat, crop_narrower),
    row(key::right, mod_shift, kCrop, repeat, crop_wider),
    row(key::up, mod_shift, kCrop,repeat, crop_shorter),
    row(key::down, mod_shift, kCrop, repeat, crop_taller),
    row(C(','), mod_none, kCrop, repeat, straighten_ccw),
    row(C('.'), mod_none, kCrop, repeat, straighten_cw),
    row(C('S'), mod_ctrl, kBrowse, edge, export_image),
    row(C('Z'), mod_ctrl, kBrowse | kCrop, edge, undo_edit),
    row(C('R'), mod_ctrl, kBrowse | kCrop, edge, reset_edits),
    // Up one folder (Finder's Cmd+Up). Appended so the rows above keep their
    // Settings indices. Only meaningful with a folder open that has a parent;
    // the host answers "not handled" otherwise.
    row(key::up, mod_ctrl, kViewing, edge, folder_up),
    // Previous / next folder beside the one open. Browse and video only: in
    // the gallery, Left / Right already move among the tiles.
    row(key::left, mod_ctrl, kBrowse | kVideo, edge, folder_prev),
    row(key::right, mod_ctrl, kBrowse | kVideo, edge, folder_next),
    // PR 11. docs/design/16 leaves `E` to the clip transport (Q / E) and asks PR 11
    // for another key: the Shift twin of `A`djust, as PR 9 / 10 did for O, I
    // and C. Stills only; the pane's own close button sends the same id.
    row(C('A'), mod_shift, kBrowse, edge, adjust_pane),
    // Milestone G: only while the Import add-on is installed (docs/design/18).
    row(C('I'), mod_ctrl | mod_shift, kViewing, edge, open_import),
    row(key::f7, mod_ctrl | mod_shift, kViewing, edge, import_now),
    // PR 12 (docs/design/16 Rate). Appended. The keypad digits are their own keys;
    // the number row stays zoom (0 fit, 1 100 %), so a laptop with no keypad
    // rates on Ctrl+Shift+digit (Cmd+Shift on a Mac). Not in a slideshow or
    // crop mode: a rating is a write, and neither is a place to make one by
    // accident. Only on the item on screen; a batch is v1.1.
    row(key::numpad0, mod_none, kViewing, edge, set_rating_0),
    row(key::numpad1, mod_none, kViewing, edge, set_rating_1),
    row(key::numpad2, mod_none, kViewing, edge, set_rating_2),
    row(key::numpad3, mod_none, kViewing, edge, set_rating_3),
    row(key::numpad4, mod_none, kViewing, edge, set_rating_4),
    row(key::numpad5, mod_none, kViewing, edge, set_rating_5),
    row(C('0'), mod_ctrl | mod_shift, kViewing, edge, set_rating_0),
    row(C('1'), mod_ctrl | mod_shift, kViewing, edge, set_rating_1),
    row(C('2'), mod_ctrl | mod_shift, kViewing, edge, set_rating_2),
    row(C('3'), mod_ctrl | mod_shift, kViewing, edge, set_rating_3),
    row(C('4'), mod_ctrl | mod_shift, kViewing, edge, set_rating_4),
    row(C('5'), mod_ctrl | mod_shift, kViewing, edge, set_rating_5),
    // docs/design/16 gives the comment no key, only "user comment in the pane" and a
    // rule that a focused text control owns the keyboard. Ctrl+I is `I`
    // (the pane) with the edit modifier, and puts the keyboard in the field so
    // the comment is reachable without the mouse.
    row(C('I'), mod_ctrl, kViewing, edge, edit_comment),
    // PR 13 (docs/design/16 "Video and trim", docs/design/08). Appended. Trim mode layers
    // over video (key_router.cpp), so Space, J K L, Q E and , . keep driving
    // the clip; these rows are only what trim adds or takes over. `[` `]` are
    // the markers here and nothing on a clip otherwise. Ctrl+Left / Right are
    // the keyframe walk docs/design/16 names, which in video stay folder nav.
    row(C('T'), mod_ctrl, kVideo | kTrim, edge, trim_mode),
    row(C('['), mod_none, kTrim, edge, trim_in),
    row(C(']'), mod_none, kTrim, edge, trim_out),
    row(key::backspace, mod_none, kTrim, edge, trim_clear),
    // The Mac's delete key is `del` (it has no Backspace), and in trim mode
    // Delete falling through to video would move the clip being trimmed to
    // the Trash. Both keys clear the markers here instead.
    row(key::del, mod_none, kTrim, edge, trim_clear),
    row(C('P'), mod_none, kTrim, edge, trim_preview),
    row(key::enter, mod_none, kTrim, edge, trim_keyframe),
    row(key::enter, mod_shift, kTrim, edge, trim_reencode),
    row(key::left, mod_ctrl, kTrim, repeat, keyframe_prev),
    row(key::right, mod_ctrl, kTrim, repeat, keyframe_next),
    row(C('J'), mod_ctrl, kViewing | kTrim, edge, jobs_pane),
    // PR 14. Ctrl+S is Export on a still; on a clip it opens the clip tools.
    row(C('S'), mod_ctrl, kVideo | kTrim, edge, clip_tools),
    row(C('B'), mod_ctrl, kVideo | kTrim, edge, clip_split),
    row(C('X'), mod_ctrl, kTrim, edge, trim_remove_middle),
    // PR 15 (docs/design/16 View): the keyboard twins of drag-out. Appended. Ctrl+C
    // copies the file(s); the Shift twin their path(s); Ctrl+Alt+C what the
    // canvas shows with the edits baked (stills: a clip's frame is PR 14's
    // frame export). Ctrl+Shift+S is Share; Ctrl+S stays Export / clip tools.
    row(C('C'), mod_ctrl | mod_shift, kViewing, edge, copy_path),
    row(C('C'), mod_ctrl | mod_alt, kBrowse, edge, copy_flattened),
    row(C('S'), mod_ctrl | mod_shift, kViewing, edge, share),
    // PR 29 (docs/design/20): the Edit workspace. Appended so every row above keeps
    // its Settings index. Enter was unbound in browse and video; inside the
    // workspace it keeps meaning Apply (crop) / Save (trim), since crop and
    // trim resolve first. A and X are dead in crop (A/D do not walk mid-crop):
    // Lightroom's keys. Y is Lightroom's before/after, held here.
    row(key::enter, mod_none, kBrowse | kVideo, edge, edit_workspace),
    row(C('A'), mod_none, kCrop, edge, crop_aspect_cycle),
    row(C('X'), mod_none, kCrop, edge, crop_aspect_swap),
    row(C('Y'), mod_none, kBrowse, momentary, show_original, none, show_original_release),
    // Milestone H, PR 22 (docs/design/17 "UI and commands"). Appended; only while
    // the AI pack is loaded. Ctrl+F is find everywhere else; `/` stays
    // find-by-name in the gallery. N / Shift+N walk the matching moments of
    // the clip on screen; plain N is free in video.
    row(C('F'), mod_ctrl, kViewing, edge, search_open),
    row(C('F'), mod_ctrl | mod_shift, kViewing, edge, search_similar),
    row(C('N'), mod_none, kVideo, edge, search_next_match),
    row(C('N'), mod_shift, kVideo, edge, search_prev_match),
    // Pages (docs/plans/audio-and-documents.md §2.3). Appended. Ctrl+PageUp /
    // PageDown inside one stop; plain PageUp / PageDown still skip ten stops.
    row(key::page_down, mod_ctrl, kBrowse | kIsland, repeat, next_page),
    row(key::page_up, mod_ctrl, kBrowse | kIsland, repeat, prev_page),
    // Issue #210: F2 renames, as in Explorer. Appended. Not in a slideshow or crop,
    // like every other write; the gallery renames its selected cell.
    row(key::f2, mod_none, kViewing, edge, rename_file),
    // Issue #206: View > Show, cycled. Appended. docs/design/16 names no key and
    // every free letter is spoken for (X reject, U clear label), so it ships
    // unbound, listed in Settings like Open RAW / Open JPEG.
    row(key::none, mod_none, kViewing, edge, kind_filter_next),
    // Issue #207 (docs/design/16 "Rate"). Appended. docs/design/16 names `X` reject and
    // `U` clear label; the colour labels take Lightroom's 6-9 on the keypad and,
    // as the ratings do for a laptop, Ctrl+Shift (Cmd+Shift) on the number row.
    // X and U are letters, so browse and video only (the gallery and the strips
    // type ahead); the keypad rows match the ratings' modes.
    row(C('X'), mod_none, kBrowse | kVideo, edge, reject),
    row(key::numpad6, mod_none, kViewing, edge, label_red),
    row(key::numpad7, mod_none, kViewing, edge, label_yellow),
    row(key::numpad8, mod_none, kViewing, edge, label_green),
    row(key::numpad9, mod_none, kViewing, edge, label_blue),
    row(C('6'), mod_ctrl | mod_shift, kViewing, edge, label_red),
    row(C('7'), mod_ctrl | mod_shift, kViewing, edge, label_yellow),
    row(C('8'), mod_ctrl | mod_shift, kViewing, edge, label_green),
    row(C('9'), mod_ctrl | mod_shift, kViewing, edge, label_blue),
    row(C('U'), mod_none, kBrowse | kVideo, edge, clear_label),
    // Issue #416 (was #361). Appended so every row above keeps its Settings
    // index. On a clip with the filmstrip hidden (T), ← → are Q / E
    // (mode::skim layers over video), playing or paused. With the strip up
    // they walk the folder (kWalk, first rows); A / D walk it in every case.
    row(key::left, mod_none, kSkim, tap_hold, skim_back, skim_back, skim_settle),
    row(key::right, mod_none, kSkim, tap_hold, skim_forward, skim_forward, skim_settle),
    // Issue #209. Appended. The Shift twin of the loupe (hold `Z`, 100 % at the
    // cursor): 100 % at the AF point, for a focus check in one key. Browse only:
    // a clip has no AF points, and with the strip or gallery focused a shifted
    // letter is typeahead. Held Z (loupe) falls back to browse, so it works there.
    row(C('Z'), mod_shift, kBrowse, edge, zoom_af_point),
    // Issue #208 (docs/design/16 View). Appended. `|` is the Shift twin of `\`
    // (hold previous), as PR 9 / 10 paired O, I and C: hold `\` flips to the
    // previous still, `|` keeps it beside the current one. Video too, so the
    // toggle can be turned off from a clip (a clip never splits).
    row(C('|'), mod_none, kBrowse | kVideo, edge, compare_two_up),
    // Issue #429. Appended. Shift+T beside T (the filmstrip): browse and the
    // islands, as the page keys; the gallery types ahead.
    row(C('T'), mod_shift, kBrowse | kIsland, edge, toggle_page_sidebar),
    // Issue #614. Appended. Ctrl+P was free; plain P stays trim preview (kTrim
    // only). Viewing modes: the photo on screen, or the marks from the gallery.
    row(C('P'), mod_ctrl, kViewing, edge, print),
    // docs/design/17 (2026-11-02): this person's photos, beside Find similar. Appended.
    row(C('P'), mod_ctrl | mod_shift, kViewing, edge, search_this_person),
    // docs/plans/edit-refresh.md S1. Appended, unbound: the right column one
    // step (40) wider or narrower, from the View menu or a key the user gives
    // them in Settings. The panes' own islands too, where the column has focus.
    row(key::none, mod_none, kViewing, edge, pane_wider),
    row(key::none, mod_none, kViewing, edge, pane_narrower),
    // docs/plans/edit-refresh.md S2. Appended, unbound: one-click auto enhance
    // on a still (the Edit header's ✦ Auto), from the Edit menu or a key the
    // user gives it in Settings.
    row(key::none, mod_none, kBrowse, edge, auto_enhance),
    // docs/plans/edit-refresh.md S3 (shell/canvas_tool.h). Appended. Tool mode
    // layers over browse (key_router.cpp), so only what a tool changes is
    // here: `[` `]` size it (the rotate rows are kBrowse | kCrop, so a tool
    // never turns the photo), the undo pair is one stroke or spot, Backspace
    // and Delete clear the strokes (never the Bin), Enter applies, and Space
    // held pans instead of walking. Plain `B` (owner call D) arms the brush
    // on a still; Ctrl+B stays the clip split. The other tools ship unbound.
    row(C('['), mod_none, kTool, repeat, tool_smaller),
    row(C(']'), mod_none, kTool, repeat, tool_bigger),
    row(C('Z'), mod_ctrl, kTool, edge, tool_undo),
    row(C('Z'), mod_ctrl | mod_shift, kTool, edge, tool_redo),
    row(key::backspace, mod_none, kTool, edge, tool_clear),
    row(key::del, mod_none, kTool, edge, tool_clear),
    row(key::enter, mod_none, kTool, edge, tool_apply),
    // Extend's portrait / landscape turn, as X is in Crop (other tools: Reject).
    row(C('X'), mod_none, kTool, edge, crop_aspect_swap),
    row(key::space, mod_none, kTool, momentary, tool_pan, none, tool_pan_release),
    row(C('B'), mod_none, kBrowse | kTool, edge, tool_brush),
    row(key::none, mod_none, kBrowse, edge, tool_red_eye),
    row(key::none, mod_none, kBrowse, edge, tool_extend),
    row(key::none, mod_none, kBrowse, edge, tool_faces),
    // docs/design/16 "Folder navigation": Finder's and Explorer's Back / Forward,
    // and the keyboard's twins of a drop (New Folder, Paste files here).
    row(C('['), mod_ctrl, kViewing, edge, folder_back),
    row(C(']'), mod_ctrl, kViewing, edge, folder_forward),
    row(C('N'), mod_ctrl | mod_shift, kViewing, edge, new_folder),
    row(C('V'), mod_ctrl, kViewing, edge, paste_files),
    // #814: the Timeline, beside Ctrl+F's search (Ctrl+T trims a clip; Shift+T is the page bar).
    row(C('T'), mod_ctrl | mod_shift, kViewing, edge, timeline_open),
    // docs/plans/albums.md: the Collections view (also from the empty window), and
    // adding the selection to an album. A folder as an album ships unbound (the
    // File menu, the Collections view's button, Settings).
    row(C('L'), mod_ctrl, kNotCrop, edge, open_collections),
    row(C('L'), mod_ctrl | mod_shift, kViewing, edge, add_to_album),
    row(key::none, mod_none, kViewing, edge, album_from_folder),
    // The culling set, one appended block. Issue #578: plain P was trim
    // preview only (kTrim); in browse it pins compare's reference.
    row(C('P'), mod_none, kBrowse, edge, compare_pin),
    row(C('P'), mod_shift, kViewing, edge, view_mode_cycle),  // #581
    // #832 S2: appended, unbound, the AI pack's while it is loaded. The review's
    // keys are live in mode::review only, which layers over the item's own mode.
    row(key::none, mod_none, kViewing, edge, clearout_open),
    row(C('X'), mod_none, kReview, edge, clearout_bin),
    row(key::left, mod_none, kReview, edge, clearout_bin),
    row(C('K'), mod_none, kReview, edge, clearout_keep),
    row(key::right, mod_none, kReview, edge, clearout_keep),
    row(key::down, mod_none, kReview, edge, clearout_skip),
    row(C('S'), mod_none, kReview, edge, clearout_skip),
    row(C('Z'), mod_ctrl, kReview, edge, clearout_undo),
    row(C('K'), mod_shift, kReview, edge, clearout_keep_like),
    // Issue #579: survey. Shift+G in and out; the arrows and Enter are its
    // own; everything else falls through to browse (key_router.cpp).
    row(C('G'), mod_shift, kBrowse | kSurvey, edge, survey_toggle),
    row(key::left, mod_none, kSurvey, repeat, survey_left),
    row(key::right, mod_none, kSurvey, repeat, survey_right),
    row(key::up, mod_none, kSurvey, repeat, gallery_up),  // a grid's rows, as in the gallery
    row(key::down, mod_none, kSurvey, repeat, gallery_down),
    row(key::enter, mod_none, kSurvey, edge, survey_open),
    // #813: Geotag from a GPX track (G for GPX; Ctrl+G is go-to).
    row(C('G'), mod_ctrl | mod_shift, kViewing, edge, geotag_gpx),
};

// The router's index stores row + 1 in a byte.
static_assert(std::size(kBindings) < 255, "key_router index is uint8_t");

constexpr command_info kCommands[] = {
    {open, "Open media…"},
    {fit, "Fit"},
    {one_to_one, "Zoom 100 %"},
    {zoom_in, "Zoom in"},
    {zoom_out, "Zoom out"},
    {zoom_preset, "Zoom preset", true},
    {overlay, "Frame-time overlay"},
    {select_item, "Select item", true},
    {prev, "Previous"},
    {next, "Next"},
    {open_folder, "Open folder…"},
    {toggle_gallery, "Gallery"},
    {close_gallery, "Close gallery", true},
    {gallery_activate, "Open from gallery", true},
    {toggle_filmstrip, "Filmstrip"},
    {back, "Back"},
    {first, "First"},
    {last, "Last"},
    {skip_back, "Back ten"},
    {skip_forward, "Forward ten"},
    {play_pause, "Play / pause"},
    {jump_back, "Back 10 s"},
    {pause, "Pause"},
    {jump_forward, "Forward 10 s"},
    {frame_back, "Previous frame"},
    {frame_forward, "Next frame"},
    {rate_down, "Slower"},
    {rate_up, "Faster"},
    {skim_back, "Skip back 2 s"},
    {skim_forward, "Skip forward 2 s"},
    {skim_settle, "Settle skim"},
    {reset_stats, "Reset frame stats"},
    {close_window, "Close window"},
    {zoom_200, "Zoom 200 %"},
    {zoom_400, "Zoom 400 %"},
    {fullscreen, "Fullscreen"},
    {gallery_up, "Gallery: previous row"},
    {gallery_down, "Gallery: next row"},
    {gallery_open_selected, "Gallery: open selected image"},
    {gallery_larger, "Gallery: larger thumbnails"},
    {gallery_smaller, "Gallery: smaller thumbnails"},
    {fill, "Fill"},
    {reset_view, "Reset view"},
    // Issue #408: no canvas background; every screen is the theme's. Kept,
    // keyless, so every later command keeps its wire value.
    {retired_background, "Canvas background (retired)", true},
    {sticky_zoom, "Sticky zoom"},
    {clipping, "Clipping"},
    {loupe, "Loupe"},
    {loupe_release, "Loupe off"},
    {hold_previous, "Hold previous"},
    {hold_previous_release, "Release previous"},
    {always_on_top, "Always on top"},
    {info_overlay, "Info overlay"},
    {pan_up, "Pan up"},
    {pan_down, "Pan down"},
    {pan_left, "Pan left"},
    {pan_right, "Pan right"},
    {loupe_nudge_left, "Loupe left"},
    {loupe_nudge_right, "Loupe right"},
    {loupe_nudge_up, "Loupe up"},
    {loupe_nudge_down, "Loupe down"},
    {toggle_mark, "Toggle mark"},
    {mark_all, "Mark all"},
    {unmark_all, "Unmark all"},
    {copy_to, "Copy to last folder"},
    {copy_to_pick, "Copy to…"},
    {move_to, "Move to last folder"},
    {move_to_pick, "Move to…"},
    {delete_to_recycle_bin, "Delete to Recycle Bin"},
    {slideshow_start, "Slideshow"},
    {slideshow_pause, "Pause slideshow"},
    {slideshow_faster, "Shorter interval"},
    {slideshow_slower, "Longer interval"},
    {blackout, "Blackout"},
    {shuffle, "Shuffle"},
    {help, "Keyboard shortcuts"},
    // The island TextBox fail-fast retired Ctrl+K, but this id deliberately
    // remains in the wire enum so every later command keeps its value.
    {palette, "Command palette (retired)", true},
    {go_to, "Go to index…"},
    {folder_tree, "Folder tree"},
    {typeahead, "Find by name…"},
    {reveal_in_explorer, "Show in Explorer"},
    {open_settings, "Settings"},
    {play_motion, "Play Live Photo motion"},
    {open_raw, "Open RAW of pair"},
    {mute, "Mute"},
    {open_jpeg, "Open JPEG of pair"},
    {game_toggle_3d, "Runner: toggle 3D view"},
    {metadata_pane, "Metadata pane"},
    {af_points, "AF points"},
    {eyedropper, "Eyedropper"},
    {copy_clipboard, "Copy"},
    {rotate_ccw, "Rotate left"},
    {rotate_cw, "Rotate right"},
    {flip_horizontal, "Flip horizontal"},
    {flip_vertical, "Flip vertical"},
    {crop_mode, "Crop / straighten"},
    {crop_commit, "Apply crop"},
    {crop_move_left, "Crop: move left"},
    {crop_move_right, "Crop: move right"},
    {crop_move_up, "Crop: move up"},
    {crop_move_down, "Crop: move down"},
    {crop_narrower, "Crop: narrower"},
    {crop_wider, "Crop: wider"},
    {crop_shorter, "Crop: shorter"},
    {crop_taller, "Crop: taller"},
    {straighten_ccw, "Straighten left"},
    {straighten_cw, "Straighten right"},
    {export_image, "Export…"},
    {undo_edit, "Undo edit"},
    {reset_edits, "Reset edits"},
    {folder_up, "Up one folder"},
    {folder_prev, "Previous folder"},
    {folder_next, "Next folder"},
    {adjust_pane, "Adjust pane"},
    {adjust_exposure, "Adjust: exposure", true},
    {adjust_contrast, "Adjust: contrast", true},
    {adjust_saturation, "Adjust: saturation", true},
    {adjust_temperature, "Adjust: temperature", true},
    {adjust_tint, "Adjust: tint", true},
    {adjust_reset, "Adjust: reset", true},
    {open_import, "Import…"},
    {import_now, "Import marked now"},
    {set_rating_0, "Rating: none"},
    {set_rating_1, "Rating: 1 star"},
    {set_rating_2, "Rating: 2 stars"},
    {set_rating_3, "Rating: 3 stars"},
    {set_rating_4, "Rating: 4 stars"},
    {set_rating_5, "Rating: 5 stars"},
    {edit_comment, "Edit comment"},
    {trim_mode, "Trim clip"},
    {trim_in, "Trim: in marker"},
    {trim_out, "Trim: out marker"},
    {trim_clear, "Trim: clear markers"},
    {trim_preview, "Trim: preview the cut"},
    {trim_keyframe, "Trim: save (keyframe, instant)"},
    {trim_reencode, "Trim: save (re-encode, frame-accurate, slower)"},
    {keyframe_prev, "Previous keyframe"},
    {keyframe_next, "Next keyframe"},
    {jobs_pane, "Jobs"},
    {clip_tools, "Clip tools…"},
    {clip_split, "Split clip at playhead"},
    {trim_remove_middle, "Trim: remove in–out"},
    {copy_path, "Copy path"},
    {copy_flattened, "Copy edited image"},
    {share, "Share…"},
    {edit_workspace, "Edit image / Edit video"},
    {crop_aspect_cycle, "Crop: next aspect ratio"},
    {crop_aspect_swap, "Crop: portrait / landscape"},
    {show_original, "Show original (hold)"},
    {show_original_release, "Release original"},
    {crop_aspect_set, "Crop: aspect ratio", true},
    {crop_straighten_set, "Crop: straighten", true},
    {search_open, "Search…"},
    {search_similar, "Find similar"},
    {search_next_match, "Next matching moment"},
    {search_prev_match, "Previous matching moment"},
    {next_page, "Next page"},
    {prev_page, "Previous page"},
    // docs/design/25: the slots add-ons' manifests fill (set_addon_commands). Named
    // and keyless here so the wire ids stay dense; a filled slot answers
    // find_command with the add-on's own name instead.
    {addon_cmd_0, "Add-on command 1", true},
    {addon_cmd_1, "Add-on command 2", true},
    {addon_cmd_2, "Add-on command 3", true},
    {addon_cmd_3, "Add-on command 4", true},
    {addon_cmd_4, "Add-on command 5", true},
    {addon_cmd_5, "Add-on command 6", true},
    {addon_cmd_6, "Add-on command 7", true},
    {addon_cmd_7, "Add-on command 8", true},
    {new_window, "New window"},
    {rename_file, "Rename…"},
    {kind_filter_next, "Show next kind"},
    {kind_filter_set, "Show kind", true},
    {reject, "Reject / unreject"},
    {label_red, "Label red"},
    {label_yellow, "Label yellow"},
    {label_green, "Label green"},
    {label_blue, "Label blue"},
    {clear_label, "Clear label"},
    {zoom_af_point, "Zoom to AF point"},
    {compare_two_up, "Compare with previous"},
    {toggle_page_sidebar, "Page sidebar"},
    {print, "Print…"},
    {adjust_highlights, "Adjust: highlights", true},
    {adjust_shadows, "Adjust: shadows", true},
    {adjust_whites, "Adjust: whites", true},
    {adjust_blacks, "Adjust: blacks", true},
    {adjust_vibrance, "Adjust: vibrance", true},
    {adjust_mono, "Adjust: black & white", true},
    {adjust_mono_filter, "Adjust: black & white filter", true},
    {adjust_mono_tone, "Adjust: black & white tone", true},
    {adjust_vignette, "Adjust: vignette", true},
    {adjust_vignette_radius, "Adjust: vignette radius", true},
    {adjust_vignette_softness, "Adjust: vignette softness", true},
    {adjust_auto, "Adjust: auto", true},
    {adjust_reset_section, "Adjust: reset section", true},
    {adjust_levels_black, "Adjust: levels black", true},
    {adjust_levels_mid, "Adjust: levels mid-tones", true},
    {adjust_levels_white, "Adjust: levels white", true},
    {adjust_levels_red_black, "Adjust: levels red black", true},
    {adjust_levels_red_mid, "Adjust: levels red mid-tones", true},
    {adjust_levels_red_white, "Adjust: levels red white", true},
    {adjust_levels_green_black, "Adjust: levels green black", true},
    {adjust_levels_green_mid, "Adjust: levels green mid-tones", true},
    {adjust_levels_green_white, "Adjust: levels green white", true},
    {adjust_levels_blue_black, "Adjust: levels blue black", true},
    {adjust_levels_blue_mid, "Adjust: levels blue mid-tones", true},
    {adjust_levels_blue_white, "Adjust: levels blue white", true},
    {adjust_pick, "Adjust: pick on the photo", true},
    {adjust_open_eyes, "Open closed eyes", true},
    {search_this_person, "Find this person"},
    {pane_wider, "Wider side pane"},
    {pane_narrower, "Narrower side pane"},
    {auto_enhance, "Auto enhance"},
    {tool_smaller, "Smaller brush"},
    {tool_bigger, "Bigger brush"},
    {tool_undo, "Undo stroke"},
    {tool_redo, "Redo stroke"},
    {tool_clear, "Clear strokes"},
    {tool_apply, "Apply tool"},
    {tool_pan, "Pan while brushing"},
    {tool_pan_release, "Stop panning"},
    {tool_brush, "Remove brush"},
    {tool_red_eye, "Red-eye tool"},
    {tool_extend, "Extend edges"},
    {tool_faces, "Faces tool"},
    {folder_back, "Go back"},
    {folder_forward, "Go forward"},
    {new_folder, "New folder"},
    {paste_files, "Paste files here"},
    {timeline_open, "Timeline"},
    {open_collections, "Collections"},
    {add_to_album, "Add to album…"},
    {album_from_folder, "Album from folder…"},
    {compare_pin, "Pin compare reference"},
    {view_mode_cycle, "View aids"},
    {clearout_open, "Clear out…"},
    {clearout_bin, "Bin (Clear out)"},
    {clearout_keep, "Keep (Clear out)"},
    {clearout_skip, "Skip (Clear out)"},
    {clearout_undo, "Undo decision (Clear out)"},
    {clearout_keep_like, "Keep all like this (Clear out)"},
    {clearout_review, "Clear-out review", true},
    {survey_toggle, "Survey"},
    {survey_left, "Survey: focus left"},
    {survey_right, "Survey: focus right"},
    {survey_open, "Survey: open focused"},
    {geotag_gpx, "Geotag from GPX track…"},
};

const char* named_key(key k) noexcept {
  switch (k) {
    case key::space: return "Space";
    case key::backspace: return "Backspace";
    case key::enter: return "Enter";
    case key::escape: return "Esc";
    case key::tab: return "Tab";
    case key::insert: return "Insert";
    case key::del: return "Delete";
    case key::home: return "Home";
    case key::end: return "End";
    case key::page_up: return "PageUp";
    case key::page_down: return "PageDown";
    case key::left: return "Left";
    case key::right: return "Right";
    case key::up: return "Up";
    case key::down: return "Down";
    case key::f1: return "F1";
    case key::f2: return "F2";
    case key::f3: return "F3";
    case key::f4: return "F4";
    case key::f5: return "F5";
    case key::f6: return "F6";
    case key::f7: return "F7";
    case key::f8: return "F8";
    case key::f9: return "F9";
    case key::f10: return "F10";
    case key::f11: return "F11";
    case key::f12: return "F12";
    case key::numpad0: return "Numpad 0";
    case key::numpad1: return "Numpad 1";
    case key::numpad2: return "Numpad 2";
    case key::numpad3: return "Numpad 3";
    case key::numpad4: return "Numpad 4";
    case key::numpad5: return "Numpad 5";
    case key::numpad6: return "Numpad 6";
    case key::numpad7: return "Numpad 7";
    case key::numpad8: return "Numpad 8";
    case key::numpad9: return "Numpad 9";
    default: return nullptr;
  }
}

}  // namespace

std::span<const binding> default_bindings() noexcept { return kBindings; }

namespace {

std::vector<binding>& live_store() {
  static std::vector<binding> live{std::begin(kBindings), std::end(kBindings)};
  return live;
}

// docs/design/25: the rows add-ons contribute, after the built-in ones. The slot's
// command_info holds a pointer into `names`, which lives as long as the row.
struct addon_slots {
  std::vector<addon_command_row> rows;
  std::vector<addon_command_row> overflow;  // rows past the last slot
  std::string names[kAddonCommandSlots];
  command_info infos[kAddonCommandSlots]{};
};
addon_slots& addon_store() {
  static addon_slots* const s = new addon_slots;
  return *s;
}

// live_addon_key_remaps: what the person gave contributed rows, by name.
std::vector<addon_key_remap>& addon_remap_store() {
  static auto* const s = new std::vector<addon_key_remap>;
  return *s;
}

std::string addon_row_name(const addon_command_row& r) { return r.addon + "/" + r.id; }

int addon_slot_of(command_id id) noexcept {
  const int n = static_cast<int>(id) - static_cast<int>(addon_cmd_0);
  return n >= 0 && n < kAddonCommandSlots ? n : -1;
}

void append_addon_rows(std::vector<binding>& live) {
  const addon_slots& s = addon_store();
  const auto& kept = addon_remap_store();
  for (std::size_t i = 0; i < s.rows.size(); ++i) {
    const addon_command_row& r = s.rows[i];
    key k = r.k;
    std::uint8_t mods = r.mods;
    const std::string name = addon_row_name(r);
    for (const addon_key_remap& m : kept) {
      if (m.command == name) {
        k = m.k;
        mods = m.k == key::none ? static_cast<std::uint8_t>(mod_none) : m.mods;
        break;
      }
    }
    live.push_back(row(k, mods, r.modes, edge,
                       static_cast<command_id>(static_cast<int>(addon_cmd_0) + static_cast<int>(i))));
  }
}

}  // namespace

std::span<const binding> live_bindings() noexcept { return live_store(); }

// An add-on whose manifest contributes rows supersedes the rows the table
// has built in for it (Import's two, docs/design/18): those lose their key, so the
// router never answers them ahead of the contributed row on the same key,
// and get it back when the add-on's rows go. Their indices never move.
static bool family_superseded(addon_family family) {
  if (family == addon_family::none) return false;
  const addon_slots& s = addon_store();
  const char* id = family == addon_family::import ? "import" : family == addon_family::ai ? "ai" : "";
  return std::any_of(s.rows.begin(), s.rows.end(),
                     [id](const addon_command_row& r) { return r.addon == id; });
}

bool command_superseded(command_id id) noexcept {
  return family_superseded(addon_family_of(id));
}

static void apply_superseded(std::vector<binding>& table) {
  for (std::size_t i = 0; i < std::size(kBindings); ++i) {
    const addon_family family = addon_family_of(kBindings[i].command);
    if (family == addon_family::none) continue;
    if (family_superseded(family)) {
      table[i].k = key::none;
    } else if (table[i].k == key::none) {
      table[i].k = kBindings[i].k;
      table[i].mods = kBindings[i].mods;
    }
  }
}

void reset_live_bindings() noexcept {
  addon_remap_store().clear();  // Reset is the defaults, contributed rows' too
  live_store().assign(std::begin(kBindings), std::end(kBindings));
  // Reset is the defaults as they stand with these add-ons loaded: a
  // superseded built-in row stays without its key (PR 56 found it came back).
  apply_superseded(live_store());
  append_addon_rows(live_store());
}

bool set_live_key(int index, key k, std::uint8_t mods) noexcept {
  auto& live = live_store();
  if (index < 0 || static_cast<std::size_t>(index) >= live.size()) return false;
  if (static_cast<int>(k) >= kKeyCount) return false;  // key is unsigned
  if (mods >= kModCombos) return false;
  binding& target = live[static_cast<std::size_t>(index)];
  target.k = k;
  target.mods = k == key::none ? static_cast<std::uint8_t>(mod_none) : mods;
  return true;
}

void set_addon_commands(std::span<const addon_command_row> rows) {
  // The rows going take their remaps with them only into the kept list.
  (void)live_addon_key_remaps();
  addon_slots& s = addon_store();
  const std::size_t kept = std::min<std::size_t>(rows.size(), kAddonCommandSlots);
  s.rows.assign(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(kept));
  s.overflow.assign(rows.begin() + static_cast<std::ptrdiff_t>(kept), rows.end());
  for (int i = 0; i < kAddonCommandSlots; ++i) {
    const bool live = static_cast<std::size_t>(i) < s.rows.size();
    s.names[i] = live ? s.rows[static_cast<std::size_t>(i)].name : std::string();
    s.infos[i] = command_info{static_cast<command_id>(static_cast<int>(addon_cmd_0) + i),
                              s.names[i].c_str(), !live};
  }
  // The built-in rows keep whatever remaps they carry; the contributed rows
  // start from their manifest keys.
  auto& table = live_store();
  table.resize(std::size(kBindings));
  apply_superseded(table);
  // docs/design/25 PR 57: another maker's key gives way. A clash with a built-in
  // row as it is bound now (remaps included), or with a contributed row before
  // it, in any mode they share: the key is dropped, the row stays listed and
  // Settings can give it one.
  for (std::size_t i = 0; i < s.rows.size(); ++i) {
    addon_command_row& r = s.rows[i];
    if (!r.script || r.k == key::none) continue;
    std::string owner;
    for (std::size_t j = 0; j < table.size() && owner.empty(); ++j) {
      const binding& b = table[j];
      if (b.k == r.k && b.mods == r.mods && (b.modes & r.modes) != 0) {
        const command_info* info = find_command(b.command);
        owner = info && info->name && *info->name ? info->name : "another command";
      }
    }
    for (std::size_t j = 0; j < i && owner.empty(); ++j) {
      const addon_command_row& o = s.rows[j];
      if (o.k == r.k && o.mods == r.mods && (o.modes & r.modes) != 0) owner = o.name;
    }
    if (!owner.empty()) {
      r.note = key_label(r.k, r.mods) + " is already " + owner + ", so this command has no key";
      r.k = key::none;
      r.mods = mod_none;
    }
  }
  append_addon_rows(table);
}

std::string addon_command_notes_json() {
  const addon_slots& s = addon_store();
  mv::json::writer w;
  w.begin_array();
  const auto add = [&w](const addon_command_row& r, const std::string& note) {
    w.begin_object().key("addon").string(r.addon).key("id").string(r.id).key("note").string(note)
        .end_object();
  };
  for (const addon_command_row& r : s.rows) {
    if (r.script && !r.note.empty()) add(r, r.note);
  }
  for (const addon_command_row& r : s.overflow) {
    if (r.script) add(r, "MediaViewer has room for 8 add-on commands, so this one is not listed");
  }
  w.end_array();
  return w.take();
}

const addon_command_row* addon_command(command_id id) noexcept {
  const int n = addon_slot_of(id);
  const addon_slots& s = addon_store();
  return n >= 0 && static_cast<std::size_t>(n) < s.rows.size() ? &s.rows[static_cast<std::size_t>(n)]
                                                               : nullptr;
}

command_id find_addon_command(std::string_view addon, std::string_view id) noexcept {
  const addon_slots& s = addon_store();
  for (std::size_t i = 0; i < s.rows.size() && i < static_cast<std::size_t>(kAddonCommandSlots); ++i) {
    if (s.rows[i].addon == addon && s.rows[i].id == id) {
      return static_cast<command_id>(static_cast<int>(command_id::addon_cmd_0) + static_cast<int>(i));
    }
  }
  return command_id::none;
}

mode_mask parse_modes(std::string_view modes) noexcept {
  if (modes == "viewing") return kBrowse | kVideo | kIsland | kGallery;
  if (modes == "video") return kVideo;
  if (modes == "browse") return kBrowse;
  if (modes == "all") return kAllModes;
  return 0;
}

bool parse_key_label(std::string_view label, key& k, std::uint8_t& mods) noexcept {
  k = key::none;
  mods = mod_none;
  if (label.empty() || label.size() > 32) return false;
  std::string_view rest = label;
  for (;;) {
    const auto plus = rest.find('+');
    // "Shift++" would name the plus key; a key of its own is the last part.
    if (plus == std::string_view::npos || plus + 1 == rest.size()) break;
    const std::string_view part = rest.substr(0, plus);
    if (part == "Ctrl" || part == "Cmd") mods |= mod_ctrl;
    else if (part == "Shift") mods |= mod_shift;
    else if (part == "Alt" || part == "Option") mods |= mod_alt;
    else return false;
    rest.remove_prefix(plus + 1);
  }
  if (rest.empty()) return false;
  if (rest.size() == 1) {
    const char c = rest[0];
    if (c < 0x21 || c > 0x7E) return false;
    k = char_key(c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c);
    return k != key::none;
  }
  for (int v = 1; v < kKeyCount; ++v) {
    const auto candidate = static_cast<key>(v);
    if (const char* name = named_key(candidate); name && rest == name) {
      k = candidate;
      return true;
    }
  }
  return false;
}

bool rebind_live(int index, key k, std::uint8_t mods) noexcept {
  auto& live = live_store();
  if (index < 0 || static_cast<std::size_t>(index) >= live.size()) return false;
  if (static_cast<int>(k) <= 0 || static_cast<int>(k) >= kKeyCount) return false;
  if (mods >= kModCombos) return false;
  binding& target = live[static_cast<std::size_t>(index)];
  if (target.k == k && target.mods == mods) return true;
  // Giving an unbound row a key another row holds swaps as usual, so that
  // other row becomes the unbound one — visible in Settings, never silent.
  for (std::size_t i = 0; i < live.size(); ++i) {
    if (static_cast<int>(i) == index) continue;
    binding& other = live[i];
    if (other.k == k && other.mods == mods && (other.modes & target.modes) != 0) {
      const key old_k = target.k;
      const std::uint8_t old_mods = target.mods;
      target.k = k;
      target.mods = mods;
      other.k = old_k;
      other.mods = old_mods;
      return true;
    }
  }
  target.k = k;
  target.mods = mods;
  return true;
}

std::vector<key_remap> live_key_remaps() {
  std::vector<key_remap> out;
  const auto live = live_bindings();
  const std::size_t n = std::min(live.size(), std::size(kBindings));
  for (std::size_t i = 0; i < n; ++i) {
    if (live[i].k == kBindings[i].k && live[i].mods == kBindings[i].mods) continue;
    // A row its add-on's own rows supersede has no key only while that add-on
    // is loaded, so it is saved as its default (issue #357).
    if (command_superseded(kBindings[i].command)) continue;
    out.push_back(key_remap{static_cast<int>(i), live[i].k, live[i].mods});
  }
  return out;
}

void apply_key_remaps(std::span<const key_remap> remaps) noexcept {
  reset_live_bindings();
  auto& live = live_store();
  const auto valid = [](const key_remap& r) {
    // key is uint16_t, so a >= 0 test is always true and GCC -Wtype-limits
    // rejects it. 0 (key::none) stays in range: an unbound row must load back.
    return r.row >= 0 && static_cast<std::size_t>(r.row) < std::size(kBindings) &&
           static_cast<int>(r.k) < kKeyCount && r.mods < kModCombos;
  };
  // The list is the whole difference from the defaults, so it is set as it is.
  // Replaying it through rebind_live is not the same table: a swap displaces a row
  // the list does not name (it ended on its default), and nothing puts it back.
  for (const key_remap& r : remaps) {
    if (!valid(r)) continue;
    binding& b = live[static_cast<std::size_t>(r.row)];
    b.k = r.k;
    // GCC -Wextra rejects a ternary of enum mod and uint8_t.
    if (r.k == key::none) b.mods = mod_none;
    else b.mods = r.mods;
  }
  // No collision pass: the default table already shares keys between rows whose
  // modes overlap (the router's row order decides), and a rebind_live swap only
  // moves the first such row, so Settings itself can save a shared key. A stale
  // or hand-edited file that shares one is routed by the same row order.
}

std::vector<addon_key_remap> live_addon_key_remaps() {
  const addon_slots& s = addon_store();
  const auto live = live_bindings();
  auto& kept = addon_remap_store();
  std::vector<addon_key_remap> out;
  // An add-on not loaded now keeps what it had.
  for (const addon_key_remap& m : kept) {
    const bool loaded = std::any_of(s.rows.begin(), s.rows.end(),
                                    [&m](const addon_command_row& r) { return addon_row_name(r) == m.command; });
    if (!loaded) out.push_back(m);
  }
  for (std::size_t i = 0; i < s.rows.size(); ++i) {
    const std::size_t at = std::size(kBindings) + i;
    if (at >= live.size()) break;
    const addon_command_row& r = s.rows[i];
    if (live[at].k == r.k && live[at].mods == r.mods) continue;
    out.push_back(addon_key_remap{addon_row_name(r), live[at].k, live[at].mods});
  }
  kept = out;
  return out;
}

void apply_addon_key_remaps(std::span<const addon_key_remap> remaps) {
  auto& kept = addon_remap_store();
  kept.clear();
  for (const addon_key_remap& m : remaps) {
    if (m.command.empty() || static_cast<int>(m.k) >= kKeyCount || m.mods >= kModCombos) continue;
    kept.push_back(m);
  }
  auto& table = live_store();
  table.resize(std::size(kBindings));
  append_addon_rows(table);
}

std::span<const command_info> command_infos() noexcept { return kCommands; }

// Every bound command is handled by run_command as of PR 6 (6f emptied this;
// the folder tree's command is handled as a documented slip, docs/design/12).
std::span<const command_id> pending_commands() noexcept { return {}; }

namespace {
std::atomic<bool> g_addon_commands[3]{};  // by addon_family
}  // namespace

addon_family addon_family_of(command_id id) noexcept {
  switch (id) {
    case open_import:
    case import_now:
      return addon_family::import;
    case search_open:
    case search_similar:
    case search_next_match:
    case search_prev_match:
    case search_this_person:
    case timeline_open:
    case clearout_open:
    case clearout_bin:
    case clearout_keep:
    case clearout_skip:
    case clearout_undo:
    case clearout_keep_like:
      return addon_family::ai;
    default:
      return addon_family::none;
  }
}
bool is_addon_command(command_id id) noexcept {
  return addon_slot_of(id) >= 0 || addon_family_of(id) != addon_family::none;
}
void set_addon_commands_available(addon_family family, bool available) noexcept {
  g_addon_commands[static_cast<int>(family)] = available;
}
bool addon_commands_available(addon_family family) noexcept {
  return family == addon_family::none || g_addon_commands[static_cast<int>(family)].load();
}
bool addon_command_available(command_id id) noexcept {
  if (addon_slot_of(id) >= 0) return addon_command(id) != nullptr;
  return addon_commands_available(addon_family_of(id));
}
void set_addon_commands_available(bool available) noexcept {
  set_addon_commands_available(addon_family::import, available);
}
bool addon_commands_available() noexcept { return addon_commands_available(addon_family::import); }

std::string key_label(key k, std::uint8_t mods) {
  std::string out;
  if (mods & mod_ctrl) out += "Ctrl+";
  if (mods & mod_shift) out += "Shift+";
  if (mods & mod_alt) out += "Alt+";
  if (const char* name = named_key(k)) {
    out += name;
  } else {
    const auto v = static_cast<std::uint16_t>(k);
    if (v >= 0x21 && v <= 0x7E) out.push_back(static_cast<char>(v));
  }
  return out;
}

bool palette_runnable(command_id id) noexcept {
  if (id == none) return false;
  for (const binding& b : live_bindings()) {
    if (b.policy == momentary && (b.command == id || b.release == id)) return false;
    // A tap/hold's hold is not runnable unless it is also the tap (Q/E skip
    // on down and on repeat). The release always needs a key-up.
    if (b.policy == tap_hold && b.release == id) return false;
    if (b.policy == tap_hold && b.hold == id && b.command != id) return false;
  }
  return true;
}

bool command_live_in(command_id id, mode_mask modes) noexcept {
  for (const binding& b : live_bindings()) {
    if (b.command == id && (b.modes & modes) != 0) return true;
  }
  return false;
}

const binding* menu_chord(command_id id) noexcept {
  const auto rows = live_bindings();
  for (const binding& b : rows) {
    if (b.command != id || b.k == key::none || (b.mods & mod_ctrl) == 0) continue;
    const bool shared = std::any_of(rows.begin(), rows.end(), [&](const binding& other) {
      return other.command != id && other.k == b.k && other.mods == b.mods;
    });
    if (!shared) return &b;
  }
  return nullptr;
}

std::string describe_commands() {
  std::string out;
  out.reserve(4096);
  const auto line = [&out](command_id id, mode_mask modes, std::string keys, std::size_t row) {
    const command_info* info = find_command(id);
    if (!info || info->keyless || id == back) return;
    // Ctrl+F stays listed without the AI pack: it is file search then
    // (docs/design/16 "File search", 2026-09-28).
    if (!addon_command_available(id) && id != search_open) return;
    out += std::to_string(static_cast<int>(id));
    out += '\t';
    out += std::to_string(static_cast<int>(modes));
    out += '\t';
    out += info->name;
    out += '\t';
    out += keys;
    out += '\t';
    out += palette_runnable(id) ? '1' : '0';
    out += '\t';
    out += std::to_string(row);
    out += '\n';
  };
  const auto rows = live_bindings();
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const binding& b = rows[i];
    const std::string label = key_label(b.k, b.mods);
    if (b.policy == momentary) {
      line(b.command, b.modes, "hold " + label, i);
    } else if (b.policy == tap_hold) {
      line(b.command, b.modes, label, i);
      line(b.hold, b.modes, "hold " + label, i);
    } else {
      line(b.command, b.modes, label, i);
    }
  }
  return out;
}

const command_info* find_command(command_id id) noexcept {
  if (const int n = addon_slot_of(id); n >= 0) {
    const addon_slots& s = addon_store();
    if (static_cast<std::size_t>(n) < s.rows.size()) return &s.infos[n];
  }
  for (const auto& info : kCommands) {
    if (info.id == id) return &info;
  }
  return nullptr;
}

}  // namespace mv::shell
