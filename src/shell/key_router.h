// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The one key router (docs/design/16-commands.md). Runs on the UI thread, before the
// island's pre-translate. Pure: no Win32, no allocation, no I/O on keydown.
#pragma once

#include <array>
#include <cstdint>

#include "shell/commands.h"

namespace mv::shell {

enum class focus_kind : std::uint8_t {
  canvas = 0,
  command_bar = 1,
  filmstrip = 2,
  gallery = 3,
  transport = 4,
  text = 5,  // a XAML text control: keys belong to it; Esc blurs back
  // PR 9: the metadata pane or the folder tree holds focus (docs/design/16 "Pane" mode).
  // In-pane traversal belongs to XAML; Esc walks back out to the canvas.
  pane = 6,
};

enum class item_kind : std::uint8_t { none, still, clip, animation };

// Read from app state at every keydown. Nothing here is remembered between
// keys, so a slideshow that advances from a clip to a still cannot leave Space
// bound to the clip.
struct view_state {
  focus_kind focus = focus_kind::canvas;
  item_kind item = item_kind::none;
  bool gallery_open = false;
  bool slideshow = false;
  bool fullscreen = false;
  bool loupe_held = false;  // Z is down: arrows nudge the loupe
  bool popup_open = false;  // `?`, go-to or find flyout is up
  bool settings_open = false;  // the settings screen covers the canvas
  bool motion_playing = false;  // `;` is playing a Live Photo's motion (PR 7)
  bool text_selected = false;   // text in images: words are selected on the canvas
  bool pane_open = false;  // PR 8+
  bool crop = false;       // PR 10: crop mode on the canvas
  bool trim = false;       // PR 13: trim armed on the current clip
  bool game = false;       // the empty-window runner is up (Space on an empty view)
  // Milestone H: a search result list ("Search: ...") is open in place of a
  // folder and there is somewhere to go back to (docs/design/16 `Esc`).
  bool list_open = false;
  // Issue #416 (was #361): on a clip, ← → skip ±2 s (mode::skim) only while
  // the filmstrip is hidden; with the strip up they walk the folder, playing or
  // paused. The default keeps a bare view_state walking: strip up.
  bool filmstrip_visible = true;
  // docs/plans/edit-refresh.md S3: a canvas tool is armed on the still
  // (shell/canvas_tool.h), and whether it holds strokes not yet applied. Tool
  // mode layers over browse; `tool_pending` makes walking away a refusal
  // (owner call G: A/D are dead while strokes are pending).
  bool tool = false;
  bool tool_pending = false;
  // Issue #578: two-up compare is up over a still, and whether its left half
  // is a pinned reference. Esc unpins first, then leaves compare.
  bool compare = false;
  bool compare_pinned = false;
  // #832 S2: a Clear-out review is on the canvas (the AI chrome's list). Review
  // mode layers over the item's own mode while nothing covers the canvas.
  bool review = false;
  bool survey = false;  // issue #579: survey is up over a still
};

[[nodiscard]] mode resolve_mode(const view_state& s) noexcept;

// docs/design/16: Esc walks out — crop, pane, fullscreen / slideshow, canvas. It never
// quits: `none` means there is nothing left to leave.
enum class back_target : std::uint8_t {
  none,
  blur_text,
  popup,
  motion,  // stop a Live Photo's motion and return to the still
  crop,
  trim,  // PR 13: disarm trim (markers kept for the clip until it changes)
  pane,
  gallery,
  settings,
  slideshow,
  fullscreen,
  canvas_focus,
  game,  // leave the empty-window runner (dino_game.h)
  result_list,  // Milestone H: back from a result list to its folder ("Back to folder")
  text_selection,  // text in images: clear the selected words (shell/text_select.h)
  // docs/plans/edit-refresh.md S3: put the canvas tool down (strokes kept,
  // dimmed). Appended: after crop, before the pane.
  tool,
  // Issue #578: drop compare's pinned reference, then leave compare. Appended;
  // after the gallery (which covers the canvas), before slideshow / fullscreen.
  compare_unpin,
  compare,
  // #832 S2: leave the Clear-out review (its decisions are kept), before the
  // result list it is shown in. Appended.
  review,
  survey,  // issue #579: leave survey (the focused still stays current)
};

// docs/plans/edit-refresh.md S3: what tool mode refuses of the browse rows it
// layers over. Always the geometry (rotate, flip, crop) and the Bin, so strokes
// are never silently wiped and Delete never trashes the photo being brushed;
// while strokes are pending (`pending`), also walking away (next / prev /
// first / last / the folder walks, page skips). The host says why
// ("Remove or clear the strokes first").
[[nodiscard]] bool blocked_in_tool(command_id id, bool pending) noexcept;

// #832 S2: what review mode refuses of the rows underneath it: walking (the
// review moves through its list itself), the Bin (nothing leaves its place
// until the final summary), moving or renaming it, adding files, and the geometry.
[[nodiscard]] bool blocked_in_review(command_id id) noexcept;

// docs/plans/edit-refresh.md S4a: what strokes refuse in any mode, the tool
// armed or put down with them kept: a turn or a flip, which would move the
// photo out from under them. The host shows "Remove or clear the strokes
// first" and greys the menu items.
[[nodiscard]] bool blocked_by_strokes(command_id id) noexcept;

[[nodiscard]] back_target resolve_back(const view_state& s) noexcept;

struct key_event {
  key k = key::none;
  std::uint8_t mods = mod_none;
  bool repeat = false;  // typematic
  bool up = false;
};

// The standard editing chords a text field owns (owner, 2026-09-27: "Cmd+A /
// Ctrl+A in the search bar"). With a text control focused the router already
// leaves every key but Esc to it; this names the chords a host must make sure
// the field actually gets. The Mac field editor gets them only through Edit
// menu items the viewer does not have (⌘A, ⌘C and ⌘Z are its own commands on
// the canvas), so the host hands them over; the Windows FakeInput reads them
// itself (and Ctrl+Y, Windows' other redo). Ctrl here is the host's primary
// modifier (⌘ on the Mac).
enum class text_edit : std::uint8_t { none, select_all, copy, cut, paste, undo, redo };

[[nodiscard]] text_edit text_edit_for(const key_event& e) noexcept;

struct route {
  command_id command = command_id::none;
  back_target back = back_target::none;  // set when command == back
  // True when the router owns the key even if there is nothing to dispatch
  // (a tap/hold's key-up after a tap, a momentary key's typematic repeat).
  // False sends the key on to the island.
  bool handled = false;
  // S3: tool mode refused the key's command (blocked_in_tool). `command` is
  // none and `handled` true: the host shows why instead of beeping.
  bool blocked = false;
};

class key_router {
 public:
  key_router() noexcept;

  // Rebuild the O(1) index from `rows` (the live table after a remap). Forgets
  // every held key without its release: call cancel_holds first and dispatch
  // what it returns, or a held Y / Z stays on (issue #186).
  void rebuild(std::span<const binding> rows) noexcept;

  [[nodiscard]] route on_key(const key_event& e, const view_state& s) noexcept;

  // Row for (key, mods, mode), or null. O(1): an index built once.
  [[nodiscard]] const binding* lookup(key k, std::uint8_t mods, mode m) const noexcept;

  // The window lost activation (or the canvas lost focus, or the table is
  // about to be rebuilt), so no key-up is coming. Forgets every held
  // key and writes the releases they owe (loupe off, skim settle) into
  // `released`, for the caller to dispatch. Returns how many were written.
  [[nodiscard]] std::size_t cancel_holds(std::span<command_id> released) noexcept;

  static constexpr int kHeldSlots = 4;

 private:
  // The release a hold owes is copied out of its row: a remap or an add-on's
  // rows can rewrite the table (and move it) while the key is still down.
  // `row` is compared, never read, once the hold is recorded.
  struct held {
    const binding* row = nullptr;
    key k = key::none;
    command_id hold = command_id::none;  // the per-repeat command (tap/hold, or a plain repeat row)
    command_id release = command_id::none;
    bool momentary = false;
    bool repeated = false;
  };

  [[nodiscard]] held* find_held(key k) noexcept;
  [[nodiscard]] held* claim_held(key k) noexcept;

  static constexpr int kSlots = kKeyCount * kModCombos * kModeCount;
  std::array<std::uint8_t, kSlots> index_{};  // 0 = unbound, else row + 1
  const binding* rows_ = nullptr;
  std::size_t row_count_ = 0;
  // Holds are per key, so holding Z and then tapping Q cannot lose Z's release.
  std::array<held, kHeldSlots> held_{};
};

}  // namespace mv::shell
