// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstring>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "core/json.h"
#include "shell/commands.h"
#include "shell/key_router.h"
#include "shell/keymap.h"

using namespace mv::shell;

namespace {

key_event down(key k, std::uint8_t mods = mod_none) { return {k, mods, false, false}; }
key_event rep(key k, std::uint8_t mods = mod_none) { return {k, mods, true, false}; }
key_event up(key k, std::uint8_t mods = mod_none) { return {k, mods, false, true}; }

view_state still() {
  view_state s;
  s.item = item_kind::still;
  return s;
}

view_state clip() {
  view_state s;
  s.item = item_kind::clip;
  return s;
}

}  // namespace

TEST_CASE("no two bindings share a key, modifiers and mode", "[shell][commands]") {
  std::set<std::tuple<int, int, int>> seen;
  for (const auto& b : default_bindings()) {
    // Issue #408: the retired `B` keeps a placeholder row (saved rebinds name
    // rows by index), with no key and no mode, so it can never route.
    if (is_retired_command(static_cast<int>(b.command))) {
      REQUIRE(b.k == key::none);
      REQUIRE(b.modes == 0);
      continue;
    }
    REQUIRE(b.modes != 0);
    REQUIRE(b.command != command_id::none);
    // PR 7: Open RAW / Open JPEG ship listed but unbound (docs/design/04, docs/design/16);
    // so do issue #206's Show next kind and the right column's wider / narrower
    // (docs/plans/edit-refresh.md S1), and docs/plans/albums.md's Album from folder.
    if (b.k == key::none) {
      REQUIRE((b.command == command_id::open_raw || b.command == command_id::open_jpeg ||
               b.command == command_id::kind_filter_next || b.command == command_id::pane_wider ||
               b.command == command_id::pane_narrower ||
               b.command == command_id::auto_enhance || b.command == command_id::tool_red_eye ||
               b.command == command_id::tool_extend || b.command == command_id::tool_faces ||
               b.command == command_id::album_from_folder || b.command == command_id::clearout_open));
      continue;
    }
    for (int m = 0; m < kModeCount; ++m) {
      if ((b.modes & (1 << m)) == 0) continue;
      INFO("key " << static_cast<int>(b.k) << " mods " << int(b.mods) << " mode " << m);
      REQUIRE(seen.insert({static_cast<int>(b.k), b.mods, m}).second);
    }
  }
}

TEST_CASE("every command is bound unless it is island-only", "[shell][commands]") {
  std::set<int> bound;
  for (const auto& b : default_bindings()) {
    bound.insert(static_cast<int>(b.command));
    if (b.hold != command_id::none) bound.insert(static_cast<int>(b.hold));
    if (b.release != command_id::none) bound.insert(static_cast<int>(b.release));
    if (b.policy == repeat_policy::tap_hold) {
      REQUIRE(b.hold != command_id::none);
      REQUIRE(b.release != command_id::none);
    }
    if (b.policy == repeat_policy::momentary) REQUIRE(b.release != command_id::none);
  }
  for (const auto& info : command_infos()) {
    INFO(info.name);
    REQUIRE((info.keyless || bound.count(static_cast<int>(info.id)) == 1));
  }
}

TEST_CASE("command ids are dense, named and unique", "[shell][commands]") {
  std::set<std::string> names;
  std::set<int> ids;
  for (const auto& info : command_infos()) {
    const int id = static_cast<int>(info.id);
    REQUIRE(id > 0);
    REQUIRE(id < kCommandCount);
    REQUIRE_FALSE(is_reserved_notification(id));
    // A retired id may keep a named row so the wire enum stays documented, but
    // only a keyless one: it is never bound, listed in Settings, or shown by `?`.
    if (is_retired_command(id)) REQUIRE(info.keyless);
    REQUIRE(std::strlen(info.name) > 0);
    REQUIRE(names.insert(info.name).second);
    REQUIRE(ids.insert(id).second);
    REQUIRE(find_command(info.id) == &info);
  }
  // Every id below count is either a command or a reserved wire notification.
  for (int id = 1; id < kCommandCount; ++id) {
    INFO("id " << id);
    // `palette` (76) is retired since the Ctrl+K palette was dropped
    // (docs/design/12 2026-09-13); it keeps its value so later ids do not shift.
    REQUIRE((ids.count(id) == 1 || is_reserved_notification(id) || is_retired_command(id)));
  }
  for (const auto& b : default_bindings()) REQUIRE(find_command(b.command) != nullptr);
}

TEST_CASE("the PR 3-5 island command ids keep their wire values", "[shell][commands]") {
  REQUIRE(static_cast<int>(command_id::open) == 1);
  REQUIRE(static_cast<int>(command_id::fit) == 2);
  REQUIRE(static_cast<int>(command_id::zoom_preset) == 6);
  REQUIRE(static_cast<int>(command_id::prev) == 9);
  REQUIRE(static_cast<int>(command_id::next) == 10);
  REQUIRE(static_cast<int>(command_id::gallery_activate) == 14);
  REQUIRE(static_cast<int>(command_id::toggle_filmstrip) == 17);
  REQUIRE(static_cast<int>(command_id::back) == 21);
  REQUIRE(static_cast<int>(command_id::clipping) == 46);
  REQUIRE(static_cast<int>(command_id::help) == 75);
  REQUIRE(static_cast<int>(command_id::reveal_in_explorer) == 80);
  REQUIRE(static_cast<int>(command_id::open_settings) == 84);
}

TEST_CASE("B no longer cycles a canvas background", "[shell][commands]") {
  // Issue #408: every screen is the theme's background; there is nothing to cycle.
  key_router r;
  for (const mode m : {mode::browse, mode::video}) {
    const binding* b = r.lookup(char_key('B'), mod_none, m);
    REQUIRE((b == nullptr || !is_retired_command(static_cast<int>(b->command))));
  }
  REQUIRE(find_command(command_id::retired_background) != nullptr);
  REQUIRE(find_command(command_id::retired_background)->keyless);
}

TEST_CASE("number row is zoom, never rating", "[shell][commands]") {
  key_router r;
  REQUIRE(r.lookup(char_key('0'), mod_none, mode::browse)->command == command_id::fit);
  REQUIRE(r.lookup(char_key('1'), mod_none, mode::browse)->command == command_id::one_to_one);
  REQUIRE(r.lookup(char_key('2'), mod_none, mode::browse)->command == command_id::zoom_200);
  REQUIRE(r.lookup(char_key('3'), mod_none, mode::browse)->command == command_id::zoom_400);
  REQUIRE(r.lookup(char_key('4'), mod_none, mode::browse)->command == command_id::fill);
  REQUIRE(r.lookup(char_key('0'), mod_ctrl, mode::browse)->command == command_id::reset_view);
}

TEST_CASE("PR 5 transport keys are table rows in video mode only", "[shell][router]") {
  key_router r;
  REQUIRE(r.lookup(char_key('A'), mod_none, mode::video)->command == command_id::prev);
  REQUIRE(r.lookup(char_key('D'), mod_none, mode::video)->command == command_id::next);
  REQUIRE(r.lookup(char_key('J'), mod_none, mode::video)->command == command_id::jump_back);
  REQUIRE(r.lookup(char_key('K'), mod_none, mode::video)->command == command_id::pause);
  REQUIRE(r.lookup(char_key('L'), mod_none, mode::video)->command == command_id::jump_forward);
  REQUIRE(r.lookup(char_key(','), mod_none, mode::video)->command == command_id::frame_back);
  REQUIRE(r.lookup(char_key('.'), mod_none, mode::video)->command == command_id::frame_forward);
  REQUIRE(r.lookup(char_key('Q'), mod_none, mode::video)->command == command_id::skim_back);
  REQUIRE(r.lookup(char_key('E'), mod_none, mode::video)->command == command_id::skim_forward);
  REQUIRE(r.lookup(char_key('Q'), mod_shift, mode::video)->command == command_id::rate_down);
  REQUIRE(r.lookup(char_key('E'), mod_shift, mode::video)->command == command_id::rate_up);
  // Q/E on a still fall through to the island rather than being swallowed.
  REQUIRE(r.lookup(char_key('Q'), mod_none, mode::browse) == nullptr);
  REQUIRE(r.lookup(char_key('E'), mod_none, mode::browse) == nullptr);
  const auto q = r.on_key(down(char_key('Q')), still());
  REQUIRE_FALSE(q.handled);
}

TEST_CASE("mode is derived from state, not remembered", "[shell][router]") {
  view_state s;
  REQUIRE(resolve_mode(s) == mode::browse);
  s.item = item_kind::clip;
  REQUIRE(resolve_mode(s) == mode::video);
  s.item = item_kind::animation;
  REQUIRE(resolve_mode(s) == mode::video);
  s.slideshow = true;
  REQUIRE(resolve_mode(s) == mode::slideshow);
  s.focus = focus_kind::filmstrip;
  REQUIRE(resolve_mode(s) == mode::island);
  // Command bar, transport and a flyout HWND are not a mode: A/D and Q/E
  // still do what they do on the canvas.
  s.focus = focus_kind::command_bar;
  REQUIRE(resolve_mode(s) == mode::slideshow);
  s.slideshow = false;
  s.item = item_kind::clip;
  REQUIRE(resolve_mode(s) == mode::video);
  s.focus = focus_kind::transport;
  REQUIRE(resolve_mode(s) == mode::video);
  s.focus = focus_kind::gallery;
  REQUIRE(resolve_mode(s) == mode::island);
}

TEST_CASE("F11 toggles fullscreen across viewing modes without repeating", "[shell][router]") {
  for (const auto focus : {focus_kind::canvas, focus_kind::command_bar,
                           focus_kind::filmstrip, focus_kind::gallery, focus_kind::transport}) {
    key_router r;
    auto s = still();
    s.focus = focus;
    for (const bool gallery : {false, true}) {
      s.gallery_open = gallery;
      REQUIRE(r.on_key(down(key::f11), s).command == command_id::fullscreen);
      REQUIRE_FALSE(r.on_key(rep(key::f11), s).handled);
    }
    s.focus = focus_kind::text;
    REQUIRE_FALSE(r.on_key(down(key::f11), s).handled);
  }
}

TEST_CASE("Settings owns shortcuts and Escape until XAML dispatch completes", "[shell][router]") {
  key_router r;
  for (const auto focus : {focus_kind::canvas, focus_kind::command_bar, focus_kind::filmstrip,
                           focus_kind::gallery, focus_kind::transport, focus_kind::text}) {
    auto s = clip();
    s.focus = focus;
    s.settings_open = true;
    s.fullscreen = true;
    s.gallery_open = true;
    s.slideshow = true;
    // Existing viewer bindings must neither run nor eat a replacement chord.
    for (const auto& b : default_bindings()) {
      REQUIRE_FALSE(r.on_key(down(b.k, b.mods), s).handled);
      REQUIRE_FALSE(r.on_key(rep(b.k, b.mods), s).handled);
    }
    REQUIRE_FALSE(r.on_key(down(key::escape), s).handled);
    s.settings_open = false;
    s.focus = focus_kind::canvas;
    REQUIRE(r.on_key(down(key::f11), s).command == command_id::fullscreen);
  }
}

TEST_CASE("entering Settings can release active viewer holds without firing taps", "[shell][router]") {
  key_router r;
  REQUIRE(r.on_key(down(char_key('Z')), still()).command == command_id::loupe);
  REQUIRE(r.on_key(down(char_key('Q')), clip()).handled);
  command_id released[key_router::kHeldSlots]{};
  REQUIRE(r.cancel_holds(released) == 1);
  REQUIRE(released[0] == command_id::loupe_release);
  auto s = clip();
  s.settings_open = true;
  REQUIRE_FALSE(r.on_key(up(char_key('Q')), s).handled);
  REQUIRE_FALSE(r.on_key(up(char_key('Z')), s).handled);
}

TEST_CASE("gallery thumbnail sizing has its own defaults and supports remapping", "[shell][router]") {
  key_router r;
  r.rebuild(default_bindings());
  auto s = still();
  s.gallery_open = true;
  for (const auto focus : {focus_kind::canvas, focus_kind::gallery, focus_kind::command_bar}) {
    s.focus = focus;
    REQUIRE(r.on_key(down(char_key('+')), s).command == command_id::gallery_larger);
    REQUIRE(r.on_key(down(char_key('=')), s).command == command_id::gallery_larger);
    REQUIRE(r.on_key(rep(char_key('-')), s).command == command_id::gallery_smaller);
  }
  s.focus = focus_kind::text;
  REQUIRE_FALSE(r.on_key(down(char_key('+')), s).handled);
  REQUIRE(r.on_key(down(char_key('+')), still()).command == command_id::zoom_in);
  REQUIRE(r.on_key(down(char_key('-')), still()).command == command_id::zoom_out);
  auto show = still();
  show.slideshow = true;
  REQUIRE(r.on_key(down(char_key('+')), show).command == command_id::slideshow_faster);

  // A Settings remap to a letter must not be swallowed by gallery typeahead.
  std::vector<binding> remapped(default_bindings().begin(), default_bindings().end());
  for (auto& b : remapped) {
    if (b.command == command_id::gallery_larger && b.k == char_key('+')) b.k = char_key('U');
  }
  r.rebuild(remapped);
  s.focus = focus_kind::gallery;
  REQUIRE(r.on_key(down(char_key('U')), s).command == command_id::gallery_larger);
  REQUIRE_FALSE(r.on_key(down(char_key('+')), s).handled);
}

TEST_CASE("visible gallery owns row navigation and Enter before focus moves", "[shell][router]") {
  key_router r;
  for (const auto focus : {focus_kind::canvas, focus_kind::command_bar,
                           focus_kind::gallery, focus_kind::filmstrip}) {
    auto s = clip();
    s.gallery_open = true;
    s.focus = focus;
    REQUIRE(resolve_mode(s) == mode::gallery);
    REQUIRE(r.on_key(down(char_key('W')), s).command == command_id::gallery_up);
    REQUIRE(r.on_key(rep(char_key('S')), s).command == command_id::gallery_down);
    REQUIRE(r.on_key(down(key::up), s).command == command_id::gallery_up);
    REQUIRE(r.on_key(down(key::down), s).command == command_id::gallery_down);
    REQUIRE(r.on_key(down(char_key('A')), s).command == command_id::prev);
    REQUIRE(r.on_key(down(char_key('D')), s).command == command_id::next);
    REQUIRE(r.on_key(down(key::enter), s).command == command_id::gallery_open_selected);
    REQUIRE_FALSE(r.on_key(rep(key::enter), s).handled);
    s.focus = focus_kind::text;
    REQUIRE_FALSE(r.on_key(down(char_key('W')), s).handled);
    REQUIRE_FALSE(r.on_key(down(key::enter), s).handled);
  }
  // PR 29 (docs/design/20): outside the gallery, Enter opens the Edit workspace.
  REQUIRE(r.on_key(down(key::enter), still()).command == command_id::edit_workspace);
  REQUIRE(r.on_key(down(key::enter), clip()).command == command_id::edit_workspace);
  REQUIRE(r.on_key(down(key::f5), still()).command == command_id::slideshow_start);
  REQUIRE(r.on_key(down(key::f5), clip()).command == command_id::slideshow_start);
  // No default Enter binding can start fullscreen or a slideshow in any mode.
  // PR 10: Enter also commits a crop, in crop mode only. PR 13: and saves a
  // keyframe trim, in trim mode only. PR 29: and opens the Edit workspace in
  // browse and video. S3 (docs/plans/edit-refresh.md): and applies a canvas tool.
  // Issue #579: and opens survey's focused cell, in survey only.
  for (const auto& b : default_bindings()) {
    if (b.k != key::enter || b.mods != mod_none) continue;
    REQUIRE((b.command == command_id::gallery_open_selected ||
             (b.command == command_id::crop_commit && b.modes == kCrop) ||
             (b.command == command_id::trim_keyframe && b.modes == kTrim) ||
             (b.command == command_id::edit_workspace && b.modes == (kBrowse | kVideo)) ||
             (b.command == command_id::tool_apply && b.modes == kTool) ||
             (b.command == command_id::survey_open && b.modes == kSurvey)));
  }
}

TEST_CASE("PR 10: rotate, flip and crop mode route on a still", "[shell][router]") {
  key_router r;
  auto s = still();
  REQUIRE(r.on_key(down(char_key('[')), s).command == command_id::rotate_ccw);
  REQUIRE(r.on_key(down(char_key(']')), s).command == command_id::rotate_cw);
  REQUIRE(r.on_key(down(char_key('H')), s).command == command_id::flip_horizontal);
  REQUIRE(r.on_key(down(char_key('V')), s).command == command_id::flip_vertical);
  // Edge only: a held `]` is one write, not a spin.
  REQUIRE_FALSE(r.on_key(rep(char_key(']')), s).handled);
  REQUIRE(r.on_key(down(char_key('C'), mod_shift), s).command == command_id::crop_mode);
  REQUIRE(r.on_key(down(char_key('S'), mod_ctrl), s).command == command_id::export_image);
  REQUIRE(r.on_key(down(char_key('Z'), mod_ctrl), s).command == command_id::undo_edit);
  REQUIRE(r.on_key(down(char_key('R'), mod_ctrl), s).command == command_id::reset_edits);
  // A clip keeps `[` `]` for trim (PR 13): nothing until trim is armed.
  REQUIRE_FALSE(r.on_key(down(char_key(']')), clip()).handled);

  s.crop = true;
  REQUIRE(resolve_mode(s) == mode::crop);
  REQUIRE(r.on_key(down(key::left), s).command == command_id::crop_move_left);
  REQUIRE(r.on_key(rep(key::down), s).command == command_id::crop_move_down);
  REQUIRE(r.on_key(down(key::right, mod_shift), s).command == command_id::crop_wider);
  REQUIRE(r.on_key(down(char_key('.')), s).command == command_id::straighten_cw);
  REQUIRE(r.on_key(down(char_key(',')), s).command == command_id::straighten_ccw);
  REQUIRE(r.on_key(down(key::enter), s).command == command_id::crop_commit);
  REQUIRE(r.on_key(down(char_key(']')), s).command == command_id::rotate_cw);
  // Walking away would discard the crop: A/D do nothing in crop mode.
  REQUIRE_FALSE(r.on_key(down(char_key('D')), s).handled);
  REQUIRE_FALSE(r.on_key(down(char_key('G')), s).handled);
  // Esc walks out of crop first.
  const route esc = r.on_key(down(key::escape), s);
  REQUIRE(esc.command == command_id::back);
  REQUIRE(esc.back == back_target::crop);
  // Crop is a still's mode: a stale flag on a clip does not capture arrows.
  auto c = clip();
  c.crop = true;
  REQUIRE(resolve_mode(c) == mode::video);
}

TEST_CASE("Space: next on a still, play/pause on a clip, pause in a slideshow", "[shell][router]") {
  key_router r;
  REQUIRE(r.on_key(down(key::space), still()).command == command_id::next);
  REQUIRE(r.on_key(down(key::space), view_state{}).command == command_id::next);
  REQUIRE(r.on_key(down(key::space), clip()).command == command_id::play_pause);
  view_state show = clip();
  show.slideshow = true;
  REQUIRE(r.on_key(down(key::space), show).command == command_id::slideshow_pause);
  // The slideshow lands on a still: Space still pauses the slideshow and does
  // not reach a clip that is no longer there.
  show.item = item_kind::still;
  REQUIRE(r.on_key(down(key::space), show).command == command_id::slideshow_pause);
  show.slideshow = false;
  REQUIRE(r.on_key(down(key::space), show).command == command_id::next);
  REQUIRE(r.on_key(down(key::backspace), show).command == command_id::prev);
}

TEST_CASE("Esc walks out and never quits", "[shell][router]") {
  key_router r;
  view_state s = still();
  // Nothing to leave: unhandled, so the window stays open.
  auto none = r.on_key(down(key::escape), s);
  REQUIRE_FALSE(none.handled);
  REQUIRE(none.command == command_id::none);

  s.fullscreen = true;
  s.slideshow = true;
  s.gallery_open = true;
  s.pane_open = true;
  s.crop = true;
  s.focus = focus_kind::filmstrip;
  const back_target order[] = {back_target::crop, back_target::pane, back_target::gallery,
                               back_target::slideshow, back_target::fullscreen,
                               back_target::canvas_focus};
  for (const auto want : order) {
    const auto got = r.on_key(down(key::escape), s);
    REQUIRE(got.handled);
    REQUIRE(got.command == command_id::back);
    REQUIRE(got.back == want);
    switch (want) {
      case back_target::crop: s.crop = false; break;
      case back_target::pane: s.pane_open = false; break;
      case back_target::gallery: s.gallery_open = false; break;
      case back_target::slideshow: s.slideshow = false; break;
      case back_target::fullscreen: s.fullscreen = false; break;
      case back_target::canvas_focus: s.focus = focus_kind::canvas; break;
      default: break;
    }
  }
  REQUIRE_FALSE(r.on_key(down(key::escape), s).handled);

  s.fullscreen = true;
  s.slideshow = true;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::slideshow);
  // Held Esc does not walk out a second level.
  REQUIRE(r.on_key(rep(key::escape), s).command == command_id::none);
}

TEST_CASE("Esc in a result list is Back to folder, after everything over it",
          "[shell][router]") {
  key_router r;
  view_state s = clip();
  s.list_open = true;
  // From the viewer: one Esc goes back to the folder.
  auto esc = r.on_key(down(key::escape), s);
  REQUIRE(esc.handled);
  REQUIRE(esc.command == command_id::back);
  REQUIRE(esc.back == back_target::result_list);
  // A held Esc does not leave the list on typematic repeat.
  REQUIRE(r.on_key(rep(key::escape), s).command == command_id::none);

  // The grid over the list closes first; fullscreen and focus go before it too.
  s.gallery_open = true;
  s.fullscreen = true;
  s.focus = focus_kind::filmstrip;
  const back_target order[] = {back_target::gallery, back_target::fullscreen,
                               back_target::canvas_focus, back_target::result_list};
  for (const auto want : order) {
    const auto got = r.on_key(down(key::escape), s);
    REQUIRE(got.back == want);
    switch (want) {
      case back_target::gallery: s.gallery_open = false; break;
      case back_target::fullscreen: s.fullscreen = false; break;
      case back_target::canvas_focus: s.focus = focus_kind::canvas; break;
      case back_target::result_list: s.list_open = false; break;
      default: break;
    }
  }
  // Back in the folder: nothing left to leave.
  REQUIRE_FALSE(r.on_key(down(key::escape), s).handled);

  // A text field (the metadata pane's) and a popup still own Esc first.
  s.list_open = true;
  s.focus = focus_kind::text;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::blur_text);
  s.focus = focus_kind::canvas;
  s.popup_open = true;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::popup);
  s.popup_open = false;
  s.settings_open = true;
  REQUIRE(resolve_back(s) == back_target::settings);
}

TEST_CASE("Esc deselects text in a still before it leaves anything", "[shell][router]") {
  // Text in images (shell/text_select.h): selected words are the innermost
  // level on the canvas; a popup or Settings over them still closes first.
  key_router r;
  view_state s;
  s.text_selected = true;
  s.pane_open = true;
  s.gallery_open = true;
  s.fullscreen = true;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::text_selection);
  s.text_selected = false;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::pane);
  s.text_selected = true;
  s.settings_open = true;
  REQUIRE(resolve_back(s) == back_target::settings);
  s.settings_open = false;
  s.popup_open = true;
  REQUIRE(resolve_back(s) == back_target::popup);
}

TEST_CASE("a focused text control owns every key but Esc", "[shell][router]") {
  key_router r;
  view_state s = still();
  s.focus = focus_kind::text;
  s.fullscreen = true;
  for (const auto k : {key::left, key::space, char_key('D'), char_key('0'), key::f3,
                       key::del, key::enter}) {
    REQUIRE_FALSE(r.on_key(down(k), s).handled);
  }
  REQUIRE_FALSE(r.on_key(down(char_key('O'), mod_ctrl), s).handled);
  const auto esc = r.on_key(down(key::escape), s);
  REQUIRE(esc.handled);
  REQUIRE(esc.back == back_target::blur_text);
}

// Owner, 2026-09-27: "Cmd+A / Ctrl+A in the search bar selects the text."
TEST_CASE("a focused text field gets the editing chords; the canvas keeps its commands",
          "[shell][router]") {
  key_router r;
  struct chord {
    key_event e;
    text_edit edit;
  };
  const chord chords[] = {
      {down(char_key('A'), mod_ctrl), text_edit::select_all},
      {down(char_key('C'), mod_ctrl), text_edit::copy},
      {down(char_key('X'), mod_ctrl), text_edit::cut},
      {down(char_key('V'), mod_ctrl), text_edit::paste},
      {down(char_key('Z'), mod_ctrl), text_edit::undo},
      {down(char_key('Z'), mod_ctrl | mod_shift), text_edit::redo},
  };
  for (const view_state base : {still(), clip()}) {
    view_state s = base;
    s.gallery_open = true;  // a text field while the grid is up
    s.focus = focus_kind::text;
    for (const chord& c : chords) {
      // Not the app's command (Ctrl+A would be Mark all, Ctrl+C Copy, Ctrl+Z
      // Undo edit): not handled, so the key goes on to the field.
      const route routed = r.on_key(c.e, s);
      REQUIRE(routed.command == command_id::none);
      REQUIRE_FALSE(routed.handled);
      REQUIRE(text_edit_for(c.e) == c.edit);
    }
    // Word and line navigation belong to the field as well.
    const std::uint8_t navigation_mods[] = {mod_none, mod_shift, mod_ctrl, mod_ctrl | mod_shift};
    for (const std::uint8_t mods : navigation_mods) {
      for (const key k : {key::left, key::right, key::home, key::end, key::backspace, key::del}) {
        REQUIRE_FALSE(r.on_key(down(k, mods), s).handled);
      }
    }
    // Esc still leaves the field first, before the gallery under it.
    const route esc = r.on_key(down(key::escape), s);
    REQUIRE(esc.command == command_id::back);
    REQUIRE(esc.back == back_target::blur_text);
  }
  // With no text field focused the same chords are the viewer's own again.
  const view_state canvas = still();
  REQUIRE(r.on_key(down(char_key('A'), mod_ctrl), canvas).command == command_id::mark_all);
  REQUIRE(r.on_key(down(char_key('C'), mod_ctrl), canvas).command == command_id::copy_clipboard);
  REQUIRE(r.on_key(down(char_key('Z'), mod_ctrl), canvas).command == command_id::undo_edit);
  // Only the chords: plain letters, Alt chords and key-ups are not edits.
  REQUIRE(text_edit_for(down(char_key('A'))) == text_edit::none);
  REQUIRE(text_edit_for(down(char_key('A'), mod_ctrl | mod_alt)) == text_edit::none);
  REQUIRE(text_edit_for(down(char_key('A'), mod_ctrl | mod_shift)) == text_edit::none);
  REQUIRE(text_edit_for(key_event{char_key('A'), mod_ctrl, false, true}) == text_edit::none);
  REQUIRE(text_edit_for(down(char_key('O'), mod_ctrl)) == text_edit::none);
}

TEST_CASE("island focus keeps in-pane traversal and still takes global keys", "[shell][router]") {
  key_router r;
  view_state s = still();
  s.focus = focus_kind::filmstrip;
  // The strip's own KeyDown handles these; the router must not also step.
  REQUIRE_FALSE(r.on_key(down(key::left), s).handled);
  REQUIRE_FALSE(r.on_key(down(key::right), s).handled);
  REQUIRE_FALSE(r.on_key(down(key::space), s).handled);
  REQUIRE_FALSE(r.on_key(down(key::enter), s).handled);
  REQUIRE_FALSE(r.on_key(down(key::home), s).handled);
  REQUIRE(r.on_key(down(key::f3), s).command == command_id::overlay);
  // Review note 38: characters are the strip's typeahead, not commands (this
  // used to assert D → next and 0 → fit from the strip).
  REQUIRE(r.on_key(down(char_key('O'), mod_ctrl), s).command == command_id::open);
}

TEST_CASE("typing in the strip or gallery reaches typeahead, not the router", "[shell][router]") {
  key_router r;
  for (const auto focus : {focus_kind::filmstrip, focus_kind::gallery}) {
    view_state s = still();
    s.focus = focus;
    for (const char c : {'D', 'S', 'C', '0', '?', 'G', 'T', 'F', 'A', '1'}) {
      REQUIRE_FALSE(r.on_key(down(char_key(c)), s).handled);
      REQUIRE_FALSE(r.on_key(down(char_key(c), mod_shift), s).handled);
    }
    REQUIRE(r.on_key(down(key::f3), s).command == command_id::overlay);
    REQUIRE(r.on_key(down(char_key('O'), mod_ctrl), s).command == command_id::open);
  }
  // On the canvas the same letters are still commands.
  REQUIRE(r.on_key(down(char_key('D')), still()).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('0')), still()).command == command_id::fit);
}

TEST_CASE("command bar and transport do not swallow A/D/Q/E", "[shell][router]") {
  key_router r;
  view_state s = still();
  s.focus = focus_kind::command_bar;
  REQUIRE(r.on_key(down(char_key('D')), s).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('A')), s).command == command_id::prev);
  REQUIRE(r.on_key(down(char_key('0')), s).command == command_id::fit);
  s = clip();
  s.focus = focus_kind::transport;
  REQUIRE(r.on_key(down(char_key('D')), s).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('E')), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(char_key('E')), s).command == command_id::none);
  REQUIRE(r.on_key(down(char_key('E'), mod_shift), s).command == command_id::rate_up);
  REQUIRE(r.on_key(down(key::space), s).command == command_id::play_pause);
  // A `?` flyout is command-bar-classified; Esc still closes it first.
  s.focus = focus_kind::command_bar;
  s.popup_open = true;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::popup);
  REQUIRE(r.on_key(down(char_key('D')), s).command == command_id::next);
}

TEST_CASE("describe_commands marks hold commands as not runnable", "[shell][commands]") {
  // The fifth column is 0 for a command that needs a key-up (hold Z, hold Q).
  for (const binding& b : default_bindings()) {
    if (b.policy == repeat_policy::momentary) {
      REQUIRE_FALSE(palette_runnable(b.command));
      REQUIRE_FALSE(palette_runnable(b.release));
    } else if (b.policy == repeat_policy::tap_hold) {
      REQUIRE(palette_runnable(b.command));  // the tap is an ordinary command
      if (b.hold != b.command) REQUIRE_FALSE(palette_runnable(b.hold));
      REQUIRE_FALSE(palette_runnable(b.release));
    }
  }
  REQUIRE_FALSE(palette_runnable(command_id::loupe));
  REQUIRE_FALSE(palette_runnable(command_id::hold_previous));
  REQUIRE(palette_runnable(command_id::skim_forward));  // tap skip is runnable
  REQUIRE_FALSE(palette_runnable(command_id::skim_settle));
  REQUIRE(palette_runnable(command_id::rate_up));
  REQUIRE(palette_runnable(command_id::fit));
  const std::string table = describe_commands();
  REQUIRE(table.find("\tLoupe\thold Z\t0\t") != std::string::npos);
  REQUIRE(table.find("\tFit\t0\t1\t") != std::string::npos);
}

TEST_CASE("edge keys ignore typematic repeat; walk keys repeat", "[shell][router]") {
  key_router r;
  const auto s = still();
  REQUIRE(r.on_key(down(key::f3), s).handled);
  REQUIRE_FALSE(r.on_key(rep(key::f3), s).handled);
  REQUIRE_FALSE(r.on_key(rep(char_key('G')), s).handled);
  for (const auto k : {key::left, key::right, char_key('A'), char_key('D'), char_key('+'),
                       char_key('-'), key::space}) {
    const auto got = r.on_key(rep(k), s);
    REQUIRE(got.handled);
    REQUIRE(got.command != command_id::none);
  }
}

TEST_CASE("Q/E: a tap skips, a hold skims and settles on release", "[shell][router]") {
  key_router r;
  const auto s = clip();
  const key q = char_key('Q');
  const key e = char_key('E');

  auto first = r.on_key(down(q), s);
  REQUIRE(first.handled);
  REQUIRE(first.command == command_id::skim_back);  // tap fires on down
  auto tap_up = r.on_key(up(q), s);
  REQUIRE(tap_up.handled);
  REQUIRE(tap_up.command == command_id::none);  // already skipped; no second fire

  REQUIRE(r.on_key(down(e), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(e), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(e), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(e), s).command == command_id::skim_settle);

  // A stray key-up with nothing held is not ours.
  REQUIRE_FALSE(r.on_key(up(e), s).handled);

  // Focus arrives mid-hold: the first thing seen is a repeat.
  REQUIRE(r.on_key(rep(q), s).command == command_id::skim_back);
  REQUIRE(r.on_key(up(q), s).command == command_id::skim_settle);

  REQUIRE(r.on_key(down(q), s).command == command_id::skim_back);
  command_id released[key_router::kHeldSlots]{};
  REQUIRE(r.cancel_holds(released) == 0);  // an unfinished tap owes nothing
  REQUIRE_FALSE(r.on_key(up(q), s).handled);
}

TEST_CASE("issue #416: on a clip, arrows skip only while the filmstrip is hidden",
          "[shell][router][skim]") {
  key_router r;
  // Filmstrip visible: the arrows walk the folder, paused or playing (the
  // router no longer knows about play state: issue #361 made a playing clip
  // skim with the strip up, which #416 reversed).
  view_state shown = clip();
  shown.filmstrip_visible = true;
  REQUIRE(resolve_mode(shown) == mode::video);
  REQUIRE(r.on_key(down(key::left), shown).command == command_id::prev);
  REQUIRE(r.on_key(up(key::left), shown).command == command_id::none);
  REQUIRE_FALSE(r.on_key(up(key::left), shown).handled);  // no second up owed
  REQUIRE(r.on_key(down(key::right), shown).command == command_id::next);
  REQUIRE(r.on_key(rep(key::right), shown).command == command_id::next);  // still repeats
  REQUIRE(r.on_key(up(key::right), shown).command == command_id::none);
  // Q / E skip and A / D walk with the strip up too.
  REQUIRE(r.on_key(down(char_key('Q')), shown).command == command_id::skim_back);
  REQUIRE(r.on_key(up(char_key('Q')), shown).command == command_id::none);
  REQUIRE(r.on_key(down(char_key('E')), shown).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(char_key('E')), shown).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(char_key('E')), shown).command == command_id::skim_settle);
  REQUIRE(r.on_key(down(char_key('A')), shown).command == command_id::prev);
  REQUIRE(r.on_key(down(char_key('D')), shown).command == command_id::next);

  // Filmstrip hidden (T): the arrows are Q / E.
  view_state hidden = shown;
  hidden.filmstrip_visible = false;
  REQUIRE(resolve_mode(hidden) == mode::skim);
  // A tap is the exact ±2 s skip on the down edge, nothing on key-up.
  REQUIRE(r.on_key(down(key::left), hidden).command == command_id::skim_back);
  REQUIRE(r.on_key(up(key::left), hidden).command == command_id::none);
  // A hold skims per repeat and settles on release, as Q / E do.
  REQUIRE(r.on_key(down(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(key::right), hidden).command == command_id::skim_settle);
  // A / D still walk; Q / E, J / L, Space, Shift+arrows and ↑ ↓ are unchanged.
  REQUIRE(r.on_key(down(char_key('A')), hidden).command == command_id::prev);
  REQUIRE(r.on_key(down(char_key('D')), hidden).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('Q')), hidden).command == command_id::skim_back);
  REQUIRE(r.on_key(up(char_key('Q')), hidden).command == command_id::none);
  REQUIRE(r.on_key(down(char_key('L')), hidden).command == command_id::jump_forward);
  REQUIRE(r.on_key(down(char_key('J')), hidden).command == command_id::jump_back);
  REQUIRE(r.on_key(down(key::space), hidden).command == command_id::play_pause);
  REQUIRE(r.on_key(down(key::left, mod_shift), hidden).command == command_id::pan_left);
  REQUIRE(r.on_key(down(key::up), hidden).command == command_id::pan_up);
  REQUIRE(r.on_key(down(key::left, mod_ctrl), hidden).command == command_id::folder_prev);

  // A still walks whether or not the strip is up (there is nothing to skip),
  // and so does an animation.
  view_state still_hidden = still();
  still_hidden.filmstrip_visible = false;
  REQUIRE(resolve_mode(still_hidden) == mode::browse);
  REQUIRE(r.on_key(down(key::right), still_hidden).command == command_id::next);
  REQUIRE(r.on_key(up(key::right), still_hidden).command == command_id::none);
  view_state anim = hidden;
  anim.item = item_kind::animation;
  REQUIRE(r.on_key(down(key::right), anim).command == command_id::next);
  REQUIRE(r.on_key(up(key::right), anim).command == command_id::none);

  // Loupe, trim, slideshow and the strip keep the arrows they had.
  view_state loupe = hidden;
  loupe.loupe_held = true;
  REQUIRE(r.on_key(down(key::left), loupe).command == command_id::loupe_nudge_left);
  REQUIRE(r.on_key(down(char_key('J')), loupe).command == command_id::jump_back);
  view_state trim = hidden;
  trim.trim = true;
  REQUIRE(resolve_mode(trim) == mode::trim);
  REQUIRE(r.on_key(down(key::right), trim).command == command_id::next);
  REQUIRE(r.on_key(up(key::right), trim).command == command_id::none);
  view_state show = hidden;
  show.slideshow = true;
  REQUIRE(r.on_key(down(key::right), show).command == command_id::next);
  REQUIRE(r.on_key(up(key::right), show).command == command_id::none);
  view_state strip = shown;
  strip.focus = focus_kind::filmstrip;
  REQUIRE(resolve_mode(strip) == mode::island);
}

TEST_CASE("issue #416: a hold keeps the command it started with when T toggles the strip",
          "[shell][router][skim]") {
  key_router r;
  view_state shown = clip();
  shown.filmstrip_visible = true;
  view_state hidden = shown;
  hidden.filmstrip_visible = false;

  // A hold that started as a skim stays a skim if the strip comes back under
  // it: the repeat never turns into a walk, the release still settles.
  REQUIRE(r.on_key(down(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(key::right), shown).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(key::right), shown).command == command_id::skim_settle);
  // After the key-up the strip-up clip walks again.
  REQUIRE(r.on_key(down(key::right), shown).command == command_id::next);
  REQUIRE(r.on_key(up(key::right), shown).command == command_id::none);

  // A hold that started as a walk stays a walk if the strip hides under it:
  // the repeat never turns into a skip, and the release owes no settle.
  REQUIRE(r.on_key(down(key::left), shown).command == command_id::prev);
  REQUIRE(r.on_key(rep(key::left), shown).command == command_id::prev);
  REQUIRE(r.on_key(rep(key::left), hidden).command == command_id::prev);
  const route up_walk = r.on_key(up(key::left), hidden);
  REQUIRE(up_walk.command == command_id::none);
  REQUIRE_FALSE(up_walk.handled);
  // After the key-up the strip-less clip skips again.
  REQUIRE(r.on_key(down(key::left), hidden).command == command_id::skim_back);
  REQUIRE(r.on_key(up(key::left), hidden).command == command_id::none);

  // A pinned walk owes nothing when the host cancels every hold (focus loss),
  // and a skim mid-hold still owes its settle.
  REQUIRE(r.on_key(down(key::right), shown).command == command_id::next);
  REQUIRE(r.on_key(rep(key::right), shown).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('E')), shown).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(char_key('E')), shown).command == command_id::skim_forward);
  std::array<command_id, 4> released{};
  REQUIRE(r.cancel_holds(released) == 1);
  REQUIRE(released[0] == command_id::skim_settle);
  // Both keys are released: a fresh down routes through the mode again.
  REQUIRE(r.on_key(down(key::right), hidden).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(key::right), hidden).command == command_id::none);
}

TEST_CASE("issue #361 / #416: `?` and Settings list the arrows' skim rows", "[shell][commands][skim]") {
  key_router r;
  REQUIRE(r.lookup(key::left, mod_none, mode::skim)->command == command_id::skim_back);
  REQUIRE(r.lookup(key::right, mod_none, mode::skim)->command == command_id::skim_forward);
  REQUIRE(r.lookup(key::left, mod_none, mode::video)->command == command_id::prev);
  // Skim layers over video: nothing else is bound there, so a remap of a
  // video key cannot collide with it.
  int skim_rows = 0;
  for (const binding& b : default_bindings()) {
    // The all-mode rows, and those only the Clear-out review leaves out (#832 S2).
    if ((b.modes & kSkim) == 0 || b.modes == kAllModes || b.modes == (kAllModes & ~kCrop) ||
        b.modes == (kAllModes & ~(kCrop | kReview))) {
      continue;
    }
    ++skim_rows;
    REQUIRE((b.k == key::left || b.k == key::right));
    REQUIRE(b.policy == repeat_policy::tap_hold);
    REQUIRE(b.release == command_id::skim_settle);
  }
  REQUIRE(skim_rows == 2);
  const std::string table = describe_commands();
  const std::string skim = std::to_string(static_cast<int>(kSkim));
  REQUIRE(table.find("\t" + skim + "\tSkip back 2 s\tLeft\t") != std::string::npos);
}

TEST_CASE("holds are per key: a second hold cannot swallow the first release", "[shell][router]") {
  key_router r;
  const auto s = clip();
  const key z = char_key('Z');
  const key q = char_key('Q');
  const key e = char_key('E');
  REQUIRE(r.on_key(down(z), s).command == command_id::loupe);
  REQUIRE(r.on_key(down(q), s).command == command_id::skim_back);
  REQUIRE(r.on_key(up(q), s).command == command_id::none);
  REQUIRE(r.on_key(up(z), s).command == command_id::loupe_release);

  // Hold Q, then hold E: both settle.
  REQUIRE(r.on_key(down(q), s).command == command_id::skim_back);
  REQUIRE(r.on_key(rep(q), s).command == command_id::skim_back);
  REQUIRE(r.on_key(down(e), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(e), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(up(q), s).command == command_id::skim_settle);
  REQUIRE(r.on_key(up(e), s).command == command_id::skim_settle);

  // Hold \ then Z.
  const key bs = char_key('\\');
  REQUIRE(r.on_key(down(bs), s).command == command_id::hold_previous);
  REQUIRE(r.on_key(down(z), s).command == command_id::loupe);
  REQUIRE(r.on_key(up(bs), s).command == command_id::hold_previous_release);
  REQUIRE(r.on_key(up(z), s).command == command_id::loupe_release);
}

TEST_CASE("| toggles compare on a still or a clip; \\ still holds previous", "[shell][router][compare]") {
  // Issue #208: `|` is the Shift twin of `\`. On a US layout Shift+\ produces
  // '|', and the layout edge clears Shift, as it does for `?`.
  std::uint8_t mods = mod_shift;
  const key bar = resolve_layout_symbol(U'\\', U'|', U'|', false, &mods);
  REQUIRE(bar == char_key('|'));
  REQUIRE(mods == mod_none);

  key_router r;
  REQUIRE(r.on_key(down(bar), still()).command == command_id::compare_two_up);
  REQUIRE_FALSE(r.on_key(rep(bar), still()).handled);  // edge: a held key toggles once
  REQUIRE(r.on_key(down(bar), clip()).command == command_id::compare_two_up);
  // While Z is held the loupe layers over browse and `|` falls through to it.
  view_state loupe = still();
  loupe.loupe_held = true;
  REQUIRE(r.on_key(down(bar), loupe).command == command_id::compare_two_up);
  // Hold `\` is untouched.
  const key bs = char_key('\\');
  REQUIRE(r.on_key(down(bs), still()).command == command_id::hold_previous);
  REQUIRE(r.on_key(up(bs), still()).command == command_id::hold_previous_release);
  // Not in crop mode, a slideshow or the gallery.
  view_state crop = still();
  crop.crop = true;
  REQUIRE_FALSE(r.on_key(down(bar), crop).handled);
  view_state show = still();
  show.slideshow = true;
  REQUIRE_FALSE(r.on_key(down(bar), show).handled);
  REQUIRE(find_command(command_id::compare_two_up) != nullptr);
}

TEST_CASE("losing activation fires the releases held keys owe", "[shell][router]") {
  key_router r;
  const auto s = clip();
  REQUIRE(r.on_key(down(char_key('Z')), s).command == command_id::loupe);
  REQUIRE(r.on_key(down(char_key('E')), s).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(char_key('E')), s).command == command_id::skim_forward);
  command_id released[key_router::kHeldSlots]{};
  const auto n = r.cancel_holds(released);
  REQUIRE(n == 2);
  const bool loupe = released[0] == command_id::loupe_release || released[1] == command_id::loupe_release;
  const bool settle = released[0] == command_id::skim_settle || released[1] == command_id::skim_settle;
  REQUIRE(loupe);
  REQUIRE(settle);
  // Nothing held any more: the late key-ups are not ours.
  REQUIRE_FALSE(r.on_key(up(char_key('Z')), s).handled);
  REQUIRE_FALSE(r.on_key(up(char_key('E')), s).handled);
  // A truncated buffer writes what fits and still forgets everything.
  REQUIRE(r.on_key(down(char_key('Z')), s).handled);
  REQUIRE(r.cancel_holds(std::span<command_id>{}) == 0);
  REQUIRE_FALSE(r.on_key(up(char_key('Z')), s).handled);
}

TEST_CASE("a hold owes its release even after its table is rewritten", "[shell][router]") {
  // Issue #186: an add-on's rows can rewrite (and move) the live table while Y
  // is down; the host then cancels the holds before it rebuilds the router.
  key_router r;
  std::vector<binding> rows(default_bindings().begin(), default_bindings().end());
  r.rebuild(rows);
  REQUIRE(r.on_key(down(char_key('Y')), still()).command == command_id::show_original);
  REQUIRE(r.on_key(down(char_key('E')), clip()).command == command_id::skim_forward);
  REQUIRE(r.on_key(rep(char_key('E')), clip()).command == command_id::skim_forward);
  for (auto& b : rows) b.release = command_id::none;
  rows.clear();
  rows.shrink_to_fit();
  command_id released[key_router::kHeldSlots]{};
  const auto n = r.cancel_holds(released);
  REQUIRE(n == 2);
  const bool original =
      released[0] == command_id::show_original_release || released[1] == command_id::show_original_release;
  const bool settle = released[0] == command_id::skim_settle || released[1] == command_id::skim_settle;
  REQUIRE(original);
  REQUIRE(settle);

  // A key-up after a rewrite answers from the hold, not the table.
  std::vector<binding> again(default_bindings().begin(), default_bindings().end());
  r.rebuild(again);
  REQUIRE(r.on_key(down(char_key('Y')), still()).command == command_id::show_original);
  for (auto& b : again) b.release = command_id::none;
  REQUIRE(r.on_key(up(char_key('Y')), still()).command == command_id::show_original_release);
}

TEST_CASE("pending commands are bound and not yet claimed as landed", "[shell][commands]") {
  std::set<int> bound;
  for (const auto& b : default_bindings()) bound.insert(static_cast<int>(b.command));
  std::set<int> seen;
  for (const auto id : pending_commands()) {
    INFO(find_command(id)->name);
    REQUIRE(find_command(id) != nullptr);
    REQUIRE_FALSE(find_command(id)->keyless);
    REQUIRE(seen.insert(static_cast<int>(id)).second);
  }
  // PR 6's verify commands must not be pending once their slice lands.
  // 6g gate: this list is empty before PR 6 is proposed.
  // PR 6 is complete: every bound command is handled.
  REQUIRE(pending_commands().empty());
}

TEST_CASE("holding Z turns the arrows into loupe nudges", "[shell][router]") {
  key_router r;
  view_state s = still();
  REQUIRE(r.on_key(down(char_key('Z')), s).command == command_id::loupe);
  s.loupe_held = true;  // the app publishes the level; the router reads it
  REQUIRE(resolve_mode(s) == mode::loupe);
  REQUIRE(r.on_key(down(key::left), s).command == command_id::loupe_nudge_left);
  REQUIRE(r.on_key(rep(key::right), s).command == command_id::loupe_nudge_right);
  REQUIRE(r.on_key(rep(key::up), s).command == command_id::loupe_nudge_up);
  REQUIRE(r.on_key(down(key::down), s).command == command_id::loupe_nudge_down);
  // A / D still walk; zoom keys still work; F3 is global.
  REQUIRE(r.on_key(down(char_key('D')), s).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('A')), s).command == command_id::prev);
  REQUIRE(r.on_key(down(char_key('1')), s).command == command_id::one_to_one);
  REQUIRE(r.on_key(down(key::f3), s).command == command_id::overlay);
  // The loupe layers over the mode underneath: the cull keys keep working.
  REQUIRE(r.on_key(down(key::space), s).command == command_id::next);
  REQUIRE(r.on_key(down(key::insert), s).command == command_id::toggle_mark);
  REQUIRE(r.on_key(down(key::space, mod_shift), s).command == command_id::toggle_mark);
  REQUIRE(r.on_key(down(key::del), s).command == command_id::delete_to_recycle_bin);
  REQUIRE(r.on_key(down(key::home), s).command == command_id::first);
  view_state on_clip = clip();
  on_clip.loupe_held = true;
  REQUIRE(r.on_key(down(key::space), on_clip).command == command_id::play_pause);
  REQUIRE(r.on_key(down(char_key('K')), on_clip).command == command_id::pause);
  REQUIRE(r.on_key(down(key::left), on_clip).command == command_id::loupe_nudge_left);
  // Z's own repeat is swallowed and its key-up releases.
  REQUIRE(r.on_key(rep(char_key('Z')), s).handled);
  REQUIRE(r.on_key(up(char_key('Z')), s).command == command_id::loupe_release);
  s.loupe_held = false;
  REQUIRE(r.on_key(down(key::left), s).command == command_id::prev);
  // Island focus wins over a held loupe: the strip keeps its arrows.
  s.loupe_held = true;
  s.focus = focus_kind::filmstrip;
  REQUIRE_FALSE(r.on_key(down(key::left), s).handled);
}

TEST_CASE("key labels read the way the ? sheet shows them", "[shell][commands]") {
  REQUIRE(key_label(char_key('O'), mod_ctrl) == "Ctrl+O");
  REQUIRE(key_label(char_key('O'), mod_ctrl | mod_shift) == "Ctrl+Shift+O");
  REQUIRE(key_label(key::space, mod_shift) == "Shift+Space");
  REQUIRE(key_label(key::f3, mod_none) == "F3");
  REQUIRE(key_label(char_key('?'), mod_none) == "?");
  REQUIRE(key_label(key::page_down, mod_none) == "PageDown");
  REQUIRE(key_label(key::escape, mod_none) == "Esc");
}

TEST_CASE("the command table the chrome gets lists every PR 6 verify binding",
          "[shell][commands]") {
  const std::string table = describe_commands();
  const auto has = [&table](const char* name, const char* keys) {
    const std::string needle = std::string("\t") + name + "\t" + keys + "\t";
    return table.find(needle) != std::string::npos;
  };
  // docs/design/10 PR 6 verify: open, next/prev, zoom/fit/100 %, mark, copy-to,
  // delete to Recycle Bin, fullscreen, slideshow start/stop, and `?` itself.
  REQUIRE(has("Open media…", "Ctrl+O"));
  REQUIRE(has("Open folder…", "Ctrl+Shift+O"));
  REQUIRE(has("Show in Explorer", "Ctrl+E"));
  REQUIRE(has("Keyboard shortcuts", "?"));
  REQUIRE(has("Next", "Right"));
  REQUIRE(has("Previous", "Left"));
  REQUIRE(has("Next", "Space"));
  REQUIRE(has("Zoom in", "+"));
  REQUIRE(has("Fit", "0"));
  REQUIRE(has("Zoom 100 %", "1"));
  REQUIRE(has("Toggle mark", "Insert"));
  REQUIRE(has("Copy to last folder", "F7"));
  REQUIRE(has("Copy to…", "Shift+F7"));
  REQUIRE(has("Delete to Recycle Bin", "Delete"));
  REQUIRE(has("Fullscreen", "F"));
  REQUIRE(has("Slideshow", "F5"));
  REQUIRE(has("Pause slideshow", "Space"));
  REQUIRE(has("Keyboard shortcuts", "?"));
  REQUIRE(has("Settings", "Ctrl+,"));
  REQUIRE(has("Loupe", "hold Z"));
  REQUIRE(has("Skip forward 2 s", "E"));
  REQUIRE(has("Skip forward 2 s", "hold E"));
  REQUIRE(has("Faster", "Shift+E"));
  // Island-only and release commands are not offered to run.
  REQUIRE(table.find("\tSelect item\t") == std::string::npos);
  REQUIRE(table.find("\tLoupe off\t") == std::string::npos);
  REQUIRE(table.find("\tBack\t") == std::string::npos);
  // Every line is well formed: five tab-separated fields.
  std::size_t lines = 0;
  for (std::size_t pos = 0; pos < table.size();) {
    const std::size_t end = table.find('\n', pos);
    REQUIRE(end != std::string::npos);
    const std::string row = table.substr(pos, end - pos);
    REQUIRE(std::count(row.begin(), row.end(), '\t') == 5);
    pos = end + 1;
    ++lines;
  }
  // Import's two rows (docs/design/18), three of the AI pack's four (docs/design/17)
  // and Clear out's nine (#832 S2) are absent while their add-ons are; Ctrl+F
  // is file search then.
  REQUIRE(lines + 14 >= default_bindings().size());
}

TEST_CASE("Import's commands exist only while the add-on is installed", "[shell][router]") {
  using mv::shell::command_id;
  mv::shell::set_addon_commands_available(false);
  const std::string absent = mv::shell::describe_commands();
  REQUIRE(absent.find("\tImport") == std::string::npos);
  mv::shell::set_addon_commands_available(true);
  const std::string present = mv::shell::describe_commands();
  REQUIRE(present.find("\tImport…\tCtrl+Shift+I\t") != std::string::npos);
  REQUIRE(present.find("\tImport marked now\tCtrl+Shift+F7\t") != std::string::npos);
  mv::shell::set_addon_commands_available(false);
  REQUIRE(mv::shell::is_addon_command(command_id::open_import));
  REQUIRE_FALSE(mv::shell::is_addon_command(command_id::copy_to));
}

TEST_CASE("Ctrl+F is listed without the AI pack: file search", "[shell][router]") {
  using mv::shell::addon_family;
  mv::shell::set_addon_commands_available(addon_family::ai, false);
  const std::string absent = mv::shell::describe_commands();
  REQUIRE(absent.find("\tSearch…\tCtrl+F\t") != std::string::npos);
  REQUIRE(absent.find("\tFind similar\t") == std::string::npos);
  mv::shell::set_addon_commands_available(addon_family::ai, true);
  REQUIRE(mv::shell::describe_commands().find("\tFind similar\t") != std::string::npos);
  mv::shell::set_addon_commands_available(addon_family::ai, false);
}

TEST_CASE("Esc closes an open popup before anything else", "[shell][router]") {
  key_router r;
  view_state s = still();
  s.popup_open = true;
  s.fullscreen = true;
  s.gallery_open = true;
  s.focus = focus_kind::command_bar;  // the flyout has focus
  const auto esc = r.on_key(down(key::escape), s);
  REQUIRE(esc.handled);
  REQUIRE(esc.back == back_target::popup);
  // A text field inside the popup (go-to / find) blurs, which closes it too.
  s.focus = focus_kind::text;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::blur_text);
}

TEST_CASE("momentary keys fire on down and release on up", "[shell][router]") {
  key_router r;
  const auto s = still();
  const key z = char_key('Z');
  REQUIRE(r.on_key(down(z), s).command == command_id::loupe);
  const auto held = r.on_key(rep(z), s);
  REQUIRE(held.handled);
  REQUIRE(held.command == command_id::none);
  REQUIRE(r.on_key(up(z), s).command == command_id::loupe_release);
}

TEST_CASE("unbound keys and Alt combinations fall through", "[shell][router]") {
  key_router r;
  const auto s = still();
  REQUIRE_FALSE(r.on_key(down(key::f4, mod_alt), s).handled);  // Alt+F4 reaches DefWindowProc
  REQUIRE_FALSE(r.on_key(down(key::tab), s).handled);
  REQUIRE_FALSE(r.on_key(down(char_key('N')), s).handled);  // Y is before/after since PR 29
  REQUIRE(r.on_key(down(char_key('W'), mod_ctrl), s).command == command_id::close_window);
  REQUIRE(r.on_key(down(char_key('O'), mod_ctrl), s).command == command_id::open);
  REQUIRE(r.on_key(down(char_key('O'), mod_ctrl | mod_shift), s).command == command_id::open_folder);
  REQUIRE(r.on_key(down(char_key('E'), mod_ctrl), s).command == command_id::reveal_in_explorer);
  REQUIRE(r.on_key(down(char_key('?')), s).command == command_id::help);
  REQUIRE(r.on_key(down(char_key(','), mod_ctrl), s).command == command_id::open_settings);
  REQUIRE(r.lookup(key::none, mod_none, mode::browse) == nullptr);
  REQUIRE(r.lookup(key::count, mod_none, mode::browse) == nullptr);
}

TEST_CASE("R is reset-stats except in a slideshow, where it shuffles", "[shell][router]") {
  key_router r;
  view_state s = still();
  REQUIRE(r.on_key(down(char_key('R')), s).command == command_id::reset_stats);
  s.slideshow = true;
  REQUIRE(r.on_key(down(char_key('R')), s).command == command_id::shuffle);
  REQUIRE(r.on_key(down(char_key('+')), s).command == command_id::slideshow_faster);
}

TEST_CASE("symbol keys are characters, independent of the Shift that made them", "[shell][router]") {
  key_router r;
  const auto s = still();
  REQUIRE(char_key('?') != key::none);
  REQUIRE(r.on_key(down(char_key('?')), s).command == command_id::help);
  REQUIRE(r.on_key(down(char_key('=')), s).command == command_id::zoom_in);
  REQUIRE(char_key('d') == char_key('D'));
  REQUIRE(char_key(' ') == key::none);

  // macOS: charactersIgnoringModifiers keeps Shift, so Shift+/ is '?' with
  // the Shift flag still set. The overlay is bound to '?' alone.
  std::uint8_t mods = mod_shift;
  const key question = resolve_layout_symbol('/', '?', '?', false, &mods);
  REQUIRE(question == char_key('?'));
  REQUIRE(mods == mod_none);
  REQUIRE(r.on_key(down(question, mods), s).command == command_id::help);

  mods = mod_shift;
  REQUIRE(resolve_layout_symbol('/', '/', '?', false, &mods) == char_key('?'));
  REQUIRE(mods == mod_none);

  mods = mod_shift;
  const key plus = resolve_layout_symbol('=', '+', '+', false, &mods);
  REQUIRE(plus == char_key('+'));
  REQUIRE(mods == mod_none);
  REQUIRE(r.on_key(down(plus, mods), s).command == command_id::zoom_in);

  mods = mod_none;
  const key slash = resolve_layout_symbol('/', '/', '/', false, &mods);
  REQUIRE(slash == char_key('/'));
  REQUIRE(mods == mod_none);
  REQUIRE(r.on_key(down(slash, mods), s).command == command_id::typeahead);

  mods = mod_shift;
  REQUIRE(resolve_layout_symbol('1', '!', '!', false, &mods) == char_key('1'));
  REQUIRE(mods == mod_shift);

  mods = mod_ctrl;
  const key comma = resolve_layout_symbol(',', ',', ',', true, &mods);
  REQUIRE(comma == char_key(','));
  REQUIRE(mods == mod_ctrl);
  REQUIRE(r.on_key(down(comma, mods), s).command == command_id::open_settings);
}

TEST_CASE("`;` plays a Live Photo once: edge only, on a still or over its motion",
          "[shell][router][pairing]") {
  key_router r;
  const key semi = char_key(';');
  REQUIRE(r.on_key(down(semi), still()).command == command_id::play_motion);
  // The motion playing is a clip on screen; `;` again stops it.
  REQUIRE(r.on_key(down(semi), clip()).command == command_id::play_motion);
  // Hold-to-play on a repeating key is forbidden (docs/design/04).
  REQUIRE_FALSE(r.on_key(rep(semi), still()).handled);
  // Filmstrip focus: `;` is typeahead, not a command.
  view_state strip = still();
  strip.focus = focus_kind::filmstrip;
  REQUIRE_FALSE(r.on_key(down(semi), strip).handled);
  REQUIRE(describe_commands().find("\tPlay Live Photo motion\t;\t") != std::string::npos);
}

TEST_CASE("Esc ends a Live Photo's motion before anything under it", "[shell][router][pairing]") {
  key_router r;
  view_state s = clip();
  s.motion_playing = true;
  s.fullscreen = true;
  s.slideshow = false;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::motion);
  s.popup_open = true;  // a `?` flyout over it still closes first
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::popup);
}

TEST_CASE("Open RAW / Open JPEG are listed for Settings but not routed or in `?`",
          "[shell][commands][pairing]") {
  struct reset {
    reset() { reset_live_bindings(); }
    ~reset() { reset_live_bindings(); }
  } guard;
  int raw_row = -1;
  const auto def = default_bindings();
  for (int i = 0; i < static_cast<int>(def.size()); ++i) {
    if (def[static_cast<std::size_t>(i)].command == command_id::open_raw) raw_row = i;
  }
  REQUIRE(raw_row >= 0);
  REQUIRE(def[static_cast<std::size_t>(raw_row)].k == key::none);
  const std::string table = describe_commands();
  REQUIRE(table.find("\tOpen RAW of pair\t\t") != std::string::npos);
  REQUIRE(table.find("\tOpen JPEG of pair\t\t") != std::string::npos);
  // Settings gives it a free key; the router then routes it.
  REQUIRE(rebind_live(raw_row, char_key('R'), mod_ctrl));
  key_router r;
  r.rebuild(live_bindings());
  REQUIRE(r.on_key(down(char_key('R'), mod_ctrl), still()).command == command_id::open_raw);
}

TEST_CASE("remapping a key updates the live table the router and ? share", "[shell][commands]") {
  struct reset {
    reset() { reset_live_bindings(); }
    ~reset() { reset_live_bindings(); }
  } guard;
  int row_a = -1;
  int row_d = -1;
  const auto def = default_bindings();
  for (int i = 0; i < static_cast<int>(def.size()); ++i) {
    // By command: A is also "next aspect" in crop mode (PR 29).
    if (def[static_cast<std::size_t>(i)].k == char_key('A') && def[static_cast<std::size_t>(i)].mods == mod_none &&
        def[static_cast<std::size_t>(i)].command == command_id::prev)
      row_a = i;
    if (def[static_cast<std::size_t>(i)].k == char_key('D') && def[static_cast<std::size_t>(i)].mods == mod_none &&
        def[static_cast<std::size_t>(i)].command == command_id::next)
      row_d = i;
  }
  REQUIRE(row_a >= 0);
  REQUIRE(row_d >= 0);
  REQUIRE(rebind_live(row_d, char_key('A'), mod_none));  // swap with A
  REQUIRE(live_bindings()[static_cast<std::size_t>(row_d)].k == char_key('A'));
  REQUIRE(live_bindings()[static_cast<std::size_t>(row_a)].k == char_key('D'));
  key_router r;
  r.rebuild(live_bindings());
  REQUIRE(r.on_key(down(char_key('A')), still()).command == command_id::next);
  REQUIRE(r.on_key(down(char_key('D')), still()).command == command_id::prev);
  const std::string table = describe_commands();
  REQUIRE(table.find("\tNext\tA\t") != std::string::npos);
  reset_live_bindings();
  r.rebuild(live_bindings());
  REQUIRE(r.on_key(down(char_key('A')), still()).command == command_id::prev);
}

TEST_CASE("Esc leaves the empty-window runner, before it moves focus", "[keys][dino]") {
  view_state s;  // empty canvas, runner up
  s.game = true;
  CHECK(resolve_back(s) == back_target::game);
  const auto r = key_router().on_key(down(key::escape), s);
  CHECK(r.handled);
  CHECK(r.command == command_id::back);
  CHECK(r.back == back_target::game);

  // Focus in a strip does not eat the press; the runner still goes first.
  s.focus = focus_kind::filmstrip;
  CHECK(resolve_back(s) == back_target::game);

  // Overlays above the canvas close first, as in docs/design/16 "Esc walks out".
  s.popup_open = true;
  CHECK(resolve_back(s) == back_target::popup);
  s.popup_open = false;
  s.fullscreen = true;
  CHECK(resolve_back(s) == back_target::fullscreen);

  // No runner, nothing to leave: still not handled, never a quit.
  view_state idle;
  CHECK(resolve_back(idle) == back_target::none);
  CHECK_FALSE(key_router().on_key(down(key::escape), idle).handled);
}

TEST_CASE("Cmd+Left and Cmd+Right move to the sibling folder while a photo is open",
          "[shell][router][folders]") {
  key_router r;
  REQUIRE(r.on_key(down(key::left, mod_ctrl), still()).command == command_id::folder_prev);
  REQUIRE(r.on_key(down(key::right, mod_ctrl), still()).command == command_id::folder_next);
  // The gallery already uses Left / Right for its tiles.
  view_state gallery = still();
  gallery.gallery_open = true;
  REQUIRE(r.on_key(down(key::left, mod_ctrl), gallery).command != command_id::folder_prev);
  REQUIRE(r.on_key(down(char_key('/')), gallery).command == command_id::typeahead);
}

TEST_CASE("3 toggles the runner view on the down edge without stealing image zoom", "[keys][dino]") {
  key_router router;
  view_state s;
  s.game = true;
  CHECK(resolve_mode(s) == mode::runner);
  CHECK(router.on_key(down(char_key('3')), s).command == command_id::game_toggle_3d);
  CHECK(router.on_key({char_key('3'), mod_none, true, false}, s).command == command_id::none);
  CHECK(router.on_key({char_key('3'), mod_none, false, true}, s).command == command_id::none);
  CHECK(router.on_key(down(key::space), s).command == command_id::next);
  CHECK(router.on_key(down(key::escape), s).back == back_target::game);
  s.focus = focus_kind::text;
  CHECK_FALSE(router.on_key(down(char_key('3')), s).handled);
  s.focus = focus_kind::canvas;
  s.settings_open = true;
  CHECK_FALSE(router.on_key(down(char_key('3')), s).handled);
  s.settings_open = false;
  s.item = item_kind::still;  // stale game flag cannot take over an opened file
  CHECK(router.on_key(down(char_key('3')), s).command == command_id::zoom_400);
  s.game = false;
  CHECK(router.on_key(down(char_key('3')), s).command == command_id::zoom_400);
}

// PR 9 (docs/design/16 "Pane"): the metadata pane and the folder tree are a focus kind.
// In-pane traversal belongs to XAML; Esc returns to the canvas; and a pane that is
// merely shown is a level for Esc to walk out of.
TEST_CASE("a focused pane owns its keys and Esc returns to the canvas", "[shell][router][pane]") {
  key_router r;
  auto s = still();
  s.focus = focus_kind::pane;
  s.pane_open = true;
  // Arrows, Enter and letters are the pane's: none is a viewer command here.
  for (const key k : {key::left, key::right, key::up, key::down, key::enter}) {
    REQUIRE_FALSE(r.on_key(down(k), s).handled);
  }
  REQUIRE_FALSE(r.on_key(down(key::f11), s).handled);
  // Esc leaves the pane for the canvas (and not the pane itself: focus first).
  const auto out = r.on_key(down(key::escape), s);
  REQUIRE(out.handled);
  REQUIRE(out.command == command_id::back);
  REQUIRE(out.back == back_target::canvas_focus);
  // A held Esc does not walk out further.
  REQUIRE_FALSE(r.on_key(rep(key::escape), s).handled);
}

TEST_CASE("Esc on the canvas closes a shown pane before the gallery or fullscreen", "[shell][router][pane]") {
  key_router r;
  auto s = still();
  s.focus = focus_kind::canvas;
  s.pane_open = true;
  s.fullscreen = true;
  const auto out = r.on_key(down(key::escape), s);
  REQUIRE(out.handled);
  REQUIRE(out.back == back_target::pane);  // docs/design/16: crop -> pane -> gallery -> fullscreen
  s.pane_open = false;
  REQUIRE(r.on_key(down(key::escape), s).back == back_target::fullscreen);
}

TEST_CASE("Shift+A opens the adjust pane on a still; E stays the clip's transport",
          "[shell][router][adjust]") {
  // PR 11: docs/design/16 left `E` to Q / E and asked for another key.
  key_router r;
  REQUIRE(r.on_key(down(char_key('A'), mod_shift), still()).command == command_id::adjust_pane);
  // Plain A still walks the folder; on a clip Shift+A is not the pane.
  REQUIRE(r.on_key(down(char_key('A')), still()).command == command_id::prev);
  REQUIRE(r.on_key(down(char_key('A'), mod_shift), clip()).command != command_id::adjust_pane);
  REQUIRE(r.on_key(down(char_key('E')), clip()).command == command_id::skim_forward);
  // Listed in `?`; the pane's sliders are island-only and are not.
  const std::string table = describe_commands();
  REQUIRE(table.find("\tAdjust pane\tShift+A\t") != std::string::npos);
  REQUIRE(table.find("Adjust: exposure") == std::string::npos);
}

TEST_CASE("PR 12: the keypad and Ctrl+Shift+digit rate; the number row still zooms", "[shell][router]") {
  key_router r;
  const view_state s = still();
  const command_id ratings[] = {command_id::set_rating_0, command_id::set_rating_1, command_id::set_rating_2,
                                command_id::set_rating_3, command_id::set_rating_4, command_id::set_rating_5};
  for (int n = 0; n <= 5; ++n) {
    INFO("rating " << n);
    const key pad = static_cast<key>(static_cast<int>(key::numpad0) + n);
    REQUIRE(r.on_key(down(pad), s).command == ratings[n]);
    REQUIRE(r.on_key(down(char_key(static_cast<char>('0' + n)), mod_ctrl | mod_shift), s).command == ratings[n]);
    REQUIRE(rating_of_command(ratings[n]) == n);
  }
  REQUIRE(rating_of_command(command_id::fit) == -1);
  // Plan/16: number-row 0 and 1 stay fit / 100 %; the plain and Ctrl-only digits are untouched.
  REQUIRE(r.on_key(down(char_key('0')), s).command == command_id::fit);
  REQUIRE(r.on_key(down(char_key('1')), s).command == command_id::one_to_one);
  REQUIRE(r.on_key(down(char_key('0'), mod_ctrl), s).command == command_id::reset_view);
  // Keypad 6-9 (and Ctrl+Shift+6-9) are issue #207's colour labels, not ratings.
  REQUIRE(r.on_key(down(key::numpad7), s).command == command_id::label_yellow);
  REQUIRE(r.on_key(down(char_key('9'), mod_ctrl | mod_shift), s).command == command_id::label_blue);
  // X rejects and U clears the label on a still or a clip, never in crop or the gallery.
  REQUIRE(r.on_key(down(char_key('X')), s).command == command_id::reject);
  REQUIRE(r.on_key(down(char_key('U')), clip()).command == command_id::clear_label);

  // A clip rates too (its rating lives in a sidecar); a slideshow does not.
  REQUIRE(r.on_key(down(key::numpad3), clip()).command == command_id::set_rating_3);
  view_state show = still();
  show.slideshow = true;
  REQUIRE_FALSE(r.on_key(down(key::numpad3), show).handled);
}

TEST_CASE("PR 12: the rating rows are listed for `?` with their keys", "[shell][commands]") {
  const std::string table = describe_commands();
  REQUIRE(table.find("Rating: 3 stars") != std::string::npos);
  REQUIRE(table.find("Numpad 3") != std::string::npos);
  REQUIRE(table.find("Ctrl+Shift+3") != std::string::npos);
  REQUIRE(key_label(key::numpad0, mod_none) == "Numpad 0");
}

TEST_CASE("an add-on's manifest contributes command rows (docs/design/25)", "[shell][commands]") {
  using mv::shell::addon_command_row;
  using mv::shell::command_id;
  using mv::shell::key;
  using mv::shell::mode_mask;
  key k = key::none;
  std::uint8_t mods = 0;
  REQUIRE(mv::shell::parse_key_label("Ctrl+Shift+I", k, mods));
  REQUIRE(k == mv::shell::char_key('I'));
  REQUIRE(mods == (mv::shell::mod_ctrl | mv::shell::mod_shift));
  REQUIRE(mv::shell::parse_key_label("Cmd+Shift+F7", k, mods));
  REQUIRE(k == key::f7);
  REQUIRE(mods == (mv::shell::mod_ctrl | mv::shell::mod_shift));
  REQUIRE(mv::shell::parse_key_label("Option+Space", k, mods));
  REQUIRE(k == key::space);
  REQUIRE(mods == mv::shell::mod_alt);
  REQUIRE(mv::shell::parse_key_label("i", k, mods));
  REQUIRE(k == mv::shell::char_key('I'));
  REQUIRE(mods == 0);
  REQUIRE(mv::shell::parse_key_label("Shift++", k, mods));
  REQUIRE(k == mv::shell::char_key('+'));
  for (const char* bad : {"", "Ctrl+", "Hyper+I", "F99", "Ctrl+Shift", "Ctrl++I", "Ctrl+Shift+Ii"}) {
    INFO(bad);
    REQUIRE_FALSE(mv::shell::parse_key_label(bad, k, mods));
  }
  // The label the parser reads is the label the table prints.
  for (const auto& b : mv::shell::default_bindings()) {
    if (b.k == key::none) continue;
    const std::string label = mv::shell::key_label(b.k, b.mods);
    if (label.empty()) continue;
    INFO(label);
    REQUIRE(mv::shell::parse_key_label(label, k, mods));
    REQUIRE(k == b.k);
    REQUIRE(mods == b.mods);
  }
  REQUIRE(mv::shell::parse_modes("viewing") == (mv::shell::kBrowse | mv::shell::kVideo | mv::shell::kIsland | mv::shell::kGallery));
  REQUIRE(mv::shell::parse_modes("nowhere") == 0);

  const std::size_t builtin = mv::shell::default_bindings().size();
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_0) == nullptr);
  REQUIRE_FALSE(mv::shell::addon_command_available(command_id::addon_cmd_0));
  REQUIRE(mv::shell::describe_commands().find("Add-on command") == std::string::npos);

  std::vector<addon_command_row> rows;
  for (int i = 0; i < mv::shell::kAddonCommandSlots + 1; ++i) {
    addon_command_row r;
    r.addon = "import";
    r.id = "cmd_" + std::to_string(i);
    r.name = "Contributed " + std::to_string(i);
    r.k = i == 0 ? mv::shell::char_key('I') : key::none;
    r.mods = mv::shell::mod_ctrl | mv::shell::mod_shift;
    r.modes = mv::shell::parse_modes("viewing");
    r.payload = "marks";
    rows.push_back(r);
  }
  mv::shell::set_addon_commands(rows);
  // Eight at most, appended after the built-in rows, which keep their indices.
  REQUIRE(mv::shell::live_bindings().size() == builtin + mv::shell::kAddonCommandSlots);
  REQUIRE(mv::shell::live_bindings()[builtin].command == command_id::addon_cmd_0);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_7) != nullptr);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_7)->id == "cmd_7");
  REQUIRE(mv::shell::addon_command_available(command_id::addon_cmd_0));
  REQUIRE(mv::shell::is_addon_command(command_id::addon_cmd_3));
  const mv::shell::command_info* info = mv::shell::find_command(command_id::addon_cmd_0);
  REQUIRE(info != nullptr);
  REQUIRE(std::string(info->name) == "Contributed 0");
  REQUIRE_FALSE(info->keyless);
  const std::string table = mv::shell::describe_commands();
  REQUIRE(table.find("\tContributed 0\tCtrl+Shift+I\t") != std::string::npos);
  REQUIRE(table.find("Add-on command") == std::string::npos);
  // The router finds it like any row.
  key_router r;
  r.rebuild(mv::shell::live_bindings());
  const mv::shell::binding* hit = r.lookup(mv::shell::char_key('I'), mv::shell::mod_ctrl | mv::shell::mod_shift, mv::shell::mode::browse);
  REQUIRE(hit != nullptr);
  REQUIRE(hit->command == command_id::addon_cmd_0);
  // A remap of a built-in row survives the add-on's rows coming and going;
  // reset restores both.
  REQUIRE(mv::shell::rebind_live(0, key::f9, 0));
  mv::shell::set_addon_commands({});
  REQUIRE(mv::shell::live_bindings().size() == builtin);
  REQUIRE(mv::shell::live_bindings()[0].k == key::f9);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_0) == nullptr);
  REQUIRE(std::string(mv::shell::find_command(command_id::addon_cmd_0)->name) == "Add-on command 1");
  mv::shell::reset_live_bindings();
  REQUIRE(mv::shell::live_bindings()[0].k == mv::shell::default_bindings()[0].k);
}

TEST_CASE("a script add-on's key gives way to the base app's", "[shell][commands]") {
  // docs/design/25 PR 57: another maker's key never displaces ours, nor an earlier
  // add-on row's; the row stays listed with no key and the note says why.
  using mv::shell::addon_command_row;
  mv::shell::reset_live_bindings();
  std::vector<addon_command_row> rows;
  const auto row = [](std::string id, char c, std::uint8_t mods) {
    addon_command_row r;
    r.addon = "acme.tools";
    r.id = std::move(id);
    r.name = "Tool " + r.id;
    r.k = mv::shell::char_key(c);
    r.mods = mods;
    r.modes = mv::shell::parse_modes("viewing");
    r.payload = "none";
    r.script = true;
    return r;
  };
  rows.push_back(row("open", 'O', mv::shell::mod_ctrl));                          // Ctrl+O is Open
  rows.push_back(row("free", 'K', mv::shell::mod_ctrl | mv::shell::mod_shift));   // free
  rows.push_back(row("again", 'K', mv::shell::mod_ctrl | mv::shell::mod_shift));  // taken by "free"
  mv::shell::set_addon_commands(rows);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_0)->k == key::none);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_0)->note.find("Ctrl+O is already") == 0);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_1)->k == mv::shell::char_key('K'));
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_2)->k == key::none);
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_2)->note.find("Tool free") != std::string::npos);
  // The router still answers Ctrl+O with Open, and Ctrl+Shift+K with the add-on.
  key_router r;
  r.rebuild(mv::shell::live_bindings());
  REQUIRE(r.lookup(mv::shell::char_key('O'), mv::shell::mod_ctrl, mv::shell::mode::browse)->command ==
          command_id::open);
  REQUIRE(r.lookup(mv::shell::char_key('K'), mv::shell::mod_ctrl | mv::shell::mod_shift,
                   mv::shell::mode::browse)->command == command_id::addon_cmd_1);
  const auto notes = mv::json::parse(mv::shell::addon_command_notes_json());
  REQUIRE(notes);
  REQUIRE(notes->a.size() == 2);
  REQUIRE(*notes->a[0].str("id") == "open");
  // A first-party row is not held to it (Import supersedes its own built-in rows).
  addon_command_row ours = row("import", 'I', mv::shell::mod_ctrl | mv::shell::mod_shift);
  ours.addon = "import";
  ours.script = false;
  mv::shell::set_addon_commands(std::vector<addon_command_row>{ours});
  REQUIRE(mv::shell::addon_command(command_id::addon_cmd_0)->k == mv::shell::char_key('I'));
  REQUIRE(mv::shell::addon_command_notes_json() == "[]");
  mv::shell::set_addon_commands({});
  mv::shell::reset_live_bindings();
}

TEST_CASE("issue #182: menu chords follow the live table and its crop mask", "[shell][commands]") {
  mv::shell::reset_live_bindings();
  const auto chord_of = [](command_id id) {
    const binding* b = menu_chord(id);
    return b ? key_label(b->k, b->mods) : std::string();
  };
  // The Mac menu's ⌘, ⌘N ⌘O ⇧⌘E ⌘W, read from the table.
  REQUIRE(chord_of(command_id::open_settings) == "Ctrl+,");
  REQUIRE(chord_of(command_id::new_window) == "Ctrl+N");
  REQUIRE(chord_of(command_id::open) == "Ctrl+O");
  REQUIRE(chord_of(command_id::folder_tree) == "Ctrl+Shift+E");
  REQUIRE(chord_of(command_id::close_window) == "Ctrl+W");
  // No Ctrl row: the router keeps the key. A chord two commands share by mode
  // (Ctrl+S: Export on a still, clip tools on a clip) is never a menu's.
  REQUIRE(menu_chord(command_id::next) == nullptr);
  REQUIRE(menu_chord(command_id::export_image) == nullptr);

  // Mark all onto Ctrl+O swaps Open onto Ctrl+A; the menu follows both.
  const auto rows = live_bindings();
  const auto it = std::find_if(rows.begin(), rows.end(),
                               [](const binding& b) { return b.command == command_id::mark_all; });
  REQUIRE(it != rows.end());
  REQUIRE(rebind_live(static_cast<int>(it - rows.begin()), char_key('O'), mod_ctrl));
  REQUIRE(chord_of(command_id::open) == "Ctrl+A");
  REQUIRE(chord_of(command_id::mark_all) == "Ctrl+O");
  mv::shell::reset_live_bindings();
  REQUIRE(chord_of(command_id::open) == "Ctrl+O");

  // Walking away mid-crop drops the draft: Open, Next, First, Settings and the
  // folder tree have no crop row, so their menu items are off there.
  for (const auto id : {command_id::open, command_id::open_folder, command_id::next, command_id::prev,
                        command_id::first, command_id::last, command_id::open_settings,
                        command_id::folder_tree}) {
    INFO(static_cast<int>(id));
    REQUIRE_FALSE(command_live_in(id, kCrop));
    REQUIRE(command_live_in(id, kBrowse));
  }
  REQUIRE(command_live_in(command_id::rotate_cw, kCrop));
  REQUIRE(command_live_in(command_id::help, kCrop));
  REQUIRE(command_live_in(command_id::new_window, kCrop));
}

// Issue #209: Shift+Z is 100 % on the AF point. The Shift twin of the loupe; on a
// still only, and the strip's typeahead keeps a shifted letter.
TEST_CASE("Shift+Z zooms to the AF point on a still and nowhere else", "[shell][router]") {
  key_router r;
  r.rebuild(default_bindings());
  REQUIRE(r.on_key(down(char_key('Z'), mod_shift), still()).command == command_id::zoom_af_point);
  // Edge: typematic repeat does not re-fire it.
  REQUIRE_FALSE(r.on_key(rep(char_key('Z'), mod_shift), still()).handled);
  // A clip has no AF points.
  REQUIRE_FALSE(r.on_key(down(char_key('Z'), mod_shift), clip()).handled);
  // Gallery and filmstrip focus: a shifted letter is typeahead / not ours.
  auto g = still();
  g.gallery_open = true;
  REQUIRE_FALSE(r.on_key(down(char_key('Z'), mod_shift), g).handled);
  auto strip = still();
  strip.focus = focus_kind::filmstrip;
  REQUIRE_FALSE(r.on_key(down(char_key('Z'), mod_shift), strip).handled);
  // Crop owns its keys.
  auto c = still();
  c.crop = true;
  REQUIRE_FALSE(r.on_key(down(char_key('Z'), mod_shift), c).handled);
  // Plain Z is still the loupe, and with it held Shift+Z still reaches browse.
  REQUIRE(r.on_key(down(char_key('Z')), still()).command == command_id::loupe);
  auto held = still();
  held.loupe_held = true;
  REQUIRE(r.on_key(down(char_key('Z'), mod_shift), held).command == command_id::zoom_af_point);
  // Listed by `?` and Settings under its own name.
  const std::string sheet = describe_commands();
  REQUIRE(sheet.find("Zoom to AF point\tShift+Z") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Issue #152: key-to-command routing for the ids no case above named. Each case
// asserts what a key does in the mode a user meets it in, and where it stops.
// ---------------------------------------------------------------------------

namespace {

// A tap: the down's command, with the key released again so a later event on
// the same key starts fresh (a hold pins its command until key-up, #416).
command_id routed(key_router& r, key k, std::uint8_t mods, const view_state& s) {
  const command_id c = r.on_key(down(k, mods), s).command;
  (void)r.on_key(up(k, mods), s);
  return c;
}

view_state trimming() {
  view_state s = clip();
  s.trim = true;
  return s;
}

view_state cropping() {
  view_state s = still();
  s.crop = true;
  return s;
}

view_state in_slideshow() {
  view_state s = still();
  s.slideshow = true;
  return s;
}

view_state in_gallery() {
  view_state s = still();
  s.gallery_open = true;
  return s;
}

}  // namespace

TEST_CASE("up and down pan, left and right walk, Shift+arrows pan four ways",
          "[shell][router][pan]") {
  // The router has no zoom: at fit the host turns ↑ ↓ into no pan on a still
  // and volume on a clip (docs/design/16). What it owns is that these are the pan
  // rows, and that ← → stay navigation even when zoomed.
  key_router r;
  for (const view_state& s : {still(), clip()}) {
    CHECK(routed(r, key::up, mod_none, s) == command_id::pan_up);
    CHECK(routed(r, key::down, mod_none, s) == command_id::pan_down);
    CHECK(routed(r, key::left, mod_none, s) == command_id::prev);
    CHECK(routed(r, key::right, mod_none, s) == command_id::next);
    CHECK(routed(r, key::up, mod_shift, s) == command_id::pan_up);
    CHECK(routed(r, key::down, mod_shift, s) == command_id::pan_down);
    CHECK(routed(r, key::left, mod_shift, s) == command_id::pan_left);
    CHECK(routed(r, key::right, mod_shift, s) == command_id::pan_right);
    // Panning is a walk key: a held arrow keeps panning.
    CHECK(r.on_key(rep(key::up), s).command == command_id::pan_up);
    CHECK(r.on_key(rep(key::right, mod_shift), s).command == command_id::pan_right);
  }
  // The arrows mean something else in the gallery, in crop and in a slideshow.
  CHECK(routed(r, key::up, mod_none, in_gallery()) == command_id::gallery_up);
  CHECK(routed(r, key::down, mod_none, in_gallery()) == command_id::gallery_down);
  CHECK(routed(r, key::up, mod_none, cropping()) == command_id::crop_move_up);
  CHECK(routed(r, key::left, mod_shift, cropping()) == command_id::crop_narrower);
  CHECK_FALSE(r.on_key(down(key::up), in_slideshow()).handled);
  CHECK(routed(r, key::right, mod_none, in_slideshow()) == command_id::next);
}

TEST_CASE("Ctrl+Shift+C is copy_path while Shift+C is crop_mode", "[shell][router][copy]") {
  key_router r;
  const key c = char_key('C');
  const view_state s = still();
  CHECK(routed(r, c, mod_none, s) == command_id::clipping);
  CHECK(routed(r, c, mod_shift, s) == command_id::crop_mode);
  CHECK(routed(r, c, mod_ctrl, s) == command_id::copy_clipboard);
  CHECK(routed(r, c, mod_ctrl | mod_shift, s) == command_id::copy_path);
  CHECK(routed(r, c, mod_ctrl | mod_alt, s) == command_id::copy_flattened);
  CHECK(routed(r, char_key('S'), mod_ctrl | mod_shift, s) == command_id::share);
  CHECK(routed(r, char_key('S'), mod_ctrl, s) == command_id::export_image);

  // On a clip: no crop, no flattened copy (a clip's frame is the clip tools'),
  // Ctrl+S is the clip tools; the path and Share are the same.
  const view_state v = clip();
  CHECK_FALSE(r.on_key(down(c, mod_shift), v).handled);
  CHECK_FALSE(r.on_key(down(c, mod_ctrl | mod_alt), v).handled);
  CHECK(routed(r, c, mod_ctrl | mod_shift, v) == command_id::copy_path);
  CHECK(routed(r, char_key('S'), mod_ctrl | mod_shift, v) == command_id::share);
  CHECK(routed(r, char_key('S'), mod_ctrl, v) == command_id::clip_tools);

  // Edge keys: holding the chord copies once.
  CHECK_FALSE(r.on_key(rep(c, mod_ctrl | mod_shift), s).handled);
}

TEST_CASE("Ctrl+P prints while plain P stays trim preview", "[shell][router][print]") {
  key_router r;
  const key p = char_key('P');
  // Issue #614: the photo on screen, the marks from a clip or the gallery.
  CHECK(routed(r, p, mod_ctrl, still()) == command_id::print);
  CHECK(routed(r, p, mod_ctrl, clip()) == command_id::print);
  CHECK(routed(r, p, mod_ctrl, in_gallery()) == command_id::print);
  CHECK(routed(r, p, mod_none, trimming()) == command_id::trim_preview);
  // Not mid-crop (the draft is not the stack yet) and not in a slideshow.
  CHECK_FALSE(r.on_key(down(p, mod_ctrl), cropping()).handled);
  CHECK_FALSE(r.on_key(down(p, mod_ctrl), in_slideshow()).handled);
  // One dialog per press.
  CHECK_FALSE(r.on_key(rep(p, mod_ctrl), still()).handled);
}

TEST_CASE("F7 / F8 copy and move, Ctrl+D unmarks, Ctrl+Shift+F7 imports", "[shell][router][marks]") {
  key_router r;
  for (const view_state& s : {still(), clip(), in_gallery()}) {
    CHECK(routed(r, key::f7, mod_none, s) == command_id::copy_to);
    CHECK(routed(r, key::f7, mod_shift, s) == command_id::copy_to_pick);
    CHECK(routed(r, key::f8, mod_none, s) == command_id::move_to);
    CHECK(routed(r, key::f8, mod_shift, s) == command_id::move_to_pick);
    CHECK(routed(r, char_key('A'), mod_ctrl, s) == command_id::mark_all);
    CHECK(routed(r, char_key('D'), mod_ctrl, s) == command_id::unmark_all);
    CHECK(routed(r, key::f7, mod_ctrl | mod_shift, s) == command_id::import_now);
  }
  // A held F8 moves one file, not one per typematic repeat.
  CHECK_FALSE(r.on_key(rep(key::f8), still()).handled);
  // Not in a slideshow: a file operation is not something to fire by accident there.
  CHECK_FALSE(r.on_key(down(key::f8), in_slideshow()).handled);
  CHECK_FALSE(r.on_key(down(char_key('D'), mod_ctrl), in_slideshow()).handled);
  // Import's rows belong to the Import add-on's family.
  CHECK(addon_family_of(command_id::import_now) == addon_family::import);
}

TEST_CASE("go-to, the folder tree and up one folder", "[shell][router][folders]") {
  key_router r;
  for (const view_state& s : {still(), clip(), in_gallery()}) {
    CHECK(routed(r, char_key('G'), mod_ctrl, s) == command_id::go_to);
    CHECK(routed(r, char_key('E'), mod_ctrl | mod_shift, s) == command_id::folder_tree);
    CHECK(routed(r, key::up, mod_ctrl, s) == command_id::folder_up);
  }
  // Ctrl+Left / Right are the sibling folders outside trim (inside, keyframes).
  CHECK(routed(r, key::left, mod_ctrl, clip()) == command_id::folder_prev);
  CHECK(routed(r, key::right, mod_ctrl, clip()) == command_id::folder_next);
  // Crop owns its keys: no tree mid-crop, which would throw the crop away.
  CHECK_FALSE(r.on_key(down(char_key('E'), mod_ctrl | mod_shift), cropping()).handled);
  CHECK_FALSE(r.on_key(down(char_key('G'), mod_ctrl), in_slideshow()).handled);
  CHECK_FALSE(r.on_key(rep(key::up, mod_ctrl), still()).handled);  // edge: one level per press
}

TEST_CASE("`.` is blackout in a slideshow, a frame on a clip, straighten in crop",
          "[shell][router][display]") {
  key_router r;
  const key dot = char_key('.');
  CHECK(routed(r, dot, mod_none, in_slideshow()) == command_id::blackout);
  CHECK(routed(r, dot, mod_none, clip()) == command_id::frame_forward);
  CHECK(routed(r, dot, mod_none, cropping()) == command_id::straighten_cw);
  CHECK_FALSE(r.on_key(down(dot), still()).handled);
  CHECK_FALSE(r.on_key(rep(dot), in_slideshow()).handled);

  // The Shift twins of O and I: AF points and the eyedropper.
  const view_state s = still();
  CHECK(routed(r, char_key('O'), mod_none, s) == command_id::info_overlay);
  CHECK(routed(r, char_key('O'), mod_shift, s) == command_id::af_points);
  CHECK(routed(r, char_key('I'), mod_none, s) == command_id::metadata_pane);
  CHECK(routed(r, char_key('I'), mod_shift, s) == command_id::eyedropper);
  CHECK(routed(r, char_key('I'), mod_shift, clip()) == command_id::eyedropper);
  CHECK_FALSE(r.on_key(down(char_key('I'), mod_shift), in_slideshow()).handled);
}

TEST_CASE("trim-mode chords: Ctrl+arrows walk keyframes, Ctrl+X removes the middle",
          "[shell][router][trim]") {
  key_router r;
  const view_state t = trimming();
  CHECK(routed(r, key::right, mod_ctrl, t) == command_id::keyframe_next);
  CHECK(routed(r, key::left, mod_ctrl, t) == command_id::keyframe_prev);
  // A held Ctrl+→ walks keyframe after keyframe.
  CHECK(r.on_key(rep(key::right, mod_ctrl), t).command == command_id::keyframe_next);
  CHECK(routed(r, char_key('X'), mod_ctrl, t) == command_id::trim_remove_middle);
  CHECK(routed(r, char_key('B'), mod_ctrl, t) == command_id::clip_split);
  // Trim layers over video: the transport still drives the clip.
  CHECK(routed(r, key::space, mod_none, t) == command_id::play_pause);

  // Out of trim, the same chords are folder navigation, a split, or nothing.
  const view_state v = clip();
  CHECK(routed(r, key::right, mod_ctrl, v) == command_id::folder_next);
  CHECK(routed(r, char_key('B'), mod_ctrl, v) == command_id::clip_split);
  CHECK_FALSE(r.on_key(down(char_key('X'), mod_ctrl), v).handled);
  CHECK_FALSE(r.on_key(down(char_key('B'), mod_ctrl), still()).handled);
  // Trim needs a clip: on a still the flag is ignored and Ctrl+X does nothing.
  view_state not_a_clip = still();
  not_a_clip.trim = true;
  CHECK_FALSE(r.on_key(down(char_key('X'), mod_ctrl), not_a_clip).handled);
}

TEST_CASE("Ctrl+I edits the comment wherever the pane can open", "[shell][router][metadata]") {
  key_router r;
  for (const view_state& s : {still(), clip(), in_gallery()}) {
    CHECK(routed(r, char_key('I'), mod_ctrl, s) == command_id::edit_comment);
  }
  CHECK_FALSE(r.on_key(down(char_key('I'), mod_ctrl), in_slideshow()).handled);
  // A focused text field (the comment box itself) owns Ctrl+I.
  view_state typing = still();
  typing.focus = focus_kind::text;
  CHECK_FALSE(r.on_key(down(char_key('I'), mod_ctrl), typing).handled);
}

TEST_CASE("Find similar and N / Shift+N route on a clip; the host gates them on the AI pack",
          "[shell][router][search]") {
  key_router r;
  CHECK(routed(r, char_key('F'), mod_ctrl | mod_shift, still()) == command_id::search_similar);
  CHECK(routed(r, char_key('F'), mod_ctrl | mod_shift, clip()) == command_id::search_similar);
  CHECK(routed(r, char_key('N'), mod_none, clip()) == command_id::search_next_match);
  CHECK(routed(r, char_key('N'), mod_shift, clip()) == command_id::search_prev_match);
  // N is free on a still (and in trim it falls through to the video row).
  CHECK_FALSE(r.on_key(down(char_key('N')), still()).handled);
  CHECK(routed(r, char_key('N'), mod_none, trimming()) == command_id::search_next_match);

  // The router is the table; whether the command may run is the AI family's
  // availability, which the hosts check before dispatch (shell/main.cpp,
  // shell/main_mac.mm) and describe_commands applies to `?`.
  for (const command_id id : {command_id::search_similar, command_id::search_next_match,
                              command_id::search_prev_match}) {
    CHECK(addon_family_of(id) == addon_family::ai);
    set_addon_commands_available(addon_family::ai, false);
    CHECK_FALSE(addon_command_available(id));
    set_addon_commands_available(addon_family::ai, true);
    CHECK(addon_command_available(id));
  }
  set_addon_commands_available(addon_family::ai, false);
  CHECK(describe_commands().find("\tNext matching moment\t") == std::string::npos);
  set_addon_commands_available(addon_family::ai, true);
  CHECK(describe_commands().find("\tNext matching moment\tN\t") != std::string::npos);
  CHECK(describe_commands().find("\tPrevious matching moment\tShift+N\t") != std::string::npos);
  set_addon_commands_available(addon_family::ai, false);
}

TEST_CASE("the adjust sliders and crop presets are island-only: keyless, unbound, unlisted",
          "[shell][commands][island]") {
  const command_id island_only[] = {
      command_id::adjust_exposure,    command_id::adjust_contrast, command_id::adjust_saturation,
      command_id::adjust_temperature, command_id::adjust_tint,     command_id::adjust_reset,
      command_id::crop_aspect_set,    command_id::crop_straighten_set,
  };
  const std::string listed = describe_commands();
  for (const command_id id : island_only) {
    const command_info* info = find_command(id);
    REQUIRE(info != nullptr);
    INFO(info->name);
    CHECK(info->keyless);
    for (const binding& b : default_bindings()) {
      CHECK(b.command != id);
      CHECK(b.hold != id);
      CHECK(b.release != id);
    }
    // `?` lists keys; these have none, so the sheet never shows them.
    CHECK(listed.find(std::string("\t") + info->name + "\t") == std::string::npos);
  }
  // Their pane-opening siblings are keyed: Shift+A on a still, A / X in crop.
  key_router r;
  CHECK(routed(r, char_key('A'), mod_shift, still()) == command_id::adjust_pane);
  CHECK(routed(r, char_key('A'), mod_none, cropping()) == command_id::crop_aspect_cycle);
  CHECK(routed(r, char_key('X'), mod_none, cropping()) == command_id::crop_aspect_swap);
}

// docs/plans/edit-refresh.md S3 (verify line): tool mode on a still.
TEST_CASE("tool mode: sizes, never rotates or trashes, walks only when nothing is pending", "[shell][router][tool]") {
  key_router r;
  view_state s = still();
  s.tool = true;
  CHECK(resolve_mode(s) == mode::tool);
  // Only on a still, and crop wins.
  view_state c = clip();
  c.tool = true;
  CHECK(resolve_mode(c) != mode::tool);
  view_state cropping = s;
  cropping.crop = true;
  CHECK(resolve_mode(cropping) == mode::crop);

  // [ ] size the tool, with repeat, and never rotate.
  CHECK(r.on_key(down(char_key('[')), s).command == command_id::tool_smaller);
  CHECK(r.on_key(rep(char_key('[')), s).command == command_id::tool_smaller);
  (void)r.on_key(up(char_key('[')), s);
  CHECK(r.on_key(down(char_key(']')), s).command == command_id::tool_bigger);
  (void)r.on_key(up(char_key(']')), s);
  // Without a tool they still rotate.
  CHECK(r.on_key(down(char_key('[')), still()).command == command_id::rotate_ccw);
  (void)r.on_key(up(char_key('[')), still());

  // Delete / Backspace clear strokes; never the Bin, never the previous photo.
  CHECK(r.on_key(down(key::del), s).command == command_id::tool_clear);
  CHECK(r.on_key(down(key::backspace), s).command == command_id::tool_clear);
  s.tool_pending = true;
  CHECK(r.on_key(down(key::del), s).command == command_id::tool_clear);
  s.tool_pending = false;
  CHECK(r.on_key(down(key::del), still()).command == command_id::delete_to_recycle_bin);

  // The geometry is refused, and says so.
  for (const auto& [k, mods] : {std::pair{char_key('H'), mod_none}, std::pair{char_key('V'), mod_none},
                                std::pair{char_key('C'), mod_shift}}) {
    const route blocked = r.on_key(down(k, static_cast<std::uint8_t>(mods)), s);
    CHECK(blocked.command == command_id::none);
    CHECK(blocked.handled);
    CHECK(blocked.blocked);
  }

  // A / D walk while nothing is pending, and are dead while something is.
  CHECK(r.on_key(down(char_key('D')), s).command == command_id::next);
  (void)r.on_key(up(char_key('D')), s);
  CHECK(r.on_key(down(char_key('A')), s).command == command_id::prev);
  (void)r.on_key(up(char_key('A')), s);
  s.tool_pending = true;
  for (const key k : {char_key('A'), char_key('D'), key::left, key::right, key::home, key::end, key::page_down}) {
    const route dead = r.on_key(down(k), s);
    INFO("key " << static_cast<int>(k));
    CHECK(dead.command == command_id::none);
    CHECK(dead.handled);
    CHECK(dead.blocked);
    (void)r.on_key(up(k), s);
  }
  CHECK(r.on_key(down(key::up, mod_ctrl), s).blocked);  // up a folder
  // A held key says why once, not per repeat.
  CHECK_FALSE(r.on_key(rep(char_key('D')), s).blocked);
  s.tool_pending = false;
  // A walk held from before a stroke landed stops once strokes are pending.
  CHECK(r.on_key(down(char_key('D')), s).command == command_id::next);
  CHECK(r.on_key(rep(char_key('D')), s).command == command_id::next);
  s.tool_pending = true;
  const route held_walk = r.on_key(rep(char_key('D')), s);
  CHECK(held_walk.command == command_id::none);
  CHECK(held_walk.handled);
  (void)r.on_key(up(char_key('D')), s);
  s.tool_pending = false;

  // Space pans (momentary), and is never next.
  const route pan = r.on_key(down(key::space), s);
  CHECK(pan.command == command_id::tool_pan);
  CHECK(r.on_key(rep(key::space), s).command == command_id::none);
  CHECK(r.on_key(up(key::space), s).command == command_id::tool_pan_release);
  CHECK(r.on_key(down(key::space), still()).command == command_id::next);
  (void)r.on_key(up(key::space), still());

  // Undo / redo are one stroke or spot; Enter applies; B arms the brush.
  CHECK(r.on_key(down(char_key('Z'), mod_ctrl), s).command == command_id::tool_undo);
  CHECK(r.on_key(down(char_key('Z'), mod_ctrl | mod_shift), s).command == command_id::tool_redo);
  CHECK(r.on_key(down(char_key('Z'), mod_ctrl), still()).command == command_id::undo_edit);
  CHECK(r.on_key(down(key::enter), s).command == command_id::tool_apply);
  CHECK(r.on_key(down(key::enter), still()).command == command_id::edit_workspace);
  CHECK(r.on_key(down(char_key('B')), still()).command == command_id::tool_brush);
  CHECK(r.on_key(down(char_key('B')), s).command == command_id::tool_brush);
  CHECK(r.on_key(down(char_key('B')), clip()).command == command_id::none);
  // Browse keys the tool does not touch keep working underneath.
  CHECK(r.on_key(down(char_key('0')), s).command == command_id::fit);
  CHECK(r.on_key(down(char_key('S'), mod_ctrl), s).command == command_id::export_image);
}

TEST_CASE("tool mode: Esc puts the tool down after crop and before the pane", "[shell][router][tool]") {
  key_router r;
  view_state s = still();
  s.tool = true;
  s.pane_open = true;
  CHECK(resolve_back(s) == back_target::tool);
  CHECK(r.on_key(down(key::escape), s).back == back_target::tool);
  view_state t = s;
  t.focus = focus_kind::text;
  CHECK(resolve_back(t) == back_target::blur_text);
  view_state p = s;
  p.popup_open = true;
  CHECK(resolve_back(p) == back_target::popup);
  view_state c = s;
  c.crop = true;
  CHECK(resolve_back(c) == back_target::crop);
  s.tool = false;
  CHECK(resolve_back(s) == back_target::pane);
  CHECK(blocked_in_tool(command_id::rotate_cw, false));
  CHECK(blocked_in_tool(command_id::delete_to_recycle_bin, false));
  CHECK_FALSE(blocked_in_tool(command_id::next, false));
  CHECK(blocked_in_tool(command_id::next, true));
  CHECK_FALSE(blocked_in_tool(command_id::fit, true));
}

TEST_CASE("review mode: the Clear-out keys, over the item's own keys, never walking or binning", "[shell][router][clearout]") {
  key_router r;
  view_state s = still();
  s.list_open = true;
  s.review = true;
  CHECK(resolve_mode(s) == mode::review);
  // Not over an empty canvas, a popup or Settings; the gallery covers it.
  view_state empty = s;
  empty.item = item_kind::none;
  CHECK(resolve_mode(empty) != mode::review);
  view_state popup = s;
  popup.popup_open = true;
  CHECK(resolve_mode(popup) != mode::review);
  view_state gallery = s;
  gallery.gallery_open = true;
  CHECK(resolve_mode(gallery) == mode::gallery);

  // #832 §2.3: X / ← bin, K / → keep, ↓ / S skip, Ctrl+Z undo, Shift+K keep all like this.
  const std::pair<key, std::uint8_t> keys[] = {
      {char_key('X'), mod_none}, {key::left, mod_none},  {char_key('K'), mod_none}, {key::right, mod_none},
      {key::down, mod_none},     {char_key('S'), mod_none}, {char_key('Z'), mod_ctrl}, {char_key('K'), mod_shift}};
  const command_id want[] = {command_id::clearout_bin,  command_id::clearout_bin,  command_id::clearout_keep,
                             command_id::clearout_keep, command_id::clearout_skip, command_id::clearout_skip,
                             command_id::clearout_undo, command_id::clearout_keep_like};
  for (std::size_t i = 0; i < std::size(keys); ++i) {
    for (const view_state& v : {s, [&] {
           view_state c = clip();
           c.list_open = true;
           c.review = true;
           return c;
         }()}) {
      const route got = r.on_key(down(keys[i].first, keys[i].second), v);
      CHECK(got.command == want[i]);
      (void)r.on_key(up(keys[i].first, keys[i].second), v);
    }
  }
  // A held key decides once, not per typematic repeat.
  CHECK(r.on_key(down(char_key('K')), s).command == command_id::clearout_keep);
  CHECK(r.on_key(rep(char_key('K')), s).command == command_id::none);
  (void)r.on_key(up(char_key('K')), s);

  // The item's own keys still work: Space plays the clip, Shift+M unmutes it, F fullscreens.
  view_state c = clip();
  c.list_open = true;
  c.review = true;
  CHECK(resolve_mode(c) == mode::review);
  CHECK(r.on_key(down(key::space), c).command == command_id::play_pause);
  (void)r.on_key(up(key::space), c);
  CHECK(r.on_key(down(char_key('M'), mod_shift), c).command == command_id::mute);
  (void)r.on_key(up(char_key('M'), mod_shift), c);
  CHECK(r.on_key(down(char_key('F')), s).command == command_id::fullscreen);
  (void)r.on_key(up(char_key('F')), s);

  // Walking, the Bin, rotating and opening something else are refused, not passed on.
  for (const auto& [k, mods] : {std::pair{char_key('A'), mod_none}, std::pair{char_key('D'), mod_none},
                                std::pair{key::del, mod_none}, std::pair{key::home, mod_none},
                                std::pair{char_key('O'), mod_ctrl}, std::pair{char_key('['), mod_none}}) {
    const route refused = r.on_key(down(k, static_cast<std::uint8_t>(mods)), s);
    CHECK(refused.command == command_id::none);
    CHECK(refused.handled);
    (void)r.on_key(up(k, static_cast<std::uint8_t>(mods)), s);
  }
  CHECK(blocked_in_review(command_id::delete_to_recycle_bin));
  CHECK(blocked_in_review(command_id::reject));
  CHECK(blocked_in_review(command_id::next));
  // Nothing leaves its place or is renamed under its decision (the review's findings).
  for (command_id id : {command_id::move_to, command_id::move_to_pick, command_id::rename_file,
                        command_id::paste_files, command_id::new_folder}) {
    CHECK(blocked_in_review(id));
  }
  const route f2 = r.on_key(down(key::f2), s);
  CHECK(f2.command == command_id::none);
  CHECK(f2.handled);
  (void)r.on_key(up(key::f2), s);
  CHECK_FALSE(blocked_in_review(command_id::set_rating_5));
  CHECK_FALSE(blocked_in_review(command_id::clearout_keep));

  // Without the review the same keys are the viewer's again.
  view_state plain = s;
  plain.review = false;
  CHECK(r.on_key(down(char_key('X')), plain).command == command_id::reject);
  (void)r.on_key(up(char_key('X')), plain);
  CHECK(r.on_key(down(key::right), plain).command == command_id::next);
  (void)r.on_key(up(key::right), plain);
}

TEST_CASE("review mode: Esc leaves the review after the overlays, before the result list", "[shell][router][clearout]") {
  key_router r;
  view_state s = still();
  s.list_open = true;
  s.review = true;
  CHECK(resolve_back(s) == back_target::review);
  CHECK(r.on_key(down(key::escape), s).back == back_target::review);
  view_state pane = s;
  pane.pane_open = true;
  CHECK(resolve_back(pane) == back_target::pane);
  view_state full = s;
  full.fullscreen = true;
  CHECK(resolve_back(full) == back_target::fullscreen);
  s.review = false;
  CHECK(resolve_back(s) == back_target::result_list);
}

TEST_CASE("the Clear-out commands are the AI pack's, unbound outside review, named for keymaps", "[shell][router][clearout]") {
  for (command_id id : {command_id::clearout_open, command_id::clearout_bin, command_id::clearout_keep,
                        command_id::clearout_skip, command_id::clearout_undo, command_id::clearout_keep_like}) {
    CHECK(addon_family_of(id) == addon_family::ai);
    CHECK(command_by_slug(command_slug(id)) == id);
  }
  CHECK(addon_family_of(command_id::clearout_review) == addon_family::none);
  const command_info* review = find_command(command_id::clearout_review);
  REQUIRE(review != nullptr);
  CHECK(review->keyless);
  // Clear out… has no default key; the review's rows live only in review mode.
  for (const binding& b : default_bindings()) {
    if (b.command == command_id::clearout_open) CHECK(b.k == key::none);
    if (b.command >= command_id::clearout_bin && b.command <= command_id::clearout_keep_like) CHECK(b.modes == kReview);
  }
}
