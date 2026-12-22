// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shell/key_router.h"

#include <span>

namespace mv::shell {
namespace {

constexpr int slot(key k, std::uint8_t mods, mode m) noexcept {
  return (static_cast<int>(k) * kModCombos + (mods & (kModCombos - 1))) * kModeCount +
         static_cast<int>(m);
}

}  // namespace

mode resolve_mode(const view_state& s) noexcept {
  if (s.gallery_open && !s.popup_open) return mode::gallery;
  // Island mode is in-pane traversal and typeahead (docs/design/16, docs/design/12 2026-09-13):
  // the filmstrip and the gallery. The command bar, the transport, and a `?`
  // flyout's popup HWND are not a mode — A/D still walk the folder, Q/E still
  // skip a clip. Treating them as island was why those keys died until the
  // window was deactivated and the canvas HWND took focus again.
  if (s.focus == focus_kind::filmstrip || s.focus == focus_kind::gallery) {
    return mode::island;
  }
  // Crop is a canvas mode (docs/design/16): it only exists on a still, and the
  // host leaves it when the item changes.
  if (s.crop && s.item == item_kind::still) return mode::crop;
  // docs/plans/edit-refresh.md S3: a canvas tool on a still; layers over browse.
  if (s.tool && s.item == item_kind::still && !s.slideshow) return mode::tool;
  // Issue #579: survey layers over browse on a still (the focused cell is current).
  if (s.survey && s.item == item_kind::still && !s.slideshow && !s.loupe_held) return mode::survey;
  // Trim is a clip mode (docs/design/08, docs/design/16): it layers over video.
  if (s.trim && s.item == item_kind::clip && !s.slideshow) return mode::trim;
  if (s.game && s.item == item_kind::none && !s.popup_open) return mode::runner;
  if (s.loupe_held) return mode::loupe;
  if (s.slideshow) return mode::slideshow;
  // #832 S2: the review's keys, over a still or a clip on an uncovered canvas.
  if (s.review && s.item != item_kind::none && !s.popup_open && !s.settings_open) return mode::review;
  // Issue #416 (was #361): a clip with the strip hidden skims on ← →, playing
  // or paused; with the strip up the arrows walk the folder. Skim layers over
  // video (on_key falls back to the video rows).
  if (s.item == item_kind::clip && !s.filmstrip_visible) return mode::skim;
  if (s.item == item_kind::clip || s.item == item_kind::animation) return mode::video;
  return mode::browse;
}

back_target resolve_back(const view_state& s) noexcept {
  if (s.focus == focus_kind::text) return back_target::blur_text;
  // A `?` / go-to / find flyout closes before anything under it.
  if (s.popup_open) return back_target::popup;
  if (s.settings_open) return back_target::settings;
  // A Live Photo's motion is a moment on top of the still, not a mode: Esc
  // ends it before it touches gallery, slideshow or fullscreen.
  if (s.motion_playing) return back_target::motion;
  // Selected words in a still are the innermost thing on the canvas, as in
  // Photos: Esc deselects before it leaves a pane, the gallery or fullscreen.
  if (s.text_selected) return back_target::text_selection;
  // 6f: an open `?` / go-to / find flyout must close before anything below. It
  // needs its own view_state bit; today a flyout closes on focus loss, which
  // is what canvas_focus causes.
  if (s.crop) return back_target::crop;
  // S3: the tool goes down before the pane closes (its strokes stay).
  if (s.tool && s.item == item_kind::still) return back_target::tool;
  if (s.trim) return back_target::trim;
  if (s.pane_open) return back_target::pane;
  // The gallery covers the canvas like an overlay, so it goes before the
  // window-level states (docs/design/16 "Esc walks out").
  if (s.gallery_open) return back_target::gallery;
  // Issue #578: compare is a view of the still on the canvas, inside the
  // window states; with focus in a strip, Esc returns to the canvas first.
  if (s.item == item_kind::still && s.survey && s.focus == focus_kind::canvas) return back_target::survey;
  if (s.item == item_kind::still && s.compare && s.focus == focus_kind::canvas) {
    return s.compare_pinned ? back_target::compare_unpin : back_target::compare;
  }
  if (s.slideshow) return back_target::slideshow;
  if (s.fullscreen) return back_target::fullscreen;
  // The runner sits on an empty canvas, under every overlay above; Esc leaves
  // it before it moves focus, so one press is enough wherever focus is.
  if (s.game) return back_target::game;
  if (s.focus != focus_kind::canvas) return back_target::canvas_focus;
  // #832 S2: the review is left before the list it is shown in.
  if (s.review) return back_target::review;
  // Milestone H: a result list is a place, not an overlay: the outermost level.
  // Every overlay and window state above goes first (the grid over the list
  // closes, then the next Esc is "Back to folder").
  if (s.list_open) return back_target::result_list;
  return back_target::none;
}

bool blocked_by_strokes(command_id id) noexcept {
  switch (id) {
    case command_id::rotate_ccw:
    case command_id::rotate_cw:
    case command_id::flip_horizontal:
    case command_id::flip_vertical:
      return true;
    default:
      return false;
  }
}

bool blocked_in_tool(command_id id, bool pending) noexcept {
  switch (id) {
    case command_id::rotate_ccw:
    case command_id::rotate_cw:
    case command_id::flip_horizontal:
    case command_id::flip_vertical:
    case command_id::crop_mode:
    case command_id::delete_to_recycle_bin:
      return true;
    case command_id::next:
    case command_id::prev:
    case command_id::first:
    case command_id::last:
    case command_id::skip_back:
    case command_id::skip_forward:
    case command_id::folder_up:
    case command_id::folder_prev:
    case command_id::folder_next:
    case command_id::folder_back:
    case command_id::folder_forward:
    case command_id::next_page:
    case command_id::prev_page:
      return pending;
    default:
      return false;
  }
}

bool blocked_in_review(command_id id) noexcept {
  switch (id) {
    case command_id::open:
    case command_id::open_folder:
    case command_id::reject:
    case command_id::slideshow_start:
    // Nothing leaves its place until the final summary, nor is renamed under
    // the decision's key; nothing new is added to the place under review.
    case command_id::move_to:
    case command_id::move_to_pick:
    case command_id::rename_file:
    case command_id::paste_files:
    case command_id::new_folder:
      return true;
    default:
      return blocked_in_tool(id, true);
  }
}

text_edit text_edit_for(const key_event& e) noexcept {
  if (e.up) return text_edit::none;
  if (e.mods == mod_ctrl) {
    switch (static_cast<std::uint16_t>(e.k)) {
      case 'A': return text_edit::select_all;
      case 'C': return text_edit::copy;
      case 'X': return text_edit::cut;
      case 'V': return text_edit::paste;
      case 'Z': return text_edit::undo;
      default: return text_edit::none;
    }
  }
  if (e.mods == (mod_ctrl | mod_shift) && e.k == char_key('Z')) return text_edit::redo;
  return text_edit::none;
}

key_router::key_router() noexcept { rebuild(live_bindings()); }

void key_router::rebuild(std::span<const binding> rows) noexcept {
  index_.fill(0);
  rows_ = rows.data();
  row_count_ = rows.size();
  held_ = {};
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const binding& b = rows[i];
    if (static_cast<int>(b.k) <= 0 || static_cast<int>(b.k) >= kKeyCount) continue;
    for (int m = 0; m < kModeCount; ++m) {
      if ((b.modes & (1 << m)) == 0) continue;
      auto& cell = index_[static_cast<std::size_t>(slot(b.k, b.mods, static_cast<mode>(m)))];
      // First row wins; duplicates are a table bug the tests reject. The table
      // size is static_asserted below 255 in command_table.cpp.
      if (cell == 0) cell = static_cast<std::uint8_t>(i + 1);
    }
  }
}

const binding* key_router::lookup(key k, std::uint8_t mods, mode m) const noexcept {
  if (static_cast<int>(k) <= 0 || static_cast<int>(k) >= kKeyCount) return nullptr;
  if (mods >= kModCombos || m >= mode::count) return nullptr;
  if (!rows_ || row_count_ == 0) return nullptr;
  const auto cell = index_[static_cast<std::size_t>(slot(k, mods, m))];
  if (cell == 0 || cell > row_count_) return nullptr;
  return &rows_[cell - 1u];
}

key_router::held* key_router::find_held(key k) noexcept {
  for (auto& h : held_) {
    if (h.row && h.k == k) return &h;
  }
  return nullptr;
}

key_router::held* key_router::claim_held(key k) noexcept {
  if (auto* existing = find_held(k)) return existing;
  for (auto& h : held_) {
    if (!h.row) return &h;
  }
  return nullptr;
}

std::size_t key_router::cancel_holds(std::span<command_id> released) noexcept {
  std::size_t n = 0;
  for (auto& h : held_) {
    if (!h.row) continue;
    // A momentary key always owes its release. A tap/hold owes one only once
    // it became a hold; an unfinished tap is dropped rather than fired. A plain
    // repeat row (a pinned walk) owes nothing.
    const bool owed = h.momentary || (h.repeated && h.release != command_id::none);
    if (owed && n < released.size()) released[n++] = h.release;
    h = held{};
  }
  return n;
}

route key_router::on_key(const key_event& e, const view_state& s) noexcept {
  if (e.up) {
    held* h = find_held(e.k);
    if (!h) return {};
    const held was = *h;
    *h = held{};
    if (was.momentary) return {was.release, back_target::none, true};
    // A plain repeat row owes nothing on key-up: the up is not handled, as before.
    if (was.release == command_id::none) return {};
    // Tap already ran on down. A hold owes its settle; a tap does not.
    return {was.repeated ? was.release : command_id::none, back_target::none, true};
  }

  // Settings owns keyboard input all the way through XAML dispatch. Its
  // PreviewKeyDown captures bindings; Esc cancels capture before closing it.
  // ContentPreTranslateMessage returning false does not mean XAML declined it.
  if (s.settings_open) return {};

  // A focused pane owns its keys (arrows walk it, Enter opens); Esc returns to the
  // canvas (docs/design/16 "Pane": in-pane traversal, Esc returns).
  if (s.focus == focus_kind::pane) {
    if (e.k == key::escape && e.mods == mod_none && !e.repeat) {
      return {command_id::back, back_target::canvas_focus, true};
    }
    return {};
  }

  // A text control owns every key except the one that leaves it.
  if (s.focus == focus_kind::text) {
    if (e.k == key::escape && e.mods == mod_none && !e.repeat) {
      return {command_id::back, back_target::blur_text, true};
    }
    return {};
  }

  if (e.k == key::escape && e.mods == mod_none) {
    // A held Esc must not walk out of three levels at once.
    if (e.repeat) return {};
    const back_target target = resolve_back(s);
    // Nothing to leave: not handled, and certainly not a quit. The key goes
    // on to whatever is focused (a flyout closes itself on Esc).
    if (target == back_target::none) return {};
    return {command_id::back, target, true};
  }

  // A hold keeps its command until its key-up, whatever the mode does
  // meanwhile (issue #416: a held → skims a clip with the strip hidden; if T
  // shows the strip mid-hold the mode drops back to video, where → walks, and
  // the next repeat must not change the item — and a → held as a walk with
  // the strip up stays a walk if T hides it). Tap/hold rows and plain repeat
  // rows both record the hold; momentary rows are their own case below.
  if (e.repeat) {
    if (held* h = find_held(e.k); h && !h->momentary && h->hold != command_id::none) {
      h->repeated = true;
      // S3: a walk held from before a stroke landed stops once strokes are
      // pending (the refusal was said at the press that started it, if any).
      if (resolve_mode(s) == mode::tool && blocked_in_tool(h->hold, s.tool_pending)) {
        return {command_id::none, back_target::none, true};
      }
      return {h->hold, back_target::none, true};
    }
  }

  const mode m = resolve_mode(s);
  const binding* b = lookup(e.k, e.mods, m);
  // Gallery navigation is available immediately after G, regardless of which
  // HWND still has focus. Other letters remain available for typeahead.
  if (m == mode::gallery && (e.mods & (mod_ctrl | mod_alt)) == 0 &&
      static_cast<std::uint16_t>(e.k) >= 0x21 &&
      static_cast<std::uint16_t>(e.k) <= 0x7E) {
    // Check the resolved command, not its default key: Settings may remap it.
    if (!b) return {};
    switch (b->command) {
      case command_id::gallery_up:
      case command_id::gallery_down:
      case command_id::gallery_open_selected:
      case command_id::gallery_larger:
      case command_id::gallery_smaller:
      case command_id::prev:
      case command_id::next:
      case command_id::toggle_gallery:
      case command_id::fullscreen:
      case command_id::help:
      case command_id::typeahead:
        break;
      default: return {};
    }
  }
  // Review note 38 / docs/design/12 2026-09-13: with the strip or the gallery focused,
  // a character typed without Ctrl or Alt is typeahead, not a command — so
  // letter bindings added later cannot eat it either. Named keys (F3, arrows)
  // and chords (Ctrl+O) still route. Command-bar and transport focus is not
  // this case; those keys belong to the mode underneath.
  if (const auto raw = static_cast<std::uint16_t>(e.k);
      m == mode::island && (e.mods & (mod_ctrl | mod_alt)) == 0 && raw >= 0x21 && raw <= 0x7E) {
    return {};
  }
  if (!b && m == mode::loupe) {
    // The loupe layers over the mode underneath: only the arrows (and Z / \)
    // mean something else while Z is held. Space, marks, Delete and transport
    // keep working mid-cull.
    view_state under = s;
    under.loupe_held = false;
    const mode under_mode = resolve_mode(under);
    b = lookup(e.k, e.mods, under_mode);
    if (!b && under_mode == mode::skim) b = lookup(e.k, e.mods, mode::video);
  }
  if (!b && m == mode::skim) {
    // Skim layers over video: only ← → differ (issue #416).
    b = lookup(e.k, e.mods, mode::video);
  }
  if (!b && m == mode::trim) {
    // Trim layers over video like the loupe over browse: the transport keys
    // keep working while the markers are set (docs/design/08 "preview the cut").
    b = lookup(e.k, e.mods, mode::video);
  }
  if (!b && m == mode::tool) {
    // S3: a tool layers over browse: only what the tool changes has a kTool
    // row; everything else is the still's own key.
    b = lookup(e.k, e.mods, mode::browse);
  }
  if (!b && m == mode::review) {
    // #832 S2: the review layers over the item's own mode (M unmutes a clip,
    // Space plays it, 1 zooms a still).
    view_state under = s;
    under.review = false;
    const mode under_mode = resolve_mode(under);
    b = lookup(e.k, e.mods, under_mode);
    if (!b && under_mode == mode::skim) b = lookup(e.k, e.mods, mode::video);
  }
  // #832 S2: whichever row answered, review mode refuses what would walk away
  // from the item under review or move it before the final summary.
  if (b && m == mode::review && blocked_in_review(b->command)) return {command_id::none, back_target::none, true};
  if (!b && m == mode::survey) {
    // Issue #579: survey layers over browse like a tool: ratings, labels, X
    // and U act on the focused cell, which the host keeps current.
    b = lookup(e.k, e.mods, mode::browse);
  }
  if (!b) return {};
  // Issue #579: walking the folder, turning or binning the photo would pull
  // the current still out of the grid; survey refuses them as a tool with
  // strokes does.
  if (m == mode::survey && blocked_in_tool(b->command, true)) {
    route r{command_id::none, back_target::none, true};
    r.blocked = !e.repeat;
    return r;
  }
  // S3: whichever row answered (a kTool row, an all-modes row such as A / D, or
  // browse underneath), tool mode refuses what would wipe or walk away from
  // the strokes.
  if (m == mode::tool && blocked_in_tool(b->command, s.tool_pending)) {
    route r{command_id::none, back_target::none, true};
    r.blocked = !e.repeat;  // say why once, not per typematic repeat
    return r;
  }

  switch (b->policy) {
    case repeat_policy::edge:
      if (e.repeat) return {};
      return {b->command, back_target::none, true};
    case repeat_policy::repeat: {
      // Pin the command for the rest of the hold (above). A fifth held key
      // is not tracked; it still routes, per event, through the mode.
      if (held* h = claim_held(e.k); h && !h->momentary) {
        *h = held{b, e.k, b->command, command_id::none, false, e.repeat};
      }
      return {b->command, back_target::none, true};
    }
    case repeat_policy::momentary: {
      if (e.repeat && find_held(e.k)) return {command_id::none, back_target::none, true};
      held* h = claim_held(e.k);
      if (!h) return {};  // four keys already held; a fifth hold is not tracked
      *h = held{b, e.k, command_id::none, b->release, true, false};
      return {b->command, back_target::none, true};
    }
    case repeat_policy::tap_hold: {
      held* h = find_held(e.k);
      if (h && h->row == b && e.repeat) {
        h->repeated = true;
        return {b->hold, back_target::none, true};
      }
      h = claim_held(e.k);
      if (!h) return {};
      // Tap fires on the down edge so Q/E skip without waiting for key-up.
      // The first typematic repeat makes it a hold; a repeat with no recorded
      // down (focus arrived mid-hold) starts the hold from here.
      *h = held{b, e.k, b->hold, b->release, false, e.repeat};
      if (!e.repeat) return {b->command, back_target::none, true};
      return {b->hold, back_target::none, true};
    }
  }
  return {};
}

}  // namespace mv::shell
