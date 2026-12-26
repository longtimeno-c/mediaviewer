// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// C bridge from Swift chrome to the present lab's input_snapshot
// (src/shell/input_state.h). Implemented in src/shell/main_mac.mm, not here:
// this header only declares the boundary, same shape rule as docs/design/14-abi.md
// (POD/void args, no C++ types, no exceptions across the line) scoped down
// to what PR 18's command-bar scaffold needs.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bumps input_snapshot.fit_seq and wakes the render thread. [any-thread]
void mv_chrome_fit(void);

// Menu commands: the tag of each menu-bar item main_mac.mm builds, and what the
// in-window menus (CommandBarView.swift) pass to mv_chrome_menu. Numbers hold
// within one build only; nothing stores them.
enum MvMenuCmd : int32_t {
  kMenuOpen = 1, kMenuTrash, kMenuCopyTo, kMenuMoveTo, kMenuMark,
  kMenuFit, kMenuOneToOne, kMenuFilmstrip, kMenuGallery, kMenuFullscreen, kMenuSlideshow,
  kMenuNext, kMenuPrev, kMenuFirst, kMenuLast, kMenuHelp, kMenuOpenFolder, kMenuSettings, kMenuOverlay, kMenuReveal,
  // docs/design/26
  kMenuOpenPhotos,
  // PR 9
  kMenuMetadata, kMenuFolderTree, kMenuSortName, kMenuSortModified, kMenuSortSize, kMenuSortType,
  kMenuSortDateTaken, kMenuSortDescending,
  // PR 15
  kMenuShare, kMenuCopyPath, kMenuCopyEdited,
  // PR 29 (docs/design/20): the Edit menu, a visible way in to every edit.
  kMenuEditWorkspace, kMenuEditCrop, kMenuEditColour, kMenuRotateLeft, kMenuRotateRight,
  kMenuFlipH, kMenuFlipV, kMenuUndoEdit, kMenuResetEdits, kMenuSaveCopy, kMenuTrim,
  // docs/design/16 "Window"
  kMenuNewWindow,
  // Issue #206: View > Show, in io::kind_filter order.
  kMenuShowAll, kMenuShowPhotos, kMenuShowVideos, kMenuShowRaw, kMenuShowMarked,
  // Issue #207: View > Show's cull filters, continuing io::kind_filter order.
  kMenuShowPicks, kMenuShowNotRejected, kMenuShowRed, kMenuShowYellow, kMenuShowGreen,
  kMenuShowBlue, kMenuShowPurple,
  // Issue #210: File > Rename… (F2).
  kMenuRename,
  // Issue #429: View > Page Sidebar (Shift+T).
  kMenuPageSidebar,
  // Issue #614: File > Print… (Cmd+P).
  kMenuPrint,
  // docs/plans/edit-refresh.md S1: View > Wider / Narrower Side Pane.
  kMenuPaneWider, kMenuPaneNarrower,
  // S2: Edit > Auto Enhance.
  kMenuAutoEnhance,
  // S3: Edit > the canvas tools (tool_brush, tool_red_eye, tool_extend, tool_faces).
  kMenuToolBrush, kMenuToolRedEye, kMenuToolExtend, kMenuToolFaces,
  // The bar's Home: back to the welcome card, nothing open (owner 2026-11-18).
  kMenuHome,
  // docs/design/16 "Folder navigation" / "Drag and drop into folders".
  kMenuBack, kMenuForward, kMenuEnclosing, kMenuNewFolder, kMenuPasteFiles,
  // docs/plans/albums.md (#819): File > Collections, Add to Album…, New Album from Folder….
  kMenuCollections, kMenuAddToAlbum, kMenuAlbumFromFolder,
  // The culling set, one appended block. Issue #578: View > Compare with
  // Previous (|) and Pin Compare Reference (P).
  kMenuCompare, kMenuComparePin, kMenuViewMode,
  // #832 S2: File > Clear Out… (the AI pack's, while it is loaded).
  kMenuClearOut,
  // #813: File > Geotag from GPX Track… (Cmd+Shift+G).
  kMenuGeotag,
};
typedef enum MvMenuCmd MvMenuCmd;

// Runs a menu command (the in-window menus and the system menu bar share one
// dispatcher). [main-thread]
void mv_chrome_menu(MvMenuCmd cmd);

// Settings screen (docs/design/16 Settings). View flags use the bit layout of
// view_settings::flags() (shell/settings.h): 1 filmstrip for a folder,
// 2 filmstrip for an image, 4 wrap, 8 sticky zoom, bits 4-5 canvas background.
// [main-thread]
bool mv_chrome_settings_visible(void);
int32_t mv_chrome_view_flags(void);
void mv_chrome_set_view_flags(int32_t flags);
// The live key table, one "id\tmodes\tname\tkeys\trunnable\trow" line per
// binding this host can run. Returns the length needed; writes at most `size`
// bytes, NUL-terminated.
int32_t mv_chrome_command_table(char* buf, int32_t size);
// Key remapping: begin waiting for the next key press for table row `row`
// (Esc cancels). `mv_chrome_key_capture_row` is -1 when none is pending.
// `mv_chrome_keys_generation` moves whenever the table, flags or capture change.
void mv_chrome_key_capture_begin(int32_t row);
void mv_chrome_key_capture_cancel(void);
int32_t mv_chrome_key_capture_row(void);
void mv_chrome_keys_reset(void);
uint64_t mv_chrome_keys_generation(void);
// PR 56 (docs/design/16 "Keymap packs"): applies a pack (mv_open_addons_keymap's
// JSON) to the live table once: the defaults with the pack's keys written in,
// persisted like any remap. Writes {"changed","displaced","skipped":[...]}.
// [main-thread]
int32_t mv_chrome_apply_keymap(const char* pack_json, char* buf, int32_t size);

// Bumps input_snapshot.one_to_one_seq and wakes the render thread. [any-thread]
void mv_chrome_one_to_one(void);
// Sets input_snapshot.zoom_preset to `factor` (0.5, 1, 2, 4: the View flyout's
// rows), bumps zoom_preset_seq and wakes the render thread. [any-thread]
void mv_chrome_zoom_preset(float factor);

// The running version, from CMake project(VERSION) — the same string Windows
// shows in About. Writes a NUL-terminated string into `buf`. Returns false
// when the host was built without a version or `size` < 1. [any-thread]
bool mv_chrome_app_version(char* buf, int32_t size);

// PR 18 (folded-in PR 4, docs/design/12 2026-09-17): the filmstrip/gallery
// SwiftUI-side follow-up. These all read/mutate state MvLabApp owns
// (folder_model + browse_index, src/shell/main_mac.mm) — never folder_model
// or browse_index directly, so this stays the one boundary between Swift
// chrome and the host, same as docs/design/14-abi.md's C-ABI shape rule scoped down
// to what this lab needs. [main-thread] for all of these: SwiftUI runs on
// the main actor, and so does every keyDown:/NSTimer call on the C++ side
// that also touches this state, so there is no cross-thread synchronization
// here beyond what input_snapshot's publish/wake already does.

// 0 when no folder is open. Matches the count `mv_chrome_item_name`/
// `mv_chrome_select_index` index against.
int32_t mv_chrome_item_count(void);

// -1 when no folder is open (mirrors browse_index::current() being
// meaningless on an empty listing).
int32_t mv_chrome_current_index(void);

// Copies the UTF-8 name of the item at `index` into `out_buf` (NUL-
// terminated, truncated to fit `out_buf_size`). Returns false and leaves
// `out_buf` untouched if `index` is out of `[0, mv_chrome_item_count())`.
bool mv_chrome_item_name(int32_t index, char* out_buf, int32_t out_buf_size);

// The full UTF-8 path of the original at `index` (a folder item or a result
// list's entry), for a file drag out of the gallery / filmstrip. Returns the
// byte length needed, as the tables; 0 when `index` is out of range.
int32_t mv_chrome_item_path(int32_t index, char* buf, int32_t size);

// The thumbnail key of the item at `index`: an opaque UTF-8 string naming the
// file and its bytes (path + size + mtime, and a result list's moment), the
// key the thumb-ready callback below reports. Two folders' IMG_0001.JPG, or a
// file before and after a rewrite, never share one (issue #177). Returns the
// byte length needed, as mv_chrome_item_path; 0 when `index` is out of range.
int32_t mv_chrome_item_thumb_key(int32_t index, char* buf, int32_t size);

// #833 sensitive content (Settings -> Local search -> Sensitive content, off by
// default; the AI pack decides). An item that is blurred now has a thumb key
// of its own and its thumbnail is the blurred copy; mv_chrome_thumb_generation
// moves when the set or a reveal changes, so the cells re-read. State: 0 not
// sensitive, 1 blurred now, 2 sensitive but shown this run. Reveal "Show" (1)
// shows it until the app quits; 0 blurs it again. Mark is a person's choice
// the pack remembers: 0 "This isn't sensitive", 1 "Blur this one", -1 forget;
// false when Local search is not running. The path forms are for a tile that
// is no folder item (a People cover). [main-thread]
bool mv_chrome_sensitive_enabled(void);  // the setting is on (Local search running)
int32_t mv_chrome_item_sensitive(int32_t index);
void mv_chrome_item_reveal(int32_t index, bool reveal);
bool mv_chrome_item_sensitive_mark(int32_t index, int32_t mark);
int32_t mv_chrome_path_sensitive(const char* path_utf8);
void mv_chrome_path_reveal(const char* path_utf8, bool reveal);
// Moves whenever the set, the setting or a Show / Hide again changes: tiles by
// path (Collections, add-on screens) are asked for again, and Collections re-reads
// its covers (a blurred picture is a cover only when chosen or alone). [any-thread]
uint64_t mv_chrome_sensitive_generation(void);

// Issue #226: the whole listing in one call, so a relist costs one bridge call
// rather than three per item. For each of the mv_chrome_item_count() items in
// order: the name (as mv_chrome_item_name), NUL, '1' for a clip or '0' (as
// mv_chrome_item_is_video), NUL, the thumb key (as mv_chrome_item_thumb_key),
// NUL. Returns the byte length of the whole block; copies what fits into
// `buf` (NUL-terminated, as the tables), so a caller whose `size` is greater
// than the return has all of it. [main-thread]
int32_t mv_chrome_listing(char* buf, int32_t size);

// Navigates to `index` the same way clicking a filmstrip/gallery cell does
// (calls MvLabApp's existing -selectIndex:, the same path arrow keys use).
// A no-op if `index` is out of range or no folder is open.
void mv_chrome_select_index(int32_t index);

// Registered once at startup. Called on the main thread when a thumbnail
// requested via mv_chrome_request_thumb becomes ready; `thumb_path_utf8` is
// NULL on failure (folder_model::thumb_ready_fn's contract, forwarded here
// after the host has already hopped back to the main thread — the callback
// this registers is never invoked from a pool thread).
//
// `key_utf8` identifies which item this result is for — the
// mv_chrome_item_thumb_key it was requested under, not the index it was
// requested at nor its name. It is a stable key across a relist the way a raw
// index is not: if the listing reorders (including from the app's own
// copy/move/Trash) between the request and this callback firing, an
// index-keyed cache would attach the result to whatever item now sits at that
// index. And unlike a name it is not repeated by a same-named file in another
// folder, so a late result for the folder just left matches nothing on
// screen (issue #177). Always non-NULL.
typedef void (*mv_chrome_thumb_ready_fn)(const char* key_utf8, const char* thumb_path_utf8);
void mv_chrome_set_thumb_ready_callback(mv_chrome_thumb_ready_fn callback);

// Asynchronously requests (looks up, or decodes + caches) the JPEG-512
// thumbnail for the item at `index`. The result arrives later through the
// callback registered with mv_chrome_set_thumb_ready_callback — this never
// blocks (CLAUDE.md rule 1: the request itself does real I/O on a
// folder_model job, same contract as folder_model::request_thumb).
// A no-op if `index` is out of range.
void mv_chrome_request_thumb(int32_t index);
// Issue #835: the last cell showing the item at `index` left the screen before
// its thumbnail came. Another computer's tile is called off (it is a fetch over
// the network); its callback then fires with NULL. Asking again later makes a
// new request. [main-thread]
void mv_chrome_thumb_gone(int32_t index);

// Issue #429, the page sidebar. The host tells the sidebar what to show
// through MVChromeHost (setPageSidebar(count:current:serial:), and
// pageThumbReady(serial:page:path:) as each thumbnail lands); these are its
// two calls back. request_page_thumbs: the pages the strip shows,
// `first` .. `first + count - 1` (a background job renders the ones not
// cached; a later call replaces the window). select_page: show that page,
// as Ctrl+PageDown would. [main-thread]
void mv_chrome_request_page_thumbs(int32_t first, int32_t count);
void mv_chrome_select_page(int32_t page);

// G toggles this from keyDown: (main_mac.mm); Swift polls it (a plain bool,
// not worth a push channel the way thumbnails are) to decide whether to show
// the gallery view it already hosts.
bool mv_chrome_gallery_visible(void);

// Called by the gallery view when a cell is clicked: selects `index` (same
// as mv_chrome_select_index) and closes the gallery in one call, so a click
// cannot land between the two and briefly show the old selection with the
// gallery already gone.
void mv_chrome_select_index_and_close_gallery(int32_t index);

// Bumped every time the host replaces its folder listing (a relist after a
// watch event, or opening another folder). Swift compares it against the last
// value it saw to know when a cached name/thumbnail-by-index mapping is
// stale even if the item count is unchanged (a rename, or one file added and
// another removed). [main-thread]
uint64_t mv_chrome_listing_generation(void);

// #291 (docs/design/16 "File search"): the files of the listing whose tags
// (camera, lens, made-with, software, title, caption, keywords, creator) hold
// every word of `query_utf8`, folded as names are. JSON:
//   {"done":n,"total":m,"reading":bool,"hits":[[index,"why"],...]}
// `index` as mv_chrome_item_name; `why` the tag that matched ("Canon EOS R5").
// Only files the folder's background tag pass has read; `reading` while it
// runs ("Still reading tags — done of total"). A lookup in memory, never a
// file read. Returns the byte length needed, as the tables. [main-thread]
int32_t mv_chrome_tag_search(const char* query_utf8, char* buf, int32_t size);
// Bumped when the tag pass learns more about the folder on screen: an open
// search re-runs its tag half. [main-thread]
uint64_t mv_chrome_tag_generation(void);

// #612 (docs/design/04 "Thumbnail cache upkeep"), Settings -> Storage: what
// MediaViewer keeps on disk, with sizes, as JSON
//   {"rows":[{"id":"thumbnails","path":"...","bytes":n,"files":n},...],"total":n}
// (ids in io/storage.h; the Mac adds crash_reports). Walks folders: call it
// from a background task, never the main thread. Returns the byte length
// needed, as the tables; a buffer too small is filled cut short. [any-thread]
int32_t mv_chrome_storage_report(char* buf, int32_t size);
// Clear: deletes every cached thumbnail and its row (the search cache and
// metadata snapshots are untouched). A background task. [any-thread]
bool mv_chrome_thumb_cache_clear(void);
// The thumbnail cache's cap in bytes, 0 = none (the default). Setting one
// saves it and sweeps now. [main-thread]
uint64_t mv_chrome_thumb_cache_cap(void);
void mv_chrome_set_thumb_cache_cap(uint64_t bytes);

// Bumped when the host rewrites a listed file in place (a lossless rotate, a
// metadata write) and updates its size / mtime without a relist, so Swift
// re-reads mv_chrome_item_thumb_key and the cell asks for the new thumbnail.
// [main-thread]
uint64_t mv_chrome_thumb_generation(void);

// Marks (docs/design/16 "Marks, copy, move"): bumped whenever the mark set changes,
// so Swift can rebuild its marked-item cache only when it must.
// `mv_chrome_is_marked` is false for an out-of-range index. [main-thread]
uint64_t mv_chrome_marks_generation(void);
int32_t mv_chrome_marked_count(void);
bool mv_chrome_is_marked(int32_t index);
// Issue #413: the gallery's shift-click range. `indices` in the order the grid
// shows them; count 0 clears it. While it holds files, copy, F7/F8, Delete, copy
// path and Share act on it. The host clears it on any other selection, a
// relist, another folder, or the grid closing (the generation moves).
void mv_chrome_gallery_set_range(const int32_t* indices, int32_t count);
// Issue #444 (docs/design/16 "Share"): run the one share command. `target` is
// shell::share_target (0 the menu, 1 Driftwire, 2 the system picker), `from`
// shell::share_from (0 key, 1 bar, 2 gallery icon, 3 right-click), `clicked`
// the right-clicked item or -1. The host answers through
// MVChromeHost.presentShare. [main-thread]
void mv_chrome_share(int32_t target, int32_t from, int32_t clicked);
// A tile's right-click file commands (TileMenu.swift): kMenuRename, kMenuMoveTo, kMenuCopyTo or
// kMenuTrash on the right-clicked item `clicked`: the selection (range, else marks) when it is
// part of it, else that item alone, as Share's right-click. _allowed says whether it may run now
// and, when not, why in `tip` (empty when there is nothing to say), as mv_chrome_command_table's
// rule. Rename makes the clicked item the current one first. [main-thread]
bool mv_chrome_tile_command_allowed(MvMenuCmd cmd, int32_t clicked, char* tip, int32_t size);
void mv_chrome_tile_command(MvMenuCmd cmd, int32_t clicked);
uint64_t mv_chrome_gallery_range_generation(void);
int32_t mv_chrome_gallery_range_count(void);

// Is the item at `index` a clip (a video, by extension: the same test the host
// uses to route it to the player)? Drives the gallery's play badge. False for
// an out-of-range index. [main-thread]
bool mv_chrome_item_is_video(int32_t index);

// The gallery reports how many cells it currently lays out per row, so the
// host can move the selection by row for Up/Down/W/S (docs/design/16 `G` row).
// Values < 1 are clamped to 1. [main-thread]
void mv_chrome_set_gallery_columns(int32_t columns);

// #814 (docs/design/16 "Gallery"): the gallery's date groups. [main-thread] for all.
//
// The Group setting, io::date_group's value: 0 None, 1 Days, 2 Months, 3 Years
// (NSUserDefaults mv.galleryGroup; out-of-range values are None). Setting 1-3 in a
// folder not sorted by date taken sorts it so, newest first.
int32_t mv_chrome_gallery_group(void);
void mv_chrome_set_gallery_group(int32_t group);
// The listing is in date order: a folder sorted by date taken (either way), or a
// list opened with "dated" (All photos). Headers are drawn only then.
bool mv_chrome_gallery_dated(void);
// Whether the Group control shows: any folder, or a dated list (not search results).
bool mv_chrome_gallery_groupable(void);
// Moves whenever the values below may have changed: a new listing or re-sort, the
// setting, the sort, a list's days. Read the days, the flags above and the memories
// again when it does.
uint64_t mv_chrome_item_days_generation(void);
// Each listing item's capture day (yyyymmdd; 0 none or not known), index-aligned
// with mv_chrome_listing. Fills up to `capacity` and returns the listing's count
// (call with NULL, 0 for the size). A folder's days come from its tag pass and are
// filled only while it is dated. Memory only: no file is read.
int32_t mv_chrome_item_days(int32_t* out, int32_t capacity);
// A dated list's Memories row: UTF-8 JSON
// [{"title":"A year ago","detail":"Sat 14 Dec 2024 · 7","first":i,"count":n,"cover":i}],
// `first` and `cover` listing indices; "" (0) for none. Length needed, as the tables.
int32_t mv_chrome_list_memories_json(char* out, int32_t cap);
// The AI chrome's openList: (addons_mac.mm), right after mv_chrome_open_list: makes
// the list just opened dated. `days` (may be NULL) is aligned with `paths_utf8`
// (yyyymmdd, 0 none); `group` 1-3 sets the Group setting when it is None (0 leaves
// it); `memories_json` (NULL or "" none) is the array above with `first` and
// `cover` positions in `paths_utf8`. False when no list is open.
bool mv_chrome_set_list_days(const char* const* paths_utf8, const int32_t* days, int32_t count, bool dated,
                             int32_t group, const char* memories_json);

// PR 20 updates (docs/design/13). Phase: 0 idle, 1 checking, 2 downloading, 3 a
// verified update is staged and waiting for the user; always 0 in the bare
// lab. The version is the one being downloaded or staged (false if none yet).
// Restart installs a staged update and relaunches onto the same folder and
// file. [main-thread]
int32_t mv_chrome_update_phase(void);
bool mv_chrome_update_version(char* out, int32_t cap);
// #620: the staged update's "What's new" (phase 3 only): up to three lines of
// plain text, at most 400 bytes, from the signed appcast. False if none.
bool mv_chrome_update_notes(char* out, int32_t cap);
void mv_chrome_restart_to_update(void);
// #532: other running copies of this app, and asking them to quit once idle
// (each finishes a Driftwire transfer first). Restart waits until none is
// left. [main-thread]
int32_t mv_chrome_update_others_running(void);
void mv_chrome_update_ask_others_to_quit(void);
// An add-on update installed beside a running copy and waits on a restart.
// With an app update staged this is mv_chrome_restart_to_update (Sparkle
// installs it, and the new add-on loads on the way back up); else MediaViewer
// quits and opens again onto the same folder and file. [main-thread]
void mv_chrome_restart_for_addons(void);

// Multi-folder browsing (docs/design/10 PR 26). The open folder's child folders are
// shown as tiles above its images; the breadcrumb runs from the highest folder
// reached to the one on screen. All [main-thread]. Folder tiles are keyed by
// their full path, which survives a relist.
int32_t mv_chrome_subfolder_count(void);
// Copies the folder's full UTF-8 path; false if `index` is out of range.
bool mv_chrome_subfolder_path(int32_t index, char* out_buf, int32_t out_buf_size);
// Copies the folder's name as the tile shows it (another computer's folder is
// a `remote:` key, not a path); false if `index` is out of range.
bool mv_chrome_subfolder_name(int32_t index, char* out_buf, int32_t out_buf_size);
// Navigates into the child folder (a fresh listing; the trail keeps its root).
void mv_chrome_open_subfolder(int32_t index);
// The open folder's other files (docs/design/10 "Other files"): neither media
// nor folders, natural order, none for a result list. [main-thread]. They move
// with the listing generation, as the folder tiles do.
int32_t mv_chrome_file_count(void);
bool mv_chrome_file_path(int32_t index, char* out_buf, int32_t out_buf_size);
bool mv_chrome_file_name(int32_t index, char* out_buf, int32_t out_buf_size);
// Size in bytes and last write (seconds since 1970); false if out of range.
bool mv_chrome_file_info(int32_t index, int64_t* out_size, int64_t* out_mtime_unix);
// Asks for the tile's item count, folder count and cover thumbnail. Result via
// the callback below, always on the main thread. Never blocks.
void mv_chrome_request_folder_summary(int32_t index);
// `ok` is false on failure or when the host moved to another folder first;
// `cover_thumb_path_utf8` is NULL when the folder has no media to cover it.
// `flags` bit 0: the cover is a descendant (photos were found further down, this
// folder's own listing has none). Bit 1: the bounded look stopped early and
// found no photo, so the tile must not say the branch is only folders. Bit 2:
// the folder holds files that are not media, so it is not "Empty".
typedef void (*mv_chrome_folder_summary_fn)(const char* folder_path_utf8, bool ok,
                                            int32_t media_count, int32_t subfolder_count,
                                            int32_t flags, const char* cover_thumb_path_utf8);
void mv_chrome_set_folder_summary_callback(mv_chrome_folder_summary_fn callback);
// The tile's small photos (one big, two small; io/dir.h kFolderCovers), after
// the summary above delivered the big one: `slot` 1 or 2, main thread, never
// for a folder whose summary failed. A folder with one photo gets none.
typedef void (*mv_chrome_folder_cover_fn)(const char* folder_path_utf8, int32_t slot,
                                          const char* cover_thumb_path_utf8);
void mv_chrome_set_folder_cover_callback(mv_chrome_folder_cover_fn callback);
// Breadcrumb: root … current. `mv_chrome_crumb_path` copies the full path
// (the last component is the label); false if out of range.
int32_t mv_chrome_crumb_count(void);
bool mv_chrome_crumb_path(int32_t index, char* out_buf, int32_t out_buf_size);
void mv_chrome_open_crumb(int32_t index);
// What crumb `index` says: a folder's leaf, a remote folder's own name (its key names nothing).
bool mv_chrome_crumb_name(int32_t index, char* out_buf, int32_t out_buf_size);
bool mv_chrome_can_go_up(void);
void mv_chrome_navigate_up(void);
// docs/design/16 "Folder navigation": Back / Forward (shell/browse_history.h).
// The generation moves on each Back or Forward, so the gallery knows to put
// the scroll back where that folder had it.
bool mv_chrome_can_go_back(void);
bool mv_chrome_can_go_forward(void);
void mv_chrome_go_back(void);
void mv_chrome_go_forward(void);
uint64_t mv_chrome_history_generation(void);
// "Drag and drop into folders" (shell/file_drop.h): what dropping `paths` on
// the folder `target` does -- verb (0 none, 1 copy, 2 move) | refusal << 8 --
// with flags 1 dragged from this window, 2 Option held, 4 Command held. No
// I/O: asked on every drag-over. An outside drag passes no paths (they are read
// on drop). mv_chrome_drop_files does it (a job, its row in the Jobs pane) and
// says whether it started; the drop generation moves when one lands.
int32_t mv_chrome_drop_verdict(const char* const* paths, int32_t count, const char* target, int32_t flags);
bool mv_chrome_drop_files(const char* const* paths, int32_t count, const char* target, int32_t flags);
uint64_t mv_chrome_drop_generation(void);
int32_t mv_chrome_drop_refusal_text(int32_t refusal, char* buf, int32_t size);
// docs/plans/desktop-client.md §6: why this computer may not change files at a remote key
// ("Home lets this computer view only…"); "" when it may, or for a local path. No I/O.
int32_t mv_chrome_write_problem(const char* key, char* buf, int32_t size);
// The gallery's keyboard position while on a folder tile; -1 when on images.
int32_t mv_chrome_folder_cursor(void);
// A click on a folder tile: the gallery's keyboard moves onto it (-1: the images).
void mv_chrome_set_folder_cursor(int32_t index);
// The in-progress folder-name query (`/`, folder row active). False when idle;
// an empty string means the query is open and nothing has been typed yet.
bool mv_chrome_folder_query(char* out_buf, int32_t out_buf_size);
// File search (docs/design/16 "File search", 2026-09-28): find by name over the
// gallery, base app, no index. Shows the gallery if it is hidden and gives the
// field above the grid the keyboard. The path bar's search icon runs it when
// Local search is not installed; ⌘F falls back to it the same way. [main-thread]
void mv_chrome_file_search(void);
// The field gives the keyboard back to the grid (Esc, Down, Return).
void mv_chrome_gallery_blur(void);
// What file search's name filter shows, in grid order: item indices and
// child-folder indices of the listing `listing_generation` (mv_chrome_listing_generation).
// While `active` and the gallery is up, its keys move among these only and a
// selection the filter hides moves to the first tile shown; the viewer still
// walks the whole folder. A stale generation is ignored until the next push.
void mv_chrome_set_gallery_filter(uint64_t listing_generation, bool active,
                                  const int32_t* items, int32_t item_count,
                                  const int32_t* folders, int32_t folder_count);

// Video transport (PR 19, docs/design/16 "Video"). The render thread owns the clip;
// these read the status it publishes and post commands back as latched counters.
// [main-thread]
//
// Fills the out-params and returns true while a clip is on screen; false (out
// params untouched) otherwise. `rate_x100` is the playback rate times 100.
bool mv_chrome_video_status(int64_t* position_ms, int64_t* duration_ms, bool* playing,
                            int32_t* rate_x100, bool* muted, float* volume);
void mv_chrome_video_toggle(void);
// Relative skip, exact.
void mv_chrome_video_skip(int64_t delta_ms);
// Absolute seek. exact=false is the scrubber drag (nearest keyframe, instant);
// exact=true is the release (decode forward to the frame).
void mv_chrome_video_seek(int64_t position_ms, bool exact);
// One rung down (-1) / up (+1) the 0.25 / 0.5 / 1 / 1.5 / 2 / 4 ladder.
void mv_chrome_video_speed_step(int32_t direction);
void mv_chrome_video_toggle_mute(void);
// Absolute volume 0..1, from the transport strip's "More" panel slider.
void mv_chrome_video_set_volume(float volume);
// Frame step, paused only: -1 back, +1 forward (docs/design/16 "More" panel buttons).
void mv_chrome_video_step(int32_t frames);

// ---- PR 9: metadata pane, folder tree, sort (docs/design/06, docs/design/16) ---------------
//
// The pane reads a record the host already holds (meta_store). Nothing here
// reads the file on the main thread, and toggling the pane, the info overlay or
// the AF quads never reads it again. [main-thread] unless noted.

// Moves when the record the pane shows changes: the selection moved, or its
// read finished. Swift re-reads the tables below only when it moves.
uint64_t mv_chrome_meta_generation(void);
bool mv_chrome_meta_pane_visible(void);
// True while the current item's record has been asked for and not yet arrived.
bool mv_chrome_meta_loading(void);
// Text tables, one record per line, fields tab-separated (tabs and newlines in
// values are flattened to spaces). Each returns the length needed and writes at
// most `size` bytes, NUL-terminated, like mv_chrome_command_table.
//   summary:    "label\tvalue"                      every row for the kind, value may be empty
//   properties: "space\tgroup\tlabel\tvalue\traw_tag\traw\taccess"
//               space = exif|iptc|xmp|container|computed|c2pa|png_text|icc|xmp_raw
//               (#290 added the last four, always read-only); raw = the value in the
//               form an edit takes; access (PR 29, meta::row_access) = e editable
//               (set, remove), s set only (into the XMP sidecar), r read-only
//   streams:    "S\tindex\tkind\tcodec" starts a stream, "F\tlabel\tvalue" adds a field to
//               it, "C\tstart_ms\ttitle" is a chapter; empty for a still
int32_t mv_chrome_meta_summary(char* buf, int32_t size);
int32_t mv_chrome_meta_properties(char* buf, int32_t size);
int32_t mv_chrome_meta_streams(char* buf, int32_t size);
// The name of the file the record describes, extension and all, for the
// summary's header (shell::pane_file_name): the listing's own name, a server's
// name for a remote item; "" with no record and for an unsaved clipboard image.
// Shown on screen only, never logged.
int32_t mv_chrome_meta_file_name(char* buf, int32_t size);

// #290 (docs/design/06 "Made with and AI provenance", docs/design/14): the record's
// position and provenance as numbers, for the map (#344) and the AI badge (#345).
// POD; `struct_size` is set by the caller and only the fields it covers are
// written, so an older caller keeps working when fields are appended.
enum {
  MV_META_FACT_WHERE = 1u << 0,         // lat / lon are set
  MV_META_FACT_ALTITUDE = 1u << 1,      // altitude_m is set
  MV_META_FACT_AI_GENERATED = 1u << 2,  // positive evidence only; clear = not stated
  // #352 (meta::location_rights_of): what the Summary's Location row may do.
  MV_META_FACT_LOCATION_SET = 1u << 3,          // Edit can save a position
  MV_META_FACT_LOCATION_CLEAR = 1u << 4,        // a blank save can remove it
  MV_META_FACT_LOCATION_IN_ORIGINAL = 1u << 5,  // the original's own fix: never removed
};
typedef struct mv_chrome_meta_facts {
  uint32_t struct_size;  // sizeof(mv_chrome_meta_facts), in
  uint32_t flags;        // MV_META_FACT_*
  double lat, lon;       // WGS 84 degrees, north / east positive
  double altitude_m;     // above sea level, negative below
} mv_chrome_meta_facts;
// False, with the covered fields zeroed, when there is no record.
bool mv_chrome_meta_facts_get(mv_chrome_meta_facts* out);
// summary.made_with ("ChatGPT", "Adobe Firefly", a C2PA claim generator); "" when none.
int32_t mv_chrome_meta_made_with(char* buf, int32_t size);

// ---- PR 12: rating, comment, revert (docs/design/06 "Writing", docs/design/16 Rate) ---------
//
// The pane's star row, its comment field and its Revert button. The keys 0-5
// go through the command table like every other key; these are the pointer
// and the text field. A change is queued in the host's write queue and lands on
// the I/O pool (a JPEG in place, everything else in an XMP sidecar); none of it
// touches a file on the main thread. [main-thread]
//
// The rating as the pane should draw it: a change still waiting to be written
// counts, so a star clicked or a key pressed shows at once. -1 rejected, 0..5.
int32_t mv_chrome_meta_rating(void);
// The comment as UTF-8, newlines kept (the summary table flattens them). A
// change still waiting counts. Returns the length needed, like the tables.
int32_t mv_chrome_meta_comment(char* buf, int32_t size);
// True when an item is open, so there is something to rate or comment.
bool mv_chrome_meta_can_edit(void);
// True when a write to the current item has landed this session, so "revert
// metadata" has a snapshot to go back to.
bool mv_chrome_meta_can_revert(void);
void mv_chrome_meta_set_rating(int32_t stars);          // 0 clears
void mv_chrome_meta_set_comment(const char* utf8);      // "" clears
void mv_chrome_meta_revert(void);
// `I` (metadata_pane) shows the pane with the keyboard in it; Ctrl+I
// (edit_comment) shows it and asks for the All tags search. The sequence moves
// on each ask, so Swift focuses once per ask; `focus_tags` says which (issue #185).
uint64_t mv_chrome_meta_focus_seq(void);
bool mv_chrome_meta_focus_tags(void);
// Hands the keyboard back to the canvas (Esc, or Return in an edit field).
void mv_chrome_meta_blur(void);

// PR 29 (owner, 2026-09-26): every tag editable. Queued like the PR 12
// writes, so a JPEG is rewritten in place (checked) and anything else gets its
// XMP sidecar; Revert above puts every tag back. [main-thread]
// Sets `key` (a raw_tag from the table) to `value` in its raw form; NULL
// removes it. A key the file cannot take beeps and says why.
void mv_chrome_meta_set_tag(const char* key, const char* value);
// "YYYY-MM-DD HH:MM:SS" into every capture-time tag the file carries; NULL
// removes them all.
void mv_chrome_meta_set_date(const char* value);

// #604 "What this file reveals" (meta/privacy.h). The findings for the record
// on screen, once the pane's second pass is in (empty until then), one per line:
//   kind \t title \t value \t source \t flags
// kind is meta::privacy_kind's number; flags holds 'r' (Remove can take it out
// of this file) and/or 'c' (a copy leaves it out). [main-thread]
int32_t mv_chrome_meta_privacy(char* buf, int32_t size);
// Remove one kind from this file through the tag writer (as set_tag does), or
// every removable kind with -1. A kind only a copy can drop beeps and says so.
void mv_chrome_meta_privacy_remove(int32_t kind);
// Save a copy without every finding a copy can drop: a new file beside the
// original, " (shareable)" before the extension. The result is a notice.
void mv_chrome_meta_privacy_copy(void);
bool mv_chrome_meta_privacy_copy_busy(void);

// #352 (owner, 2026-10-12): the Summary's Location editor. parse_location reads
// what was typed exactly as the write will (meta::parse_location: decimal, N/S/E/W,
// degrees-minutes-seconds); pure and cheap, for the field's live preview. False
// only for a null pointer or a short struct_size. [any-thread]
enum {
  MV_LOCATION_INPUT_POINT = 0,    // lat / lon set; text = "38.79790° N, 9.39070° W"
  MV_LOCATION_INPUT_BLANK = 1,    // whitespace only: remove the location; text empty
  MV_LOCATION_INPUT_INVALID = 2,  // text = why, one line
};
typedef struct mv_chrome_location_input {
  uint32_t struct_size;  // sizeof(mv_chrome_location_input), in
  uint32_t kind;         // MV_LOCATION_INPUT_*
  double lat, lon;
  char text[128];        // UTF-8, NUL-terminated
} mv_chrome_location_input;
bool mv_chrome_meta_parse_location(const char* utf8, mv_chrome_location_input* out);
// The editor's starting text for the record's position ("38.7979, -9.3907"); ""
// when it has none. Returns the length needed, like the tables.
int32_t mv_chrome_meta_location_text(char* buf, int32_t size);
// Queues the position as typed (read again by the core); blank removes every
// GPS row -- the pane confirms that first. Refused with a beep and a notice
// when the text does not read or the row cannot remove (MV_META_FACT_LOCATION_*).
void mv_chrome_meta_set_location(const char* utf8);

// #813 (docs/design/06 "Geotagging from a GPX track"): the geotag sheet
// (GeotagSheet.swift) over the core's session (src/abi/geotag_session.h).
// run: op 0 preview, 1 offset from a photo, 2 write, 3 undo, on a JSON request;
// keeps the JSON answer for the calling thread and returns its size in bytes
// (no NUL), which answer copies into `buf` (size must exceed it; returns the
// bytes copied, or -1). Each run reads or writes files: never on the main
// thread. After a write or an undo the host refreshes what it shows of the
// files it changed (on the main thread, by itself). cancel and progress: any
// thread. can_undo: the last write can be taken back.
int32_t mv_chrome_geotag_run(int32_t op, const char* request_utf8);
int32_t mv_chrome_geotag_answer(char* buf, int32_t size);
void mv_chrome_geotag_cancel(void);
void mv_chrome_geotag_progress(int32_t* done, int32_t* total);
bool mv_chrome_geotag_can_undo(void);

// One line for the command bar: what a key or a click just did ("★★★★☆  saved",
// "Could not save the rating"). The generation moves when the text changes; the
// text is empty once it has been up long enough. Returns the length needed.
uint64_t mv_chrome_notice_generation(void);
int32_t mv_chrome_notice_text(char* buf, int32_t size);
// The "Press T" filmstrip hint card's "Got it" (shell/filmstrip_hint.h): the
// hint is learned for good, as T hiding the strip over a document teaches it.
void mv_chrome_hint_learned(void);
// #510: the bottom-right cards changed height (the restart card came or went):
// the hint card is laid out above them again. Implemented in main_mac.mm.
void mv_chrome_corner_changed(void);

// Folder tree. `mv_chrome_list_subdirectories` does a directory read, so call it
// from a background task, never from the main actor. [any-thread] Writes
// "name\tpath" lines; returns the length needed, or -1 if `dir` cannot be read.
bool mv_chrome_tree_visible(void);
// Esc, or Enter on a folder, in the tree: the keyboard back to the canvas (the
// tree stays open). [main-thread]
void mv_chrome_tree_blur(void);
int32_t mv_chrome_list_subdirectories(const char* dir_utf8, char* buf, int32_t size);
// The folder currently open in the viewer ("" when none). [main-thread]
int32_t mv_chrome_current_folder(char* buf, int32_t size);
// Opens `dir_utf8` exactly as Open Folder does. [main-thread]
void mv_chrome_open_folder(const char* dir_utf8);

// docs/design/26: the Photos library as a folder (macOS). Available once the user
// added the library in Settings (Local search -> Add Photos Library) and
// PhotoKit access is granted: the folder tree shows a "Photos Library" row
// then. Opening lists every asset as a result list titled "Photos Library",
// oldest first, newest selected, in the gallery; an item resolves to its file
// (in place, or a preview of an iCloud-only original, whose original is
// fetched after a short stay) as it is shown. [main-thread]
bool mv_chrome_photos_library_available(void);
bool mv_chrome_photos_library_open(void);
void mv_chrome_open_photos_library(void);

// docs/plans/desktop-client.md: another computer's folders, pinned in the folder
// tree. `servers`: one line per paired server, "name\tkey\tstate" (state:
// unknown, online, unreachable, access_ended, wrong_service, too_old), no I/O;
// `generation` bumps when that list or a state changes. A key ("remote:…/") is
// listed with mv_chrome_list_subdirectories and opened with
// mv_chrome_open_folder like a path. `open_key` is the remote folder on
// screen ("" none). `pair` takes a code or its mediaviewer://pair#… link,
// confirms, then pairs on a worker (the Phone access add-on's hook); `connect`
// asks for one; `forget` removes a server here. [main-thread]
int32_t mv_chrome_remote_servers(char* buf, int32_t size);
uint64_t mv_chrome_remote_generation(void);
int32_t mv_chrome_remote_open_key(char* buf, int32_t size);
void mv_chrome_remote_pair(const char* code_utf8);
void mv_chrome_remote_connect(void);
void mv_chrome_remote_forget(const char* server_key_utf8);
// docs/plans/remote-admin.md: administering a paired server from this Mac, behind the
// owner's passphrase. Each BLOCKS (a network round trip; unlock runs Argon2id, about a
// second): call them off the main thread. `server_key` is the server's "remote:…/" key.
// `offered`: whether the server lets this Mac administer it (connects if needed).
// `unlock` and `request` write one JSON line into `buf`: {"ok":true,"answer":{…}} or
// {"ok":false,"error":"<status>","why":"<refusal>","refusal":{…}}; why is
// "no-passphrase", "needs-unlock", "passphrase", "locked-out" (refusal.until) or "".
// The return is the line's length; a longer one than `size` is cut, never asked again,
// so pass 256 KiB. `request_json` is one {"do":…} verb as the host's own card sends it.
// The passphrase is never kept here: the key made from it stays in memory for ten
// minutes (re-unlocking after a drop); `lock` forgets it. [any-thread][blocks]
bool mv_chrome_remote_admin_offered(const char* server_key_utf8);
int32_t mv_chrome_remote_admin_unlock(const char* server_key_utf8, const char* passphrase_utf8, char* buf, int32_t size);
int32_t mv_chrome_remote_admin_request(const char* server_key_utf8, const char* request_json_utf8, char* buf,
                                       int32_t size);
void mv_chrome_remote_admin_lock(const char* server_key_utf8);
// This Mac's own device key for the server, as the server's lists show it (64 hex; "" unknown),
// so the sheet can mark its own row. [any-thread][no-block]
int32_t mv_chrome_remote_admin_own_key(const char* server_key_utf8, char* buf, int32_t size);

// docs/plans/desktop-client.md §6a: a paired server's SMB shares in the Finder. `auto`: whether
// they mount by themselves when the server answers at home (on by default); `mount` mounts now,
// showing the OS's sign-in if it has none saved; `unmount` takes every server share away.
// [main-thread]
bool mv_chrome_lan_share_auto(void);
void mv_chrome_set_lan_share_auto(bool on);
void mv_chrome_lan_share_mount(void);
void mv_chrome_lan_share_unmount(void);

// docs/design/26 "Backup": every original of the Photos library (iCloud Photos and
// the Hidden album included; a Live Photo's video and a RAW+JPEG pair's RAW
// too) copied, verified, into <destination> in the chosen layout (YYYY/YYYY-MM-DD
// by default; issue #414). Originals only
// iCloud has are downloaded for it. A manifest in the destination makes the
// next run copy only what is new or missing. One run at a time; it survives
// Settings closing and is cancelled at quit (nothing half-written is left).
// Settings polls `progress` while it shows. [main-thread]
typedef struct mv_chrome_photos_backup {
  uint32_t state;  // 0 idle, 1 listing, 2 copying, 3 done, 4 cancelled, 5 failed, 6 checking the library
  uint64_t total;
  uint64_t done;     // copied and verified this run
  uint64_t skipped;  // already in the backup
  uint64_t failed;
  uint64_t fetched;  // of `done`, downloaded from iCloud first
  uint64_t bytes;    // copied this run
  int64_t started_unix;
  int64_t finished_unix;
  char current[256];  // the file being copied ("" between files)
  char error[200];    // why state is 5
  uint64_t found;        // already in the library by content: not copied (Check library)
  uint64_t bytes_total;  // state 6: library bytes to hash (bytes: hashed so far)
  uint64_t held;          // backed up, then deleted from the folder: not copied until someone chooses
  uint64_t left_deleted;  // someone chose Leave deleted for these bytes
  uint64_t retrying;      // failed files the end-of-run pass tries once more (0 until it begins)
  uint64_t retried;       // of `retrying`, started so far
  uint64_t trashed;       // copies moved to the trash: their photo was deleted from Photos
  // A server folder another device (the iPhone) backs up into too (issue #818): files it had
  // delivered (recorded, nothing fetched or sent), files it was sending as the run ended (left to
  // it), and its name(s), ", "-joined ("" when not known).
  uint64_t by_other;
  uint64_t elsewhere;
  char others[96];
  uint64_t unstamped;     // copies on the server not dated when the photo was taken yet (issue #817)
} mv_chrome_photos_backup;
// False when a run is going, the library is not available, or the folder is "".
bool mv_chrome_photos_backup_start(const char* destination_utf8);
void mv_chrome_photos_backup_cancel(void);
// The current (or last finished) run of this session; state 0 when none.
void mv_chrome_photos_backup_progress(mv_chrome_photos_backup* out);
// The destination last used (persisted); length needed, "" when none. A folder's path, or
// a paired server's folder key ("remote:…/", docs/design/26 "Backup to a server"): start
// takes either. A server's folder must be inside one of its named folders, and this
// computer must be allowed to change files there (mv_chrome_write_problem says why not).
int32_t mv_chrome_photos_backup_destination(char* buf, int32_t size);
// What a server's folder is shown as ("Home › Photos"); "" for a path. No I/O.
int32_t mv_chrome_photos_backup_destination_name(const char* destination_utf8, char* buf, int32_t size);
// Where the destination's manifest and last-run.txt are: the folder itself, or for a
// server's folder a folder on this Mac.
int32_t mv_chrome_photos_backup_home(const char* destination_utf8, char* buf, int32_t size);
// A folder inside a server's folder ("Folder on a server…": one for each person sharing it,
// docs/plans/mobile.md §10b "A folder each"). [any-thread] One request to the server: call it
// from a background task. Writes the new folder's key; length needed, or -1 when it was not
// made (a name the server refuses, one already there, or no answer).
int32_t mv_chrome_make_folder(const char* parent_key, const char* name_utf8, char* buf, int32_t size);
// The folders new files go into (persisted beside the destination; issue #414):
// 0 YYYY/YYYY-MM-DD (default), 1 YYYY, 2 YYYY/MM/DD, 3 YYYY-MM-DD, 4 flat.
// Used by the next start; files already backed up are never moved.
int32_t mv_chrome_photos_backup_layout(void);
void mv_chrome_set_photos_backup_layout(int32_t layout);
// Automatic backups (owner, 2026-12-01: as the phone's): a run starts by itself when Photos
// changes, and once soon after launch, while the Mac is on mains power. On unless turned off.
bool mv_chrome_photos_backup_automatic(void);
void mv_chrome_set_photos_backup_automatic(bool on);
// The last run that finished, this session or an earlier one (persisted:
// finished_unix, done, skipped, failed, state). False when there was none.
bool mv_chrome_photos_backup_last(mv_chrome_photos_backup* out);
// Check library (docs/plans/check-library.md). A report-only run against the
// folder: false when a run is going, the library is not available, or Import's
// index is not (mv_chrome_photos_library_index). Progress through
// mv_chrome_photos_backup_progress; when it is done, the report as JSON:
// {"index","reachable","originals","in_backup","in_library_count","to_copy",
//  "to_copy_bytes","unconfirmed","library_files","hashed","remembered",
//  "in_library":[{"name","where":[path]}],"gone":[{"rel","moved_to"}],
//  "duplicates":[{"size","paths":[path]}]}; length needed, "" when none.
bool mv_chrome_photos_check_start(const char* destination_utf8);
int32_t mv_chrome_photos_check_json(char* buf, int32_t size);
// Where Back Up Now and Check library look: 0 this folder, 1 every library Import knows.
int32_t mv_chrome_photos_backup_scope(void);
void mv_chrome_set_photos_backup_scope(int32_t scope);
// Import is loaded and has the Check library calls.
bool mv_chrome_photos_library_index(void);
// Deleted on purpose (owner, 2026-11-14): what someone chose for files the
// report's "deleted" list holds, [{"asset","kind","copy_again":bool}], written
// to the destination's manifest off the main thread. False when a run is going
// or the JSON is not that shape. Writes run one at a time, in order;
// mv_chrome_photos_decide_state: 0 all written, 1 writing, 2 the last failed.
// Back Up Now and Check library do not start while one is writing.
bool mv_chrome_photos_decide_deleted(const char* choices_json);
int32_t mv_chrome_photos_decide_state(void);

// Sort (docs/design/16). Packed as sort_order.h pack_sort: key in bits 0-2 (0 name,
// 1 modified, 2 size, 3 type, 4 date taken), descending in bit 3. Changing it
// re-sorts the listing and keeps the current item selected. [main-thread]
int32_t mv_chrome_sort_order(void);
void mv_chrome_set_sort_order(int32_t packed);

// Issue #206: View > Show, the kind filter (io::kind_filter): 0 all, 1 photos,
// 2 videos, 3 RAW, 4 marked; issue #207's cull filters 5 picks, 6 not
// rejected, 7 red, 8 yellow, 9 green, 10 blue, 11 purple. For this run only.
// Setting "marked" with nothing marked is refused (false, a notice). [main-thread]
int32_t mv_chrome_kind_filter(void);
bool mv_chrome_set_kind_filter(int32_t filter);

// Update channel: -1 when the app was built without an updater (hide the
// setting), 0 stable, 1 preview (signed prerelease builds as well). Setting it
// checks for updates on the new channel. [main-thread]
int32_t mv_chrome_update_channel(void);
void mv_chrome_set_update_channel(int32_t channel);

// Automatic update checks (Sparkle, the same switch as the app menu's "Check
// for Updates Automatically"): -1 without an updater, 0 off, 1 on. Turning it
// on checks now. [main-thread]
int32_t mv_chrome_update_auto_check(void);
void mv_chrome_set_update_auto_check(bool on);
// Settings' "Check now": the app menu's "Check for Updates…", one check now
// whether or not automatic checks are on; Sparkle shows what it found.
// [main-thread]
void mv_chrome_check_for_updates(void);

// ---- PR 10: export sheet (docs/design/10 "SwiftUI crop mode and export sheet") -------
//
// The sheet's choice is one integer, packed exactly as the Windows export
// dialog packs it (shell/edit_session.h pack_export): quality in bits 0-6, PNG
// in bit 7, metadata policy (0 all, 1 minus GPS, 2 none) in bits 8-9, and the
// long-edge index (full, 3840, 2560, 2048, 1600, 1080) in bits 10-12.
// [main-thread]
int32_t mv_chrome_export_last_choice(void);
// Runs the export on the pool (beside the original, never over anything) and
// closes the sheet.
void mv_chrome_export_confirm(int32_t packed);
void mv_chrome_export_cancel(void);

// ---- Screens and slots (docs/design/25 §7, §10; PRs 58-59), src/shell/slots_mac.mm ------
//
// What MediaViewer's own add-ons add to existing pages (an info-pane section, a
// search provider, command-bar / path-bar / context-menu / status items, tile
// badges) and the windows, panes and sheets they open, as JSON snapshots of the
// core's registry (src/addon/slots.h documents each shape). None of these waits
// on an add-on: requests post to its worker and return; answers arrive through
// the callback, which runs on the main thread with the OR of what changed
// (1 contributions, 2 info, 4 screens, 8 search, 16 badges, 32 status).
// Strings follow mv_chrome_command_table's rule. [main-thread] unless noted.
typedef struct mv_chrome_slot_theme {
  uint32_t canvas;    // 0xRRGGBBAA, the chrome's theme tokens (docs/design/25 §8)
  uint32_t surface;
  uint32_t title;
  uint32_t body;
  uint32_t disabled;
  uint32_t hairline;
  uint32_t accent;
  uint32_t dark;      // 1 when the chrome is dark
} mv_chrome_slot_theme;
typedef void (*mv_chrome_slots_changed_fn)(uint32_t bits);
void mv_chrome_slots_set_callback(mv_chrome_slots_changed_fn fn);
int32_t mv_chrome_slots_contributions(char* buf, int32_t size);
int32_t mv_chrome_slots_info(char* buf, int32_t size);
int32_t mv_chrome_slots_screens(char* buf, int32_t size);
// 0.38: {"revision","addon","title","paths":[..],"select"} or {"revision":0}: the
// last list an add-on window asked the viewer to show (the Places world map).
int32_t mv_chrome_slots_open_list(char* buf, int32_t size);
int32_t mv_chrome_slots_search_results(uint32_t scope, char* buf, int32_t size);  // 1 files, 2 local
int32_t mv_chrome_slots_badges(char* buf, int32_t size);
int32_t mv_chrome_slots_status(char* buf, int32_t size);
// #452: {"ask","keep":[{"addon","screen","title","label"}],"notices":[{"addon","id","screen",
// "title","body","action","action_label","revision"}]} (change bit 64), and a notice's button.
int32_t mv_chrome_slots_notices(char* buf, int32_t size);
bool mv_chrome_slots_notice_action(const char* addon, const char* notice, const char* action);
// docs/plans/driftwire-menu-and-tunnel.md: a row of the kept menu ("menu" in a
// "keep" entry) was picked: a toggle's new value, a files row's paths (a JSON
// array), NULL for a button.
bool mv_chrome_slots_menu_action(const char* addon, const char* item, const char* value_json);
// #452 (src/shell/main_mac.mm): the viewer comes back from the background, the
// process quits for real (the menu-bar item's Quit), the keep-alive list
// changed, and an add-on window is coming forward (the Dock icon returns). [main-thread]
void mv_chrome_background_show_viewer(void);
void mv_chrome_background_quit(void);
void mv_chrome_background_changed(void);
void mv_chrome_background_window_shown(void);
// A kept entry's Open row when its screen is a settings page: the host's Open
// Phone access settings (docs/plans/self-hosted.md "Tray", "shell": true) or
// an add-on's settings-place screen (docs/plans/vpn-addon.md). The viewer
// comes back, Settings open at `addon`'s page. [main-thread]
void mv_chrome_open_addon_settings(const char* addon);
uint64_t mv_chrome_slots_request_info(const char* path, const char* location_text,
                                      const mv_chrome_slot_theme* theme, float width, float scale);
void mv_chrome_slots_clear_info(void);
uint64_t mv_chrome_slots_search(uint32_t scope, const char* query, const char* folder);
uint64_t mv_chrome_slots_request_badges(const char* folder);
bool mv_chrome_slots_open_screen(const char* addon, const char* screen, const char* path,
                                 const mv_chrome_slot_theme* theme, float width, float height,
                                 float scale);
bool mv_chrome_slots_close_screen(const char* addon, const char* screen);
// A control changed (kind: 1 click, 2 change, 3 submit, 4 select, 5 activate);
// value_json is checked against the tree before the add-on hears of it.
bool mv_chrome_slots_event(const char* addon, const char* screen, const char* node, uint32_t kind,
                           const char* value_json);
// An item was chosen; paths_json is a JSON array of the files it targets.
bool mv_chrome_slots_invoke(const char* addon, const char* item, const char* paths_json);
// A Video Editor button (editor_items): the clip and the edit's kept source
// ranges, `range_count` (in, out) pairs in ns (none when nothing is cut).
bool mv_chrome_slots_editor_item(const char* addon, const char* item, const char* path,
                                 const int64_t* ranges_ns, uint32_t range_count);
// #410: one of a slot add-on's manifest commands (Settings' Open, the share icon).
bool mv_chrome_slots_command(const char* addon, const char* command, const char* paths_json);
// A surface's BGRA pixels (premultiplied). Returns the bytes needed (0: none);
// copies when `cap` is enough. [any-thread]
int64_t mv_chrome_slots_surface(const char* addon, const char* screen, const char* surface,
                                uint8_t* out, int64_t cap, uint32_t* width, uint32_t* height,
                                uint64_t* revision);
// A screen's thumbnail / thumbnail_grid tile: the viewer's JPEG-512 of any
// still, by path, made on a utility queue. The callback (main thread) gets the
// JPEG's path, or NULL when there is none. A tile that leaves the screen
// cancels its request.
typedef void (*mv_chrome_slots_thumb_fn)(const char* path, const char* jpeg_path);
void mv_chrome_slots_set_thumb_callback(mv_chrome_slots_thumb_fn fn);
void mv_chrome_slots_request_thumbnail(const char* path);
void mv_chrome_slots_cancel_thumbnail(const char* path);
// Settings -> Add-ons: the installed first-party add-ons that fill screens or
// slots, [{"id","name","version","description","state","why","loaded"}].
// [worker] (reads the store). Refresh loads one just installed; Remove takes
// every item away at once, no restart. The changed callback (main thread) runs
// after that load or remove has updated the list. Implemented in
// src/shell/addons_mac.mm.
int32_t mv_chrome_slot_addons(char* buf, int32_t size);
void mv_chrome_slot_addons_refresh(void);
typedef void (*mv_chrome_slot_addons_changed_fn)(void);
void mv_chrome_slot_addons_set_changed(mv_chrome_slot_addons_changed_fn fn);
bool mv_chrome_slot_addon_remove(const char* id, bool keep_data);
// #510: a loaded slot add-on's update has installed: it is unloaded (its items
// and windows go) and the newest verified version loads, with no restart.
// [main-thread][no-block]; the changed callback runs once it has loaded.
bool mv_chrome_slot_addon_reload(const char* id);

// Milestone G add-ons (docs/design/18 "Add-ons"), implemented in src/shell/addons_mac.mm.
// Strings follow mv_chrome_command_table's rule: returns the length needed,
// writes at most `size` bytes NUL-terminated. [worker-thread] where noted:
// those hash files and must not run on the main actor.
int32_t mv_addons_state_json(char* buf, int32_t size);                 // [worker]
int32_t mv_addons_check_manifest(const uint8_t* manifest, int32_t manifest_len,
                                 const uint8_t* sig, int32_t sig_len, char* buf, int32_t size);
int32_t mv_addons_sha256(const char* path, char* buf, int32_t size);   // [worker]
int32_t mv_addons_make_staging(char* buf, int32_t size);
bool mv_addons_install(const char* staged_dir);                        // [worker]
bool mv_addons_load(void);                                             // [main-thread]
bool mv_addons_remove(bool keep_data);                                 // [main-thread]
bool mv_addons_loaded(void);
void mv_addons_open_import(void);
int32_t mv_addons_status(char* buf, int32_t size);
bool mv_addons_hint_pending(void);
void mv_addons_hint_done(bool never_again);

// Open add-ons (docs/design/25): add-ons from other makers, one `.mvaddon` file each,
// signed by its publisher; data only (themes). Also addons_mac.mm, over
// src/addon/open_json.h, so the sheet is fed the same JSON as on Windows.
// Every one reads and hashes files: [worker], never the main actor. Call each
// ONCE, with a buffer (OpenAddonBridge.read): the usual ask-for-the-size-first
// call would hash a package twice and run an install twice.
int32_t mv_open_addons_inspect(const char* package, char* buf, int32_t size);   // [worker]
int32_t mv_open_addons_install(const char* package, const char* approved_sha256,
                               char* buf, int32_t size);                        // [worker]
int32_t mv_open_addons_list(char* buf, int32_t size);                           // [worker]
bool mv_open_addons_remove(const char* folder);                                 // [worker]
// "" when the add-on or theme is gone or no longer verifies.
int32_t mv_open_addons_theme(const char* addon_id, const char* theme_id,
                             char* buf, int32_t size);                          // [worker]
// PR 56 (docs/design/25 "Settings page", "Keymap"): an add-on's settings page with
// its values (the dotted id of an open add-on, or a first-party id), one value
// stored ({"ok","message"}), and what was chosen forgotten (Remove without
// "keep its settings"). One keymap pack of an installed open add-on, for
// mv_chrome_apply_keymap. "" when gone. [worker]
int32_t mv_addons_settings_page(const char* id, char* buf, int32_t size);       // [worker]
int32_t mv_addons_setting_set(const char* id, const char* key, const char* value_json,
                              char* buf, int32_t size);                         // [worker]
bool mv_addons_settings_forget(const char* id);                                 // [worker]
int32_t mv_open_addons_keymap(const char* addon_id, const char* pack_id,
                              char* buf, int32_t size);                         // [worker]
// docs/design/25 PR 57: the script add-ons the app runs, for Settings
// (src/addon/script_host.h status_json): [{"id","state":"running|stopped|
// starting","stop","message","last_error","memory_peak","tasks","commands":
// [{"id","name","key","note"}]}]. Reads no file. [any-thread]
int32_t mv_open_addons_scripts(char* buf, int32_t size);
// Settings "Start again" for a stopped script add-on; also what an install or
// a remove calls, so the running set follows the store. Returns at once; the
// work runs on the scripts' own queue. [any-thread]
void mv_open_addons_restart(const char* addon_id);
void mv_open_addons_reload(void);
// Issue #408: the theme the native empty window and the canvas clear use.
// One palette of tokens, each 0xRRGGBBAA (sRGB). `canvas` is the clear on
// every screen (welcome, still, video); the welcome card draws with the rest.
typedef struct mv_home_palette {
  uint32_t canvas, surface, title, body, hairline, accent;
} mv_home_palette;
// active = a theme is on: `dark` / `light` (either may be NULL, not both) are
// its palettes, and the host picks one by the window's appearance. active =
// false (Default, or increased contrast): the host resolves AppKit's own
// colours. `effect` is a built-in's ground ("none", "rain", ... as
// BuiltinThemes.swift names them; NULL = none) with its ink 0xRRGGBB and an
// intensity, a speed and a size in 0.01 .. 1. [main-thread]
void mv_chrome_set_home_theme(bool active, const mv_home_palette* dark, const mv_home_palette* light,
                              const char* effect, uint32_t effect_rgb, float intensity, float speed,
                              float size);
// The pointer moved or a key went down over the chrome (the bar, a pane): the
// empty window's ground effect restarts its clock as the panes' does. The
// chrome calls it a few times a second at most. [main-thread]
void mv_chrome_ground_input(void);

// Milestone H (docs/design/17): the same management by add-on id, for the AI pack
// ("ai" = Core, "ai-faces" = People, "ai-audio" = Sound, "ai-docs" = Documents) beside Import.
// Also addons_mac.mm. The mv_addons_* functions above stay Import's, unchanged.
// mv_addons_check_manifest now also reports "id", "part_of" and "installed_size";
// mv_addons_install and mv_addons_make_staging / mv_addons_sha256 serve every add-on.
// False for "ai-cuda" (Windows only) and, on an Intel Mac, for the whole AI
// family: ONNX Runtime ships no x86_64 macOS build, so Local search is hidden.
bool mv_addon2_supported(const char* id);
// {"id","supported","installed","version","size","state":"ok|needs_update|invalid","why"}
int32_t mv_addon2_state_json(const char* id, char* buf, int32_t size);   // [worker]
bool mv_addon2_loaded(const char* id);                                     // [main-thread]
bool mv_addon2_loading(const char* id);                                    // [main-thread]
// "" or why the last load failed (a status name, "bundle", "chrome"). "import" too.
int32_t mv_addon2_load_error(const char* id, char* buf, int32_t size);     // [main-thread]
// The same in words a person can act on, for Settings' status line; never a
// path (rule 6). "ai" or "import". [main-thread]
int32_t mv_addon2_load_reason(const char* id, char* buf, int32_t size);
// 2026-10-07 (docs/design/18 "One host process"): true in a window whose
// process does not host the add-ons. It searches through the AI pack's
// read-only reader, loaded on demand; it installs, updates and removes nothing.
bool mv_addon2_elsewhere(void);                                            // [main-thread]
// Settings showed Local search (issue #292): start the pack that waited,
// unloaded, since launch -- or in such a window its reader, if it is due.
// False when nothing is on its way. [main-thread]
bool mv_addon2_ai_wake(void);
// Settings → Local search: attach without opening the towers (issue #292,
// 2026-11-14). A later window loads its reader. False when nothing is on
// its way. [main-thread]
bool mv_addon2_ai_manage(void);
// The in-flight load is that Settings attach (pill: Opening, not Starting).
bool mv_addon2_ai_opening(void);
// Installed and verified at launch, not loaded, nothing on its way (issue
// #292): the first search starts it, so the search icon offers it. [main-thread]
bool mv_addon2_ai_on_demand(void);
// Issue #299, the launch notice. True once the launch check of the AI pack's
// resume.json has run (it waits for the pack's verify; the pack itself is not
// loaded). [main-thread]
bool mv_addon2_ai_resume_known(void);
// "Resume indexing Photos?" while an index left unfinished last session waits
// to be resumed and the notice was not answered this session; "" otherwise.
// [main-thread]
int32_t mv_addon2_ai_resume_question(char* buf, int32_t size);
// The notice's Resume: loads the pack (as the first search does) and resumes
// every held root once it attaches, or at once when it is attached. The
// question goes for the session. False when the pack cannot start. [main-thread]
bool mv_addon2_ai_resume(void);
// The notice's Dismiss: the roots stay paused, and the question goes for this
// session (the next launch asks again). Nothing loads. [main-thread]
void mv_addon2_ai_resume_dismiss(void);
// What ⌘F does while Local search is not attached, in the first window (the
// pack starts, issue #292) or such a window (its reader); the panel opens once
// it attaches. False = file search is the caller's to open. [main-thread]
bool mv_addon2_reader_search(void);
// Such a window: its last reader try found Local search not installed.
bool mv_addon2_reader_absent(void);                                        // [main-thread]
// The window's add-on alert (the command bar): an add-on that did not load or
// start, and why. seq moves on every change; read the JSON only then:
// {"seq","addon":"ai"|"import"|"" (none),"title","body","warn":bool,"open":bool}.
uint64_t mv_addon2_alert_seq(void);                                        // [main-thread]
int32_t mv_addon2_alert_json(char* buf, int32_t size);                     // [main-thread]
void mv_addon2_alert_dismiss(uint64_t seq);                                // [main-thread]
// Import loads at once; "ai" verifies and starts on a worker and attaches
// later (poll mv_addon2_loaded / mv_addon2_loading). [main-thread]
bool mv_addon2_load(const char* id);
// After a piece is installed or removed: the loaded "ai" pack re-reads its
// pieces (mv.ai.1 set_setting "reload"); People is picked up at once.
bool mv_addon2_reload(const char* id);                                     // [main-thread]
// Removing "ai" also removes its pieces; keep_data keeps the search index.
bool mv_addon2_remove(const char* id, bool keep_data);                     // [main-thread]
// docs/design/23: Final Cut Pro search, in the bundle and dormant until turned on
// (src/shell/fcp_mac.mm). States: 0 absent (not in this build, or an Intel
// Mac), 1 off, 2 on, 3 on but waiting for Login Items approval.
int32_t mv_fcp_state(void);                                                 // [worker]
// Registers (on) or unregisters (off) the search agent with launchd and shows
// or hides the extension in Final Cut Pro. Returns the state after.
int32_t mv_fcp_set_enabled(bool on);                                        // [worker]
void mv_fcp_open_login_items(void);                                         // [main-thread]
// A family's installed bytes and ceiling (0 = none); "ai" has 5 GB.
bool mv_addon2_family_usage(const char* family, uint64_t* used, uint64_t* ceiling);  // [worker]
// The loaded chrome's Settings view (an NSView*, owned by the chrome), or NULL.
void* mv_addon2_settings_view(const char* id);                             // [main-thread]
// Runs an add-on command by name ("search_open"), as its key would. Also the
// indexing pill's "index_anyway" (set_setting battery_override: ignore the
// battery pause until the Mac is next on power; false from an older pack).
bool mv_addon2_run_command(const char* name);                              // [main-thread]
// 0.38: an add-on asked for the Local search index and none is attached (slots
// change bit 128): start the pack without its panel, or tell the add-on there is none.
void mv_addon2_index_wanted(void);                                        // [main-thread]
// The command bar's indexing pill: mv.ai.1 status (mediaviewer_ai.h), POD.
// False while the AI pack is not loaded. [main-thread][no-block]
typedef struct mv_chrome_ai_status {
  int32_t state;           // mv_ai_state: 0 idle 1 indexing 2 paused 3 yielding 4 loading 5 error
  int32_t yield_reason;    // mv_ai_yield: 1 viewer 2 battery 3 frames
  int32_t backend;         // mv_ai_backend: 0 CPU 3 Core ML
  int32_t provider_fault;
  uint32_t flags;          // MV_AI_STATUS_*: 1 index full, 2 faces on, 4 faces ready, 8 no models,
                           // 16 audio ready
  uint32_t reserved;
  uint64_t assets_total;
  uint64_t assets_done;
  uint64_t frames_indexed;
  double eta_low_seconds;  // -1 unknown
  double eta_high_seconds;
  // 2026-09-27, audio (the ai-audio piece): clips indexed for sounds / speech.
  uint64_t sound_total;
  uint64_t sound_done;
  uint64_t speech_total;
  uint64_t speech_done;
  // 2026-10-15: a clip's own text (chapters, subtitles) and the text the OS
  // reads in pictures (#403, #406); zero from an older pack.
  uint64_t cues_total;
  uint64_t cues_done;
  uint64_t text_total;
  uint64_t text_done;
} mv_chrome_ai_status;
bool mv_addon2_ai_status(mv_chrome_ai_status* out);

// ---- Milestone H: result listings and match markers (docs/design/17) -----------------
//
// The Mac twin of mv_folder_open_list (mediaviewer.h 0.14). A listing that is
// not a directory: search results shown by the same gallery, filmstrip,
// selection and keyboard model as a folder. Items keep the order given (best
// match first; no sort), are not paired or watched; a clip with a moment >= 0
// opens PAUSED on that frame (exact seek). While a list is open
// mv_chrome_current_folder is "" and mv_chrome_list_title is the query;
// opening a directory ends the list. [main-thread] for all of these.
//
// `moments_ms` may be NULL (all -1). `select_index` is the tile to show.
// `gallery` opens the gallery grid (Cmd+Enter) instead of the canvas.
bool mv_chrome_open_list(const char* title_utf8, const char* const* paths_utf8,
                         const int64_t* moments_ms, int32_t count, int32_t select_index,
                         bool gallery);
bool mv_chrome_list_open(void);

// ---- docs/plans/albums.md (#819): the Collections view --------------------------------
//
// albums_call: one {"do":...} verb of mv_albums_call (mediaviewer.h 0.49), its JSON
// answer written into `buf`, or {"error":"<status name>"} when the core refuses it.
// Returns the answer's length; a read longer than `size` is cut (call it again with
// room: reads change nothing); an edit's answer is short and never cut. It reads and
// writes the album file and reads media files: [worker-thread], never the main actor.
// albums_generation moves on every change to the albums. [any-thread][no-block]
int32_t mv_chrome_albums_call(const char* request_json, char* buf, int32_t size);
uint64_t mv_chrome_albums_generation(void);
// What the view was opened for: {"mode":"browse|add|folder","paths":[the selection, for
// add],"folder":"<the folder on screen on this computer, or ''>"}. Length needed, as
// the tables. close takes the view away (Esc on its top level, Done). [main-thread]
int32_t mv_chrome_collections_request(char* buf, int32_t size);
void mv_chrome_collections_close(void);
// The window's notice line says `text` (the view has closed: "Added 3 items to Beach"). [main-thread]
void mv_chrome_collections_notice(const char* text_utf8);
// Opens a collection in the viewer as a list titled `title` (mv_chrome_open_list's
// rules: Back to folder returns, a file that is gone is left out), the view closing:
// how 0 the canvas on `select_index`, 1 the gallery, 2 a slideshow once it has loaded.
// [main-thread]
bool mv_chrome_open_collection(const char* title_utf8, const char* const* paths_utf8, int32_t count,
                               int32_t select_index, int32_t how);
// The list's title; "" when a directory is open. Length needed, as the tables.
int32_t mv_chrome_list_title(char* buf, int32_t size);
// Back to the folder the list replaced (the path row's "Back to folder").
void mv_chrome_close_list(void);
// #832 S2: the open list is the AI chrome's Clear-out review (its keys live).
void mv_chrome_set_clearout_review(bool on);
// The full path of the item on the canvas ("" none). Length needed.
int32_t mv_chrome_current_item_path(char* buf, int32_t size);
// Match markers over the scrub bar for the clip at `clip_path_utf8` (the AI
// chrome's clip_matches for the active search). `current` is the index drawn
// larger, -1 none. count 0 clears. Markers for a clip that is not on screen
// are never reported.
void mv_chrome_set_scrub_markers(const char* clip_path_utf8, const int64_t* ms, int32_t count,
                                 int32_t current);
// Moves whenever the markers or the item on screen change.
uint64_t mv_chrome_scrub_markers_generation(void);
// Up to `cap` marker times (ms) for the clip on screen; returns the full count.
int32_t mv_chrome_scrub_markers(int64_t* out, int32_t cap, int32_t* current);

// ---- PR 11: adjust pane (docs/design/10 "SwiftUI adjust pane", docs/design/07) -------------
//
// The twin of the Windows adjust pane (IslandHost.Adjust.cs). The host owns the
// edit stack; the pane posts slider values and draws what the host reports.
// Nothing here touches pixels: the canvas redraws from the new uniforms on the
// render thread, the histogram is a reduction a worker ran. [main-thread]

// Field for field shell::adjust_view (src/shell/adjust_pane.h); main_mac.mm
// static_asserts the size and offsets.
//   readiness: 0 no still, 1 preparing (sliders disabled), 2 ready, 3 failed
//   values:    edit::adjust_param order: exposure (EV, -5..5), contrast, saturation,
//              temperature, tint, highlights, shadows, whites, blacks, vibrance (-100..100),
//              mono (0..100), mono_filter, mono_tone, vignette, vignette_radius,
//              vignette_softness (-100..100), then levels black (0..100), mid (-100..100)
//              and white (-100..0) for the image, red, green and blue, then selective
//              colour's hue, saturation and luminance (-100..100) for red, orange, yellow,
//              green, aqua, blue, purple and magenta, then definition, brilliance
//              (-100..100), sharpen and noise reduction (0..100)
//   curve_*:   the master, red, green and blue curves' points (0..1), curve_n of each
//   bins:      64 bins each of R, G, B, luma, 0..1000 (edit::pack_histogram)
typedef struct mv_adjust_view {
  int32_t readiness;
  int32_t from_raw;
  float values[56];
  float clip_high;
  float clip_low;
  int32_t histogram_valid;
  int32_t auto_section;  // the section whose Auto is running, -1 none
  int32_t curve_n[4];
  float curve_x[4][8];
  float curve_y[4][8];
  int32_t picking;     // slice 3: 0 none, 1 white-balance picker, 2 red-eye tool, 3 Remove brush
  int32_t spot_count;  // red-eye fixes in the edit
  int32_t brush_strokes;  // slice 7: the Remove brush's strokes
  int32_t brush_full;     // ... and 1 when it holds as many dabs as it can
  char prompt_note[128];  // slice 5b: what the last typed request did, UTF-8
  uint16_t bins[4 * 64];
} mv_adjust_view;

bool mv_chrome_adjust_visible(void);
// Moves whenever the view below changes for a reason other than the pane's own
// slider (readiness, the histogram, undo, reset, a new item). Swift re-reads
// the view only when it moves, so a drag is never fought.
uint64_t mv_chrome_adjust_generation(void);
bool mv_chrome_adjust_view(mv_adjust_view* out);
// `param` is edit::adjust_param (0 exposure .. 15 vignette_softness). Ignored until ready.
void mv_chrome_adjust_set(int32_t param, float value);
void mv_chrome_adjust_reset(void);
// `section` is edit::adjust_section (0 light, 1 colour, 2 black & white, 3 vignette).
// Auto runs on a worker and lands as one undo step; vignette has none. Reset
// puts that section's sliders back to 0, one undo step.
void mv_chrome_adjust_auto(int32_t section);
void mv_chrome_adjust_reset_section(int32_t section);
// Slice 2: curve `channel` (0 image, 1 red, 2 green, 3 blue) is `n` points
// (at most 8; x and y 0..1). A drag of a point is one undo step.
void mv_chrome_adjust_curve(int32_t channel, int32_t n, const float* xs, const float* ys);
// Slice 3: what the next click on the photo does: 0 nothing, 1 the white-balance
// picker (one click), 2 the red-eye tool (each click, until 0); `size` is its
// -100..100 about the default radius. Section 7 (red-eye)'s reset clears the fixes.
void mv_chrome_adjust_pick(int32_t mode, float size);
// Slice 5b: a typed request ("a bit brighter and warmer"): the sliders it names
// move as one undo step, any Auto it asks for runs, and prompt_note says what
// happened. UTF-8.
void mv_chrome_adjust_prompt(const char* text);
// Slice 6: Open closed eyes: a face whose eyes are shut takes the same person's
// open eyes from a frame of the same moment (People in Local search), written
// as a new file beside the photo; prompt_note says what happened.
void mv_chrome_adjust_open_eyes(void);
// Slice 7: the Remove brush (picking 3, mv_chrome_adjust_pick's `size` its
// −100..100 about the default): 0 the last stroke off, 1 every stroke off,
// 2 Remove — Enhance's sheet opens to take out what is brushed.
void mv_chrome_adjust_brush(int32_t action);
// The wand menu's faces (owner 2026-11-04): 0 Open closed eyes, 1 Improve faces
// from your photos. Each looks in the same moment, then the person's other
// photos in People, and writes a new file; the note says what happened.
void mv_chrome_edit_faces(int32_t mode);
void mv_chrome_adjust_close(void);
// Esc in the pane: keyboard focus back to the canvas (the pane stays open).
void mv_chrome_adjust_blur(void);

// ---- PR 13 / 14: trim mode, clip tools, Jobs pane (docs/design/08, docs/design/10) ---------
//
// The twin of the Windows transport overlay, clip tools flyout and Jobs pane
// (IslandHost.Clip.cs). The host owns trim mode (shell/trim_state.h, shared
// with Windows) and the clip job queue (abi/clip_session, the same one the
// Windows ABI drives); Swift polls these and posts back. Nothing here reads a
// file or waits on a job. [main-thread]

// Runs a command-table command by id (commands.h), as its key would. The
// transport's trim buttons and the panes' close buttons use it.
void mv_chrome_run_command(int32_t command_id);

// Trim on the scrub bar. `generation` moves whenever anything below changes.
// Times are nanoseconds on the player's timeline; -1 = unset. `cut_*` is the
// range Path 1 will write (keyframe-snapped).
typedef struct mv_trim_view {
  int32_t armed;
  int32_t index_ready;
  int32_t previewing;
  int32_t keyframe_count;
  int64_t duration_ns;
  int64_t in_ns;
  int64_t out_ns;
  int64_t cut_in_ns;
  int64_t cut_out_ns;
} mv_trim_view;
uint64_t mv_chrome_trim_generation(void);
bool mv_chrome_trim_view(mv_trim_view* out);
// Up to `cap` keyframe times; returns the full count.
int32_t mv_chrome_trim_keyframes(int64_t* out, int32_t cap);
// "In 0:12.345 · Out 0:40.000 · keyframe cut …"; length needed, as the tables.
int32_t mv_chrome_trim_label(char* buf, int32_t size);

// The clip tools sheet (⌘S on a clip). `flags` as trim_state.h kClipFlag*:
// 1 markers set, 2 has audio, 4 has video. The answer is pack_clip_choice
// (op | option << 8), exactly as the Windows flyout packs it.
int32_t mv_chrome_clip_tool_flags(void);
void mv_chrome_clip_tool_confirm(int32_t packed);
void mv_chrome_clip_tool_cancel(void);

// The Jobs pane (⌘J). `generation` moves when a job is queued, starts or
// finishes; progress is polled while one runs.
typedef struct mv_chrome_job {
  uint64_t id;
  int32_t state;         // mv_clip_job_state: 1 queued 2 running 3 done 4 failed 5 cancelled
  int32_t op;            // mv_clip_op
  double fraction;       // 0..1
  int64_t elapsed_ms;
  int64_t eta_ms;        // -1 until measured
  int32_t error;         // mv_status when failed
  int32_t output_count;
} mv_chrome_job;
bool mv_chrome_jobs_visible(void);
uint64_t mv_chrome_jobs_generation(void);
// Newest first; returns the full count.
int32_t mv_chrome_jobs(uint64_t* ids, int32_t cap);
bool mv_chrome_job_info(uint64_t id, mv_chrome_job* out);
// which: 0 title ("Trim (re-encode, VideoToolbox)"), 1 source file name,
// 2 first output path. Length needed, as the tables.
int32_t mv_chrome_job_text(uint64_t id, int32_t which, char* buf, int32_t size);
void mv_chrome_job_cancel(uint64_t id);
void mv_chrome_job_retry(uint64_t id);
// Finder, the output selected.
void mv_chrome_job_reveal(uint64_t id);
void mv_chrome_jobs_clear_finished(void);
void mv_chrome_jobs_close(void);
// Esc in the pane: focus back to the canvas (the pane stays open).
void mv_chrome_jobs_blur(void);

// ---- PR 29: the Edit workspace (docs/design/20) ---------------------------------------
//
// One visible door to the PR 10-14 edits: the strip (title, tabs, Undo / Reset
// / Original / Save copy) and its Crop and Trim panes. The Colour, Info and
// Jobs tabs are the adjust, metadata and Jobs panes above, hung under the
// strip. The host owns the workspace (shell/edit_workspace.h, shared with
// Windows) and the crop draft (shell/edit_session.h). [main-thread]

// `generation` moves whenever anything below changes.
typedef struct mv_edit_view {
  int32_t open;           // the workspace is up
  int32_t tab;            // shell::edit_tab: 0 crop, 1 colour, 2 info, 3 trim, 4 jobs
  int32_t subject;        // 0 nothing to edit, 1 a still, 2 a clip
  int32_t crop_active;    // a crop draft is on the canvas
  int32_t aspect;         // shell::crop_aspect: 0 free, 1 original, 2 1:1, 3 4:3, 4 3:2, 5 16:9, 6 5:4
  int32_t portrait;       // the locked preset is portrait
  float straighten;       // degrees: the draft's angle, else the committed one
  int32_t edit_count;     // ops on the item's stack
  int32_t show_original;  // Y held, or the strip's Original toggle
  int32_t crop_width;     // what Apply would keep, in pixels (0 = not known yet)
  int32_t crop_height;
  int32_t document;       // a PDF or DOCX: nothing to edit; the bar offers "Open in <app>"
  int32_t enhance;        // edit-adjust slice 5: the Enhance add-on is loaded (the strip offers Enhance…)
  // The wand menu's state, bits: 1 the Remove brush is on, 2 something is
  // brushed, 4 the brush is full, 8 Enhance offers Restyle, 16 Open closed eyes
  // is running; docs/plans/edit-refresh.md S2: 32 Extend, 64 more detail,
  // 128 the faces can run (the AI pack), 256 ✦ Auto is the last edit (a click
  // takes it back), 512 ✦ Auto is running (shell/adjust_pane.h kWand*).
  int32_t wand;
  // S2: the header's chip, bits: 1 a Photos-library photo, 2 its original is
  // being fetched from iCloud. And the inspector folded to the rail.
  int32_t chips;
  int32_t collapsed;
  // docs/design/20 "Compare" (shell::compare_kind): 0 nothing to compare (no
  // edits), 1 the edits (before = the photo with none), 2 an Enhance result
  // and the photo it was made from, 3 a result whose photo is not beside it,
  // 4 that photo still being looked for. Compare is enabled on 1 and 2.
  int32_t compare;
} mv_edit_view;
uint64_t mv_chrome_edit_generation(void);
bool mv_chrome_edit_view(mv_edit_view* out);
// The item's file name (display only); length needed, as the tables.
int32_t mv_chrome_edit_name(char* buf, int32_t size);
// A tab the subject offers; others are ignored.
void mv_chrome_edit_select_tab(int32_t tab);
// docs/plans/edit-refresh.md S2: a click on the rail's icon for `tab` (another
// tab selects it; the active one folds the inspector to the rail; a folded
// rail unfolds on that tab).
void mv_chrome_edit_rail(int32_t tab);
// The rail's and the Enhance tab's tools: 0 Remove (the brush), 1 Red-eye,
// 2 Faces, 3 Extend (Enhance's sheet).
void mv_chrome_edit_tool(int32_t tool);
// ✦ Auto (auto_enhance): one undo step; right after, a second call takes it back.
void mv_chrome_edit_auto(void);
// Done / the close button: applies a crop draft, then closes.
void mv_chrome_edit_close(void);
// The Crop pane: a preset (+ orientation), the straighten slider (degrees),
// Cancel (drops the draft). Each starts cropping if it was not.
void mv_chrome_edit_set_aspect(int32_t aspect, int32_t portrait);
void mv_chrome_edit_set_straighten(float degrees);
void mv_chrome_edit_cancel_crop(void);
// The header's and the rail's Compare: the before/after split on the canvas
// (docs/design/20 "Compare"); Y held shows the before alone.
void mv_chrome_edit_show_original(int32_t on);
// The wand menu's Enhance rows: the Edit pane's Enhance tab for the photo
// (one-click: its cards run each tool; never the sheet).
void mv_chrome_edit_enhance_command(const char* command);
// docs/plans/edit-refresh.md S5 (owner call B): an Enhance tool run inside the
// Edit pane. `photo` is "remove", "restyle", "detail" or "extend"; the
// workspace shows the Enhance tab and Enhance's docked panel (place "edit")
// opens under that tool's card; `run` != 0 also starts it (Remove hands the
// brushed dabs over first). Without a docked panel, Enhance's sheet opens on it.
void mv_chrome_edit_enhance_tool(const char* photo, int32_t run);
// The docked panel's result row: Show (`keep` 0: leave Edit and show the new
// file or Photos-library photo) or Keep editing (`keep` 1: show it with Edit
// still open on the Enhance tab). `path` is the panel's result.thumb path.
void mv_chrome_edit_enhance_result(const char* path, int32_t keep);
// Save copy…: applies a crop draft, then opens the export sheet (PR 10).
void mv_chrome_edit_save_copy(void);
// Enhance… from the strip: the Edit pane's Enhance tab for the photo
// (one-click, owner 2026-11-05: no sheet for a photo).
void mv_chrome_edit_enhance(void);
// One-click Enhance (docs/design/29 "One click"): the run node of Enhance's
// cards as the chrome read it: `state` (shell::enhance_run_state: 0 idle,
// 1 running, 2 done, 3 failed, 4 cancelled, 5 downloading), the run's id, and
// the new file (or Photos-library key) when done, else "". Native keeps the
// glow over the photo, the tool bar's band, and opens the result once.
void mv_chrome_edit_enhance_run(int32_t state, uint64_t run, const char* result);

// ---- docs/plans/edit-refresh.md S3: the canvas tools' context bar ------------------
//
// The capsule below the photo while a canvas tool is armed on a still: it takes
// the transport's slot (a still has no transport) and a band the canvas leaves
// for it, so nothing covers the picture. Field for field shell::tool_bar
// (shell/canvas_tool.h; main_mac.mm static_asserts the layout); Windows'
// chrome_tool_bar_args is the same. Re-read when mv_chrome_edit_generation moves.
typedef struct mv_tool_bar_view {
  int32_t visible;
  int32_t tool;             // shell::canvas_tool: 1 Remove brush, 2 red-eye, 3 white-balance picker, 5 Extend
  float size_px;            // the ring's diameter in points (4-400)
  int32_t erase;            // the Erase toggle (Option held is not shown here)
  int32_t strokes;          // the brush's strokes
  int32_t spots;            // red-eye fixes on the photo
  int32_t can_apply;        // Remove (brush) / Find eyes (red-eye) can run
  int32_t busy;             // Find eyes is reading the photo
  int32_t progress_permille;
  int32_t extend_w;         // S6: the extended frame, pixels
  int32_t extend_h;
  int32_t full;             // the brush holds all it can
  int32_t can_redo;
  int32_t eyes;             // red-eye: eyes the AI pack found (People on); 0 none or not known
  int32_t can_undo;         // S4a: a stroke or a Clear to undo (Clear is undoable)
  int32_t extend_growth;    // S6: Extend's readout, the growth in permille (+180 reads "+18 %")
  int32_t extend_warn;      // S6: a side is past the 25 % warning
  int32_t extend_preset;    // S6: the chip the frame is (0 Original ... 3 All round), -1 none
  int32_t extend_aspect;    // Extend's ratio held (shell::crop_aspect: 0 Free, 1 Original, 2 1:1 ... 6 5:4)
  int32_t extend_portrait;  // ... turned portrait (4:5 is 5:4 turned)
  int32_t extend_short;     // the frame falls short of the ratio (the 50 % stop or Enhance's caps)
} mv_tool_bar_view;
bool mv_chrome_tool_bar(mv_tool_bar_view* out);
// The bar's buttons (shell::tool_bar_action): 0 Done (the tool goes down, the
// strokes stay; Extend's Cancel), 1 Undo, 2 Redo, 3 Clear, 4 Remove / apply
// (Extend's Fill), 5 Find eyes; S8, on the chosen faces: 6 Open eyes,
// 7 Improve, 8 Do all; S6: 16 + i Extend's preset chip i; Extend's ratio:
// 32 + i Crop's ratio i (0 Free), 9 Landscape / Portrait.
void mv_chrome_tool_action(int32_t action);
// The size slider, in points (the label fades in beside the ring).
void mv_chrome_tool_set_size(float px);
// The Paint / Erase toggle.
void mv_chrome_tool_set_erase(int32_t on);

// ---- docs/plans/edit-refresh.md S8: the Faces tool's panel (FacesPanelView) -------
//
// While the Faces tool is armed the canvas draws a box per face and the
// Enhance tab lists them (shell/faces_tool.h): a thumbnail, the person's name
// from People and "from 37 photos of Anna", each face's fixes (Open eyes only
// where the eyes look shut), Do all. Re-read the cards when `revision` moves.
typedef struct mv_faces_panel_view {
  int32_t armed;           // the Faces tool is armed on a still
  int32_t status;          // shell::faces_status: 0 idle, 1 looking, 2 ready, 3 no Local search,
                           // 4 People off, 5 failed
  int32_t count;           // faces (at most 16)
  int32_t chosen;          // bit i: face i is chosen
  int32_t running;         // a fix is on the pool
  int32_t running_face;    // the face it runs on, -1 the chosen faces
  int32_t running_action;  // shell::face_action, -1 Do all
  uint32_t revision;       // moves with every change the panel shows
} mv_faces_panel_view;
bool mv_chrome_faces_panel(mv_faces_panel_view* out);
typedef struct mv_face_card_view {
  int64_t person;   // People's cluster, 0 none
  int32_t photos;   // People's other photos of them
  int32_t actions;  // bit per shell::face_action the face offers (0 Open eyes, 1 Improve face)
  int32_t shut;     // the eyes look shut
  int32_t thumb_w;  // the thumbnail, RGBA8 sRGB
  int32_t thumb_h;
  int32_t reserved;
} mv_face_card_view;
// Face `index`'s card; its name ("" unnamed) and "from 37 photos of Anna"
// ("" none) as UTF-8 into `name` / `source` (`*_cap` bytes, NUL-terminated);
// its thumbnail into `rgba` when `rgba_cap` holds thumb_w * thumb_h * 4. False
// out of range. [main-thread]
bool mv_chrome_face_card(int32_t index, mv_face_card_view* out, char* name, int32_t name_cap, char* source,
                         int32_t source_cap, uint8_t* rgba, int32_t rgba_cap);
// The panel's controls, packed as shell::pack_faces_op: op × 100000 +
// (face + 1) × 100 + (action + 1). Ops: 0 run `action` (-1 Do all) on `face`
// (-1 the chosen faces), 1 toggle `face`, 2 choose all, 3 choose none,
// 4 People is being turned on (nothing changes until a read), 5 read the faces
// again, 6 the panel's row under the pointer (`face`, -1 none) lights its box.
void mv_chrome_faces_op(int32_t packed);
// A document's "Open in <app>" (docs/design/20): opens the file on the canvas in
// the app at `app_path_utf8`, or in its default app (never this one) when NULL
// or "". Asynchronous; never blocks the caller. [main-thread]
void mv_chrome_open_in_app(const char* app_path_utf8);

// ---- PR 30: the Video Editor window (docs/design/21) ------------------------------------
//
// Its own window: the viewer's canvas as the preview, and this timeline. The
// cut list is the host's (shell/video_timeline.h, shared with Windows); Swift
// polls it by generation and posts edits back. Times are nanoseconds:
// "timeline" is the edited program, "source" the clip. [main-thread]
typedef struct mv_editor_view {
  int32_t open;
  int32_t ready;          // the clip is probed; the strip may still be empty
  int64_t length_ns;      // the program
  int64_t playhead_ns;    // on the program
  int64_t source_ns;      // the clip
  int32_t playing;
  int32_t piece_count;
  int32_t selected;       // -1 none
  int32_t can_undo;
  int32_t can_redo;
  int32_t edited;         // anything cut: Export has something to write
  int32_t strip_count;
  int32_t peak_count;
  int64_t mark_in_ns;     // the marked range on the program; -1 unset
  int64_t mark_out_ns;
  double frame_rate;      // the clip's; 0 unknown (timecode falls back to hundredths)
  // The look (docs/plans/video-editor-look.md): extra quarter turns, mirror
  // (1 left-right, 2 upside down), crop (0 original, 1 16:9, 2 9:16, 3 1:1,
  // 4 4:3, 5 4:5), and whether Export on keyframes can carry it.
  int32_t look_turns;
  int32_t look_mirror;
  int32_t look_crop;
  int32_t look_copyable;
  // Light and colour: exposure (EV, ±5), contrast, saturation, temperature,
  // tint (±100); 0 = unchanged.
  float look_light[5];
  // Sound (slice 3): muted, volume 0..2, fades on the program's ends.
  int32_t look_mute;
  float look_volume;
  int32_t look_fade_in_ms;
  int32_t look_fade_out_ms;
  float look_speed;  // 0.5, 1 or 2 (slice 4)
} mv_editor_view;
uint64_t mv_chrome_editor_generation(void);
bool mv_chrome_editor_view(mv_editor_view* out);
int32_t mv_chrome_editor_name(char* buf, int32_t size);
// Kept source ranges, (in, out) pairs, in program order; returns the count.
int32_t mv_chrome_editor_pieces(int64_t* pairs, int32_t cap_pairs);
// Thumbnail `index` (0 .. strip_count-1): RGBA8 into `rgba` (cap bytes);
// returns width * height * 4, or 0 when `cap` is short (width and height are
// still written). `source_ns` is the frame's own time.
int32_t mv_chrome_editor_thumb(int32_t index, uint8_t* rgba, int32_t cap, int32_t* width, int32_t* height,
                               int64_t* source_ns);
// The audio envelope across the clip (0..1); returns the count.
int32_t mv_chrome_editor_peaks(float* out, int32_t cap);
void mv_chrome_editor_seek(int64_t timeline_ns);
void mv_chrome_editor_toggle_play(void);
void mv_chrome_editor_step(int32_t frames);
// 1 split at the playhead, 2 delete (the marked range, else the selected
// piece), 3 set in (cut everything before), 4 set out (cut everything after),
// 5 undo, 6 redo, 14 mark in, 15 mark out, 16 clear the marks; the look
// (docs/plans/video-editor-look.md): 17 turn left, 18 turn right, 19 mirror
// left-right, 20 upside down, 21-26 crop original / 16:9 / 9:16 / 1:1 / 4:3 /
// 4:5, 27 save the frame at the playhead, 28 Auto light (auto tone on the frame
// at the playhead), 29 reset light and colour, 30 mute / unmute, 31-33 the
// speed 0.5x / 1x / 2x. A change that
// changes nothing beeps.
void mv_chrome_editor_edit(int32_t what);
// The look's light and colour (slice 2): slider `param` (0 exposure,
// 1 contrast, 2 saturation, 3 temperature, 4 tint) to `value`; phase 0 starts
// a drag (one undo step), 1 moves it, 2 ends it. Auto and Reset are
// mv_chrome_editor_edit 28 and 29.
void mv_chrome_editor_set_light(int32_t param, float value, int32_t phase);
// The look's sound (slice 3): `param` 0 volume (0..2), 1 fade in, 2 fade out
// (seconds, 0..5); phase as set_light. Mute is mv_chrome_editor_edit 30.
void mv_chrome_editor_set_sound(int32_t param, float value, int32_t phase);
void mv_chrome_editor_select(int32_t index);
// Queues keep_ranges on the Jobs pane: 0 keyframe cuts (instant), 1 exact.
void mv_chrome_editor_export(int32_t exact);
// Asks before discarding an edit that has not been exported.
void mv_chrome_editor_close(void);
// Dragging a piece's edge (edge 0 in, 1 out): begin, move in source time (the
// return is where the edge is, clamped; -1 not trimming), end. One undo step.
bool mv_chrome_editor_trim_begin(int32_t index, int32_t edge);
int64_t mv_chrome_editor_trim_to(int64_t source_ns);
void mv_chrome_editor_trim_end(void);
// J K L: key 0 J, 1 K, 2 L; phase 0 down, 1 auto-repeat, 2 up.
void mv_chrome_editor_shuttle(int32_t key, int32_t phase);

#ifdef __cplusplus
}
#endif
