// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The culling set (issues #578, #579, #581, #582, #602): the pure parts both
// labs and both hosts share. GPU draws are checked on the hosts; this file
// covers the maths and the routing behind them.
#include <catch2/catch_test_macros.hpp>

#include <cstring>

#include "shell/commands.h"
#include "shell/compare.h"
#include "shell/key_router.h"

using namespace mv::shell;

namespace {

key_event down(key k, std::uint8_t mods = mod_none) { return {k, mods, false, false}; }

view_state still() {
  view_state s;
  s.item = item_kind::still;
  return s;
}

}  // namespace

// ---------------------------------------------------------------------------
// Issue #578: compare's pinned reference.

TEST_CASE("compare pin: P pins in browse, stays trim preview in trim", "[shell][culling][compare]") {
  key_router r;
  CHECK(r.on_key(down(char_key('P')), still()).command == command_id::compare_pin);
  view_state clip;
  clip.item = item_kind::clip;
  clip.trim = true;
  CHECK(r.on_key(down(char_key('P')), clip).command == command_id::trim_preview);
  // Ctrl+P stays Print.
  CHECK(r.on_key(down(char_key('P'), mod_ctrl), still()).command == command_id::print);
}

TEST_CASE("compare pin: Esc unpins first, then leaves compare", "[shell][culling][compare]") {
  key_router r;
  view_state s = still();
  s.compare = true;
  s.compare_pinned = true;
  CHECK(resolve_back(s) == back_target::compare_unpin);
  CHECK(r.on_key(down(key::escape), s).back == back_target::compare_unpin);
  s.compare_pinned = false;
  CHECK(resolve_back(s) == back_target::compare);
  s.compare = false;
  CHECK(resolve_back(s) == back_target::none);
}

TEST_CASE("compare pin: the gallery and popups go first; window states after", "[shell][culling][compare]") {
  view_state s = still();
  s.compare = true;
  s.compare_pinned = true;
  s.fullscreen = true;
  s.slideshow = true;
  CHECK(resolve_back(s) == back_target::compare_unpin);
  view_state g = s;
  g.gallery_open = true;
  CHECK(resolve_back(g) == back_target::gallery);
  view_state p = s;
  p.popup_open = true;
  CHECK(resolve_back(p) == back_target::popup);
  // Focus in a strip returns to the canvas before compare is touched.
  view_state f = still();
  f.compare = true;
  f.focus = focus_kind::filmstrip;
  CHECK(resolve_back(f) == back_target::canvas_focus);
  // A clip never splits, so an armed compare is not a level Esc walks.
  view_state c = s;
  c.item = item_kind::clip;
  CHECK(resolve_back(c) == back_target::slideshow);
}

TEST_CASE("compare pin: the left half prefers the pin, and says so", "[shell][culling][compare]") {
  CHECK(compare_left_source(true, true) == compare_left::pinned);
  CHECK(compare_left_source(true, false) == compare_left::pinned);
  CHECK(compare_left_source(false, true) == compare_left::previous);
  CHECK(compare_left_source(false, false) == compare_left::none);
  CHECK(std::strcmp(compare_left_label(compare_left::pinned), "|  pinned") == 0);
  CHECK(std::strcmp(compare_left_label(compare_left::previous), "|  previous") == 0);
}

TEST_CASE("compare pin: a pinned frame of a burst keeps the identical view", "[shell][culling][compare]") {
  // Frame 3 pinned, frame 20 on the right: same size, so the same pan and zoom.
  const compare_camera c = linked_camera(120.0f, -40.0f, 2.0f, 8192, 5464, 8192, 5464, 900, 1000);
  CHECK(c.pan_x == 120.0f);
  CHECK(c.pan_y == -40.0f);
  CHECK(c.zoom == 2.0f);
}
