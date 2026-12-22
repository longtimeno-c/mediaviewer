/* Copyright (C) 2026 longtimeno-c
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * MediaViewer core — the flat C ABI between the C# shell and the C++ core.
 *
 * This header is the contract specified in docs/design/14-abi.md. Read that document
 * before changing anything here; the rules below are load-bearing, not style.
 *
 *   - No C++ types cross this line. No std::, no COM interfaces, no
 *     inheritance, no exceptions, no RTTI.
 *   - Only: opaque handles, POD structs with fixed-width fields and explicit
 *     padding, UTF-8 `const char*` with documented ownership, and function
 *     pointers always paired with a `void* user_data`.
 *   - Every fallible call returns mv_status. Never a bool, never -1.
 *   - The side that allocates, frees.
 *   - Every function carries a thread annotation, and anything the C# UI
 *     thread calls must be [no-block].
 *
 * PIXELS DO NOT CROSS THIS LINE. Not textures, not decoded frames, not
 * ID3D11 anything. The swapchain lives entirely in C++; managed code learns a
 * canvas exists and sends it a size and input events. If you find yourself
 * wanting to marshal a decoded frame, the boundary is in the wrong place.
 */
#ifndef MEDIAVIEWER_MEDIAVIEWER_H
#define MEDIAVIEWER_MEDIAVIEWER_H

#include <stdint.h>

#if defined(_WIN32)
#  if defined(MV_BUILDING_CORE)
#    define MV_API __declspec(dllexport)
#  else
#    define MV_API __declspec(dllimport)
#  endif
#  define MV_CALL __cdecl
#else
#  define MV_API
#  define MV_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Versioning
 *
 * The managed side asserts on this at startup. A mismatched core DLL must fail
 * loudly rather than corrupt memory quietly — the failure mode of getting this
 * wrong is a struct layout change nobody notices until a field reads garbage.
 * ------------------------------------------------------------------------- */
#define MV_ABI_VERSION_MAJOR 0
#define MV_ABI_VERSION_MINOR 56 /* 0.10: PR 13 / 14 clip jobs and keyframe index (mediaviewer_clip.h); 0.11: issue #44 mv_video_set_hold; 0.12: issue #42 mv_status eject error categories; 0.13: PR 30 keep_ranges; 0.14: Milestone H result listings (mv_folder_open_list); 0.15: mv_folder_item clip flag; 0.16: pages (mv_image_info.page_count, mv_folder_select_page); 0.17: docs/design/25 open add-ons (mv_open_addon_*); 0.18: docs/design/25 contributed commands (mv_addon_commands_json); 0.19: mv_folder_set_hidden_kinds; 0.20: issue #226 mv_folder_entries; 0.21: mv_folder_renamed; 0.22: mv_folder_set_kind_filter; 0.23: cull bits and mv_folder_note_metadata_written; 0.24: docs/design/25 PR 56 settings pages and keymap packs (mv_addon_settings_*, mv_open_addon_keymap_json); 0.25: docs/design/25 PRs 58-59 screens and slots (mv_slots_*, host table v3, #348); 0.26: docs/design/25 PR 57 script add-ons (mv_script_*); 0.27: #352 mv_meta_parse_location; 0.28: #291 mv_folder_tag_search; 0.29: #410 mv_slots_command (a slot add-on's manifest command); 0.30: #402 slot add-ons in every window (mv_addon_load_guest, mv_addon_slot_addons_json); 0.31: #441 place terms (mv_slots_place_terms, host table place_matches); 0.32: #429 page sidebar (mv_folder_page_thumbs, mv_folder_page_thumb_path, MV_COMPLETION_PAGE_THUMB_READY); 0.33: #452 add-on notices and keep-alive (mv_slots_notices_json, mv_slots_notice_action; host table notice_post / notice_authorize / keep_alive); 0.34: #612 Settings -> Storage (mv_storage_report_json, mv_thumb_cache_clear / _sweep / _set_cap); 0.35: Enhance in the Video Editor (mv_slots_editor_item, contribution API 11 editor_items; host table frames_keep / sound_keep); 0.36: the Video Editor's look (mv_clip_look, mv_clip_request.look); 0.37: its sound in playback (mv_video_set_sound_look); 0.38: the Places world map (mv_slots_open_list_json, host table open_list, MV_SLOT_EVENT_RESIZE); 0.39: docs/plans/edit-refresh.md S5 docked Edit screens (mv_slots_screen_command, contribution API 13 place "edit"), host table still_faces / still_extend; 0.40: docs/plans/driftwire-menu-and-tunnel.md kept menu rows (host table keep_menu, mv_slots_menu_action, MV_SLOT_EVENT_MENU); 0.41: Phone access in the app (mv_phone_*, docs/plans/phone-in-the-app.md); 0.42: folder tiles show three covers (mv_folder_summary.cover_count, mv_folder_summary_cover_thumb_path_at); 0.43: Phone access as an add-on (mv_phone_* removed, docs/plans/phone-access-addon.md); 0.44: another computer's folders (mv_remote_*, docs/plans/desktop-client.md); 0.45: changing them where the server allows it (mv_remote_can_write, _add, _make_folder, _move, _remove, _fetch); 0.46: Local search settings without model load (mv_ai_hold_models); 0.47: administering a paired server (mv_remote_admin_*, docs/plans/remote-admin.md); 0.48: #814 mv_folder_item_days (the gallery's date groups); 0.49: albums (mv_albums_*, docs/plans/albums.md); 0.50: a folder's other files (mv_folder_file_*, summary flag bit 4); 0.51: #833 sensitive content (mv_folder_item flag bits 3-4, mv_folder_item_reveal, mv_sensitive_refresh, mv_path_sensitive, mv_path_reveal); 0.52: #832 Clear-out signals (add-on tag facts V4: shown size, sound track, software; MV_ADDON_TAG_FACTS_V4_SIZE); 0.53: #832 Clear-out piles (mv_ai_api clearout_json, after sensitive_generation); 0.54: #832 Clear-out bin (host table trash_item / put_back_item, after jpeg_sensitive_blur); 0.55: #832 Clear-out backups (host table note_deleted_photos, after put_back_item); 0.56: #813 GPX geotagging (mv_geotag_*) */

/* Packed as (major << 16) | minor. [any-thread] */
MV_API uint32_t MV_CALL mv_abi_version(void);

/* ---------------------------------------------------------------------------
 * Status
 * ------------------------------------------------------------------------- */
typedef enum mv_status {
  MV_OK = 0,
  MV_ERR_INVALID_ARG = 1,
  MV_ERR_OUT_OF_MEMORY = 2,
  MV_ERR_IO = 3,
  MV_ERR_UNSUPPORTED_FORMAT = 4,
  MV_ERR_CORRUPT = 5,
  MV_ERR_CANCELLED = 6,
  MV_ERR_DEVICE_LOST = 7,
  MV_ERR_INTERNAL = 8,
  /* Added for issue #42 (Import eject error categories); mv::status in
   * core/status.h mirrors these values exactly. */
  MV_ERR_BUSY = 9,             /* an active job or another process holds it open */
  MV_ERR_NOT_REMOVABLE = 10,   /* eject offered/attempted on a fixed or network volume */
  MV_ERR_PERMISSION_DENIED = 11,
  MV_ERR_NOT_FOUND = 12,       /* the volume or device is already gone */
  MV_ERR_TIMEOUT = 13
} mv_status;

/* Stable, allocation-free name for a status. Points at a string literal that
 * outlives the process; the caller must not free it. [any-thread] */
MV_API const char* MV_CALL mv_status_name(mv_status status);

/* Detail for the LAST failing call on the CALLING THREAD. The buffer is owned
 * by the core and is valid only until the next call on this thread — C# must
 * copy it immediately with Marshal.PtrToStringUTF8 and never store the pointer.
 * Returns an empty string, never NULL. [any-thread][no-block] */
MV_API const char* MV_CALL mv_last_error_message(void);

/* The correlation id of the last failing call on the calling thread. This is
 * what ties a managed MediaViewerException back to the native minidump that
 * caused it (docs/design/13-updates-and-telemetry.md). [any-thread][no-block] */
MV_API uint64_t MV_CALL mv_last_error_correlation_id(void);

/* ---------------------------------------------------------------------------
 * Session — the root handle
 * ------------------------------------------------------------------------- */
typedef struct mv_session* mv_session_t;

typedef struct mv_session_config {
  /* 0 selects max(1, cores - 2): the UI thread and the render thread are not
   * the pool's to spend. */
  uint32_t worker_count;
  /* Non-zero registers the ETW provider for this process. */
  uint32_t enable_etw;
} mv_session_config;

/* [any-thread] Creates a session. `config` may be NULL for defaults.
 * The returned handle is reference-counted with a count of one. */
MV_API mv_status MV_CALL mv_session_create(const mv_session_config* config,
                                           mv_session_t* out_session);

/* [any-thread] Handles are reference-counted so the filmstrip holding a
 * thumbnail and the canvas holding the same image do not fight over lifetime.
 * The C# wrapper never calls retain: it takes ownership of what the factory
 * returned and releases exactly once. */
MV_API mv_status MV_CALL mv_session_retain(mv_session_t session);
MV_API mv_status MV_CALL mv_session_release(mv_session_t session);

/* ---------------------------------------------------------------------------
 * Generations — cancellation, tied to view intent
 *
 * Every job carries the generation current when it was submitted. Navigating
 * away bumps the generation and everything queued at the old one is abandoned
 * at its next check. Without this, fast arrow-key browsing queues two hundred
 * dead decodes (docs/design/02-architecture.md).
 * ------------------------------------------------------------------------- */

/* [any-thread][no-block] Returns the new generation. */
MV_API mv_status MV_CALL mv_session_bump_generation(mv_session_t session,
                                                    uint32_t* out_generation);

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_session_current_generation(mv_session_t session,
                                                       uint32_t* out_generation);

/* ---------------------------------------------------------------------------
 * Completions — the core never touches the dispatcher
 *
 * C++ must never call DispatcherQueue.TryEnqueue, or any managed callback, from
 * a worker thread. Instead the core owns a completion queue and C# drains it:
 * no marshalling policy baked into the core, no managed code running on a
 * decode worker, completions naturally batched (a folder scan finishing 400
 * thumbnails is ONE drain, not 400 marshalling hops), and the core stays
 * testable headlessly with no dispatcher at all.
 *
 * IMAGE_OPENED means pixels may be ready on the native canvas. Draining this
 * queue does not wake an idle render thread; the lab/shell must
 * (docs/design/03-rendering.md rule 4).
 * ------------------------------------------------------------------------- */
typedef enum mv_completion_kind {
  MV_COMPLETION_NONE = 0,
  MV_COMPLETION_ECHO = 1,          /* PR 1's round-trip proof. */
  MV_COMPLETION_IMAGE_OPENED = 2,  /* PR 2. payload = (width << 32) | height. */
  MV_COMPLETION_FOLDER_READY = 3,  /* PR 4. payload = item count. */
  MV_COMPLETION_FOLDER_CHANGED = 4,/* watcher; payload = item count. */
  MV_COMPLETION_THUMB_READY = 5,   /* payload = item index. */
  MV_COMPLETION_FOLDER_SELECTED = 6,/* payload = selected index. */
  /* PR 5. payload = duration in nanoseconds. */
  MV_COMPLETION_VIDEO_OPENED = 7,
  /* Reached the end of the clip. payload = 0. */
  MV_COMPLETION_VIDEO_ENDED = 8,
  /* Play/pause/stop changed. payload = mv_play_state. Pushed on EVERY
   * transition, including ones the host asked for: telling the host about a
   * change it requested is redundant but never wrong, and the alternative is
   * threading "who caused this" through the command queue for no gain. Treat
   * these as notifications, not as acknowledgements of your own calls. The
   * ones that matter are the transitions the core makes on its own — reaching
   * the end of a clip, device loss. */
  MV_COMPLETION_VIDEO_STATE = 9,
  /* PR 26. payload = subfolder index. Cover thumb path is then readable. */
  MV_COMPLETION_FOLDER_SUMMARY = 10,
  /* 0.32 (#429). 11 and 12 are mediaviewer_clip.h's. payload = page;
   * generation = the page-thumb serial of mv_folder_page_thumbs. The page's
   * thumbnail path is then readable with mv_folder_page_thumb_path. */
  MV_COMPLETION_PAGE_THUMB_READY = 13
} mv_completion_kind;

typedef struct mv_completion {
  uint32_t kind;        /* mv_completion_kind */
  uint32_t status;      /* mv_status */
  uint64_t job_id;
  uint64_t correlation_id;
  uint32_t generation;
  uint32_t reserved;    /* explicit padding; keeps the struct 8-byte aligned
                         * and the layout obvious on both sides */
  int64_t  payload;     /* kind-specific scalar. Never a pointer. */
} mv_completion;

/* [any-thread] A manual-reset event, signalled while at least one completion is
 * pending. Owned by the session; the caller must NOT CloseHandle it. Returns
 * NULL on a bad handle. C# wraps this in a SafeWaitHandle with
 * ownsHandle:false. */
MV_API void* MV_CALL mv_completion_wait_handle(mv_session_t session);

/* [any-thread][no-block] Non-blocking drain into `out`. Returns the count
 * written; 0 when empty. Safe to call from the render loop. */
MV_API uint32_t MV_CALL mv_completion_drain(mv_session_t session, mv_completion* out,
                                            uint32_t capacity);

/* ---------------------------------------------------------------------------
 * The PR 1 round-trip
 *
 * docs/design/14-abi.md's PR 1 deliverable is "a header, an mv_guard, one call, a
 * SafeHandle, and a completion drain — proving the shape end to end before
 * anything is built on it."
 *
 * mv_session_echo IS that call, and it is deliberately shaped like the real
 * ones that follow: it does not compute the answer before returning. It
 * validates, copies the caller's string, submits a job at the current
 * generation, and returns a job id immediately. The answer arrives as a
 * completion. Opening an image in PR 2 has exactly this shape; if this call
 * were synchronous it would teach the wrong pattern on day one.
 * ------------------------------------------------------------------------- */

/* [any-thread][no-block] `utf8_text` is owned by the caller and copied before
 * this returns; the core never retains the pointer. The completion carries
 * MV_COMPLETION_ECHO with `payload` set to the byte length of the text. */
MV_API mv_status MV_CALL mv_session_echo(mv_session_t session, const char* utf8_text,
                                         uint64_t* out_job_id);

/* [any-thread][no-block] Diagnostics for the F3 overlay and the tests. */
typedef struct mv_job_stats {
  uint64_t submitted;
  uint64_t completed;
  uint64_t cancelled;
  uint64_t queue_depth;
  uint32_t worker_count;
  uint32_t generation;
} mv_job_stats;

MV_API mv_status MV_CALL mv_session_job_stats(mv_session_t session, mv_job_stats* out_stats);

/* ---------------------------------------------------------------------------
 * Image open — same shape as echo: returns a job id immediately, the answer
 * arrives as MV_COMPLETION_IMAGE_OPENED. Pixels never cross this line
 * (docs/design/14). The native present lab binds the D3D device out of band and
 * takes the resulting texture on the render thread.
 * ------------------------------------------------------------------------- */

typedef struct mv_image_info {
  uint32_t width;
  uint32_t height;
  uint32_t format;          /* 1 JPEG, 2 PNG, 3 BMP — matches codec::format_family */
  uint32_t icc_tagged;      /* non-zero if an ICC profile (or sRGB chunk) was used */
  uint32_t transfer_intent; /* 0 = display-referred (no tone map) */
  uint32_t page_count;      /* 0.16: pages in the file (TIFF, PDF, DOCX, ICO sizes,
                               HEIC top-level images); 1 for a single-page still.
                               Was `reserved` (always 0). */
} mv_image_info;

/* [any-thread][no-block] `utf8_path` is owned by the caller and copied before
 * this returns. Submit at the current generation; bump first when replacing
 * the view. */
MV_API mv_status MV_CALL mv_image_open(mv_session_t session, const char* utf8_path,
                                       uint64_t* out_job_id);

/* [any-thread][no-block] Last successfully opened image, if any. */
MV_API mv_status MV_CALL mv_session_image_info(mv_session_t session, mv_image_info* out_info);

/* ---------------------------------------------------------------------------
 * Folder — listing, watch, thumbs, select (PR 4)
 *
 * Same shape as image open: the scan returns a job id, FOLDER_READY carries
 * the count. Item strings are copied into a caller buffer (never a pointer
 * the core retains). Thumbnails are on-disk JPEG paths, never pixels.
 * ------------------------------------------------------------------------- */

/* PR 7 (ABI 0.5). A folder item is a navigation STOP, not a file: a camera's
 * RAW+JPEG and an iPhone Live Photo are paired at scan time (docs/design/04) into one
 * item. The primary (the JPEG / HEIC still) is what name, path, size, mtime,
 * thumbs, decode and prefetch use; the secondary is reachable through
 * mv_folder_item_pair_path. Unpaired and ambiguous files are single stops. */
typedef enum mv_pair_kind {
  MV_PAIR_NONE = 0,
  MV_PAIR_RAW_JPEG = 1,   /* primary JPEG/HEIC, secondary RAW */
  MV_PAIR_LIVE_PHOTO = 2  /* primary still (HEIC or JPG), secondary MOV */
} mv_pair_kind;

typedef struct mv_folder_item {
  uint32_t index;
  uint32_t flags;       /* bit 0 = selected; bit 1 = primary is a RAW (0.5);
                           bit 2 = primary is a video, by extension (0.15);
                           bit 3 = sensitive, blurred now: its thumbnail is the
                           blurred copy ("" until made), and the viewer asks
                           before it shows (0.51, #833); bit 4 = sensitive but
                           shown this run (mv_folder_item_reveal) */
  uint64_t size_bytes;  /* of the primary */
  int64_t  mtime_unix;  /* of the primary */
  uint32_t pair_kind;   /* mv_pair_kind (0.5; was reserved0, always 0 before) */
  uint32_t reserved1;
} mv_folder_item;

/* [any-thread][no-block] `utf8_dir` is copied. `utf8_select_path` may be NULL;
 * when set, the stop holding that file is selected after the scan (otherwise
 * index 0). Either half of a pair selects the pair's stop. FOLDER_READY /
 * FOLDER_CHANGED payloads count stops. */
MV_API mv_status MV_CALL mv_folder_open(mv_session_t session, const char* utf8_dir,
                                        const char* utf8_select_path, uint64_t* out_job_id);

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_count(mv_session_t session, uint32_t* out_count);
MV_API mv_status MV_CALL mv_folder_item_at(mv_session_t session, uint32_t index,
                                           mv_folder_item* out_item);

/* Caller buffer, UTF-8. `out_bytes` (optional) is the required size including
 * NUL. `cap == 0` returns the size and MV_ERR_INVALID_ARG. Truncates with NUL
 * if cap is too small and still reports the full size in out_bytes. */
MV_API mv_status MV_CALL mv_folder_item_name(mv_session_t session, uint32_t index, char* utf8,
                                             uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_folder_item_path(mv_session_t session, uint32_t index, char* utf8,
                                             uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_folder_item_thumb_path(mv_session_t session, uint32_t index,
                                                   char* utf8, uint32_t cap, uint32_t* out_bytes);
/* 0.5. The secondary file of a paired stop (the RAW of a RAW+JPEG, the MOV of
 * a Live Photo). Empty string (out_bytes 1) when pair_kind is MV_PAIR_NONE.
 * Same buffer rules as the calls above. */
MV_API mv_status MV_CALL mv_folder_item_pair_path(mv_session_t session, uint32_t index,
                                                  char* utf8, uint32_t cap, uint32_t* out_bytes);

/* [any-thread][no-block] Bump view generation, publish an LRU hit or open,
 * prefetch ±2. Pushes MV_COMPLETION_FOLDER_SELECTED. */
MV_API mv_status MV_CALL mv_folder_select(mv_session_t session, uint32_t index,
                                          uint64_t* out_job_id);

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_selected(mv_session_t session, uint32_t* out_index);

/* 0.16 [any-thread][no-block] Show page `page` (0-based) of the selected stop:
 * a multi-page TIFF, PDF or DOCX (docs/plans/audio-and-documents.md §2.3). Bumps
 * the view generation like a selection and decodes that page, without the LRU
 * or prefetch (a page turn is one decode). MV_COMPLETION_IMAGE_OPENED follows;
 * mv_session_image_info then reports the page count. A page past the end
 * completes with MV_ERR_INVALID_ARG; page 0 is the same as mv_folder_select. */
MV_API mv_status MV_CALL mv_folder_select_page(mv_session_t session, uint32_t page,
                                               uint64_t* out_job_id);

/* [any-thread][no-block] Visible-first thumbs: [first, first + count) go ahead
 * of the folder's backlog, `first` first, and ahead of earlier calls. Skipping
 * still generates every thumb, just not visible-first. */
MV_API mv_status MV_CALL mv_folder_thumbs_visible(mv_session_t session, uint32_t first,
                                                  uint32_t count);

/* 0.32 [any-thread][no-block] The page sidebar (issue #429): thumbnails of
 * pages `first` .. `first + count - 1` of the selected stop (a PDF or DOCX),
 * made by one background job from one open of the file and kept in the
 * thumbnail cache (pages past the end are skipped). Asking again for pages
 * already made or in flight costs nothing; a request replaces the wanted
 * window, so pages an earlier request asked for and that have scrolled away
 * are not rendered. Each page lands as MV_COMPLETION_PAGE_THUMB_READY with
 * payload = page and generation = `*out_serial`, which changes whenever the
 * selected stop does: a completion with another serial is stale. */
MV_API mv_status MV_CALL mv_folder_page_thumbs(mv_session_t session, uint32_t first,
                                               uint32_t count, uint32_t* out_serial);

/* 0.32 [any-thread][no-block] The JPEG path of page `page`'s thumbnail of the
 * selected stop, UTF-8, copied like mv_folder_item_thumb_path.
 * MV_ERR_NOT_FOUND until its MV_COMPLETION_PAGE_THUMB_READY. */
MV_API mv_status MV_CALL mv_folder_page_thumb_path(mv_session_t session, uint32_t page,
                                                   char* utf8, uint32_t cap,
                                                   uint32_t* out_bytes);

/* [any-thread][no-block] Ends the directory or result list: nothing is listed
 * afterwards. Pushes MV_COMPLETION_FOLDER_READY with payload 0, so a host
 * showing the listing empties it (a result list opened from the empty window
 * closing back to it). */
MV_API mv_status MV_CALL mv_folder_close(mv_session_t session);

/* ---------------------------------------------------------------------------
 * PR 26 — child folders of the open directory (docs/design/10 folder tiles)
 *
 * Listed on the same relist as media items, additive: a folder whose
 * subfolders cannot be read still shows its files. Strings use the same
 * caller-buffer rules as mv_folder_item_*. Summaries (counts + cover) are
 * requested lazily; the answer is FOLDER_SUMMARY, never I/O on this call.
 * ------------------------------------------------------------------------- */

/* [any-thread][no-block] The open directory, or empty when none. */
MV_API mv_status MV_CALL mv_folder_directory(mv_session_t session, char* utf8, uint32_t cap,
                                             uint32_t* out_bytes);

/* [any-thread][no-block] Child folders in natural order, housekeeping dropped. */
MV_API mv_status MV_CALL mv_folder_subfolder_count(mv_session_t session, uint32_t* out_count);
MV_API mv_status MV_CALL mv_folder_subfolder_name(mv_session_t session, uint32_t index, char* utf8,
                                                  uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_folder_subfolder_path(mv_session_t session, uint32_t index, char* utf8,
                                                  uint32_t cap, uint32_t* out_bytes);

typedef struct mv_folder_summary {
  uint32_t media_count;    /* media files directly in the folder */
  uint32_t subdir_count;   /* direct child folders */
  uint32_t flags;          /* bit 0 loaded, bit 1 has cover, bit 2 photos in a
                            * descendant, bit 3 bounded walk stopped early,
                            * bit 4 (0.50) the folder holds files that are not media */
  uint32_t cover_count;    /* 0.42: cover thumbs ready, 0..3, the big one first;
                            * was reserved (0), so an older core reads as one */
} mv_folder_summary;

/* [any-thread][no-block] Last summary for this tile; zeros until loaded. */
MV_API mv_status MV_CALL mv_folder_summary_at(mv_session_t session, uint32_t index,
                                              mv_folder_summary* out_summary);
MV_API mv_status MV_CALL mv_folder_summary_cover_thumb_path(mv_session_t session, uint32_t index,
                                                            char* utf8, uint32_t cap,
                                                            uint32_t* out_bytes);
/* [any-thread][no-block] 0.42. Cover `slot` < cover_count: the tile shows one big
 * photo and two small ones, spread across the folder (io/dir.h). The big one is
 * published first; FOLDER_SUMMARY fires again when the small ones are in. */
MV_API mv_status MV_CALL mv_folder_summary_cover_thumb_path_at(mv_session_t session,
                                                               uint32_t index, uint32_t slot,
                                                               char* utf8, uint32_t cap,
                                                               uint32_t* out_bytes);

/* [any-thread][no-block] Counts and a cover on a pool thread. Completion
 * FOLDER_SUMMARY, payload = index. A no-op if already loaded or out of range. */
MV_API mv_status MV_CALL mv_folder_request_summary(mv_session_t session, uint32_t index);

/* 0.50 -- the open directory's other files (docs/design/10 "Other files"): what
 * is neither media nor a folder (installers, documents, archives), listed on the
 * same pass and relist as the media items, natural order. The gallery shows
 * them; the viewer never opens them. Hidden, system and junk files and photo
 * sidecars (.xmp, .thm, .aae) are left out. Empty for a result listing and for
 * another computer's folder. Strings use the mv_folder_item_* buffer rules. */
typedef struct mv_folder_file {
  uint64_t size;           /* bytes */
  int64_t mtime_unix;      /* last write, seconds since 1970 UTC */
} mv_folder_file;

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_file_count(mv_session_t session, uint32_t* out_count);
MV_API mv_status MV_CALL mv_folder_file_at(mv_session_t session, uint32_t index,
                                           mv_folder_file* out_file);
MV_API mv_status MV_CALL mv_folder_file_name(mv_session_t session, uint32_t index, char* utf8,
                                             uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_folder_file_path(mv_session_t session, uint32_t index, char* utf8,
                                             uint32_t cap, uint32_t* out_bytes);

/* 0.6 (PR 9). Sort order, packed: key in bits 0-2 (0 name, 1 modified, 2 size,
 * 3 type, 4 date taken), descending in bit 3. `set` re-sorts the current
 * listing on a worker and keeps the current stop selected; it pushes
 * MV_COMPLETION_FOLDER_CHANGED when the new order is in place. Date taken
 * comes from the folder's tag pass (0.28, below: one bounded read per file, or
 * none from meta_cache.db); until a file's stamp is known it sorts by its
 * mtime, and the listing re-sorts when the pass ends.
 * The order applies to every later mv_folder_open. Unknown key bits mean name.
 * [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_set_sort(mv_session_t session, int32_t packed);
MV_API mv_status MV_CALL mv_folder_get_sort(mv_session_t session, int32_t* out_packed);

/* 0.28 (#291, docs/design/16 "File search"). Tag search over the open folder.
 * The folder's tag pass reads every file's camera, lens, made-with, software,
 * title, caption, keywords and creator once, in the background, after the
 * selected stop's first image (or on the first call here), waiting while
 * mv_present_set_busy says the viewer is busy, and keeps them in meta_cache.db
 * next to the thumbnail cache. This call is a lookup in memory, never a read:
 * the stops whose tags hold every word of `query_utf8` (folded like names),
 * as UTF-8 JSON
 *   {"done":n,"total":m,"reading":bool,"hits":[[index,"why"],...]}
 * `index` a folder item index (mv_folder_item_*), `why` the tag that matched
 * ("Canon EOS R5"). Caller-buffer rules as mv_folder_item_name.
 * `mv_folder_tag_generation` moves when the pass learns more: a host with a
 * search open re-runs it. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_tag_search(mv_session_t session, const char* query_utf8, char* utf8,
                                              uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_folder_tag_generation(mv_session_t session, uint64_t* out_generation);
/* 0.28 (#291): a metadata write landed for `utf8_path` (PR 12; a sidecar write leaves
 * the file's own stamp alone): its tags are read again. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_forget_tags(mv_session_t session, const char* utf8_path);
/* 0.48 (#814, docs/design/16 "Gallery"): each stop's capture day, yyyymmdd (0 while its
 * date is unread or when it has none), from the tag pass's memory through
 * calendar::capture_day, in listing order: the gallery's date groups. A result list
 * has none (all 0; its opener knows its days). Fills min(count, cap) entries;
 * `out_count` is the listing's count. Never a read. mv_folder_tag_generation moves
 * when more are known. The Windows chrome reads it; the Mac host has its own pass.
 * [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_item_days(mv_session_t session, int32_t* out_days, uint32_t cap,
                                             uint32_t* out_count);

/* 0.34 (#612, docs/design/04 "Thumbnail cache upkeep"). Settings -> Storage.
 *
 * mv_storage_report_json: what MediaViewer keeps on disk, with sizes, as
 * UTF-8 JSON {"rows":[{"id":"thumbnails","path":"...","bytes":n,"files":n},
 * ...],"total":n}. Ids (io/storage.h): thumbnails, search_cache, clipboard,
 * metadata_snapshots, addon_settings, addon:<folder>, open_addon:<folder>,
 * then the host's own places. `extra_utf8` names those, one "id<TAB>path" a
 * line (the crash database, the telemetry spool); may be NULL. Walks every
 * folder: [worker] -- never the UI thread. Caller-buffer rules as
 * mv_folder_item_name (`*out_bytes` > cap: call again with a larger buffer).
 *
 * mv_thumb_cache_clear: Clear. Deletes every cached thumbnail and its row;
 * the search cache (meta_cache.db) and metadata snapshots are untouched. The
 * open folder's tiles are forgotten, so they regenerate on request. [worker]
 *
 * mv_thumb_cache_sweep: queues the cache's sweep now (it also runs once a
 * session, after the first image is on screen): rows of an old spec and rows
 * whose JPEG is gone, JPEGs no row names, and the oldest over the cap. A
 * background job that waits while the viewer is busy (mv_present_set_busy).
 * A second call while one runs is a no-op. [any-thread][no-block]
 *
 * mv_thumb_cache_set_cap: the cache's size cap in bytes; 0, the default, is
 * none (a cap too small brings back cold thumbnails). The next sweep applies
 * it. Process-wide. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_storage_report_json(const char* extra_utf8, char* utf8, uint32_t cap,
                                                uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_thumb_cache_clear(mv_session_t session);
MV_API mv_status MV_CALL mv_thumb_cache_sweep(mv_session_t session);
MV_API mv_status MV_CALL mv_thumb_cache_set_cap(uint64_t cap_bytes);

/* 0.41 added mv_phone_request / _state_json / _resume / _stop (Phone access in
 * the app, docs/plans/phone-in-the-app.md); 0.43 removed them: Phone access is
 * an add-on (docs/plans/phone-access-addon.md), reached through mv_slots_* like
 * every add-on's screen, and Local search's catalogue reaches it through the
 * host table's catalogue_* rows. */

/* docs/plans/self-hosted.md "Tray": mv_host_tray_start, in the first window's
 * process at launch, watches `driftwire host` on this computer: while it runs
 * its server menu is a kept entry of mv_slots_notices_json ("shell": true; its
 * Open row opens Settings → Phone access; its own icon) and the process is kept
 * in the background as an add-on's keep would; "login" says whether the app's
 * login item is wanted. mv_host_tray_stop at quit, before the add-ons unload;
 * it never waits on a `host` verb in flight. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_host_tray_start(void);
MV_API mv_status MV_CALL mv_host_tray_stop(void);

/* 0.44 (docs/plans/desktop-client.md, #686). Another computer's folders: a
 * self-hosted computer or a Synology running driftwire, paired from its code
 * (no password) and pinned in the folder tree, read-only.
 *
 * A remote folder is a key, "remote:<server>/<root>/<rel>/", and its files
 * "remote:<server>/<root>/<rel>". mv_list_subdirectories and mv_folder_open
 * take a folder key as they take a path: the listing comes from the server
 * (no stat), each item's thumbnail is its tile, and opening one shows its tile
 * first, then its original once fetched into the cache (%LocalAppData%\
 * MediaViewer\remote-cache). A server that does not answer lists the folder as
 * it was last listed here.
 *
 * mv_remote_servers_json: [{"name","key","state","role"}], state one of unknown,
 * online, unreachable, access_ended, wrong_service, too_old; role what the
 * server lets this desktop do ("view", "change", "admin"; "" until it has
 * answered this run, or from a service older than roles); "admin" whether it
 * may be administered from here: "offered", or why not -- "not-computer" (the
 * server knows this computer as a phone: paired before 0.1.48 kept its
 * computers), "limited" (an end or only some folders), "guest", "older" (a
 * service that gives no reason) -- "" until it has answered this run (an
 * added field: no version bump); never blocks.
 * mv_remote_generation bumps when that changes.
 * mv_remote_preview_json: what a pasted code says before it is used:
 * {"name","fingerprint"} (compare it with the other computer's card), or
 * {"error":"words to show"}; never blocks.
 * mv_remote_pair_start: pairs on a worker; mv_remote_pair_state_json polls
 * {"busy":bool,"ok":bool,"words":"...","key":"remote:<id>/","seq":n} for the
 * notice: `key` the server the last pairing that worked added, `seq` how many
 * have worked this run (0: none), so a host pins each one once (2026-11-18).
 * mv_remote_forget: forgets a server here (keys, cache) on a worker; the
 * server's owner removes this computer there.
 * Buffer rules as mv_storage_report_json. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_remote_servers_json(char* utf8, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_generation(uint64_t* out_generation);
MV_API mv_status MV_CALL mv_remote_preview_json(const char* code_utf8, char* utf8, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_pair_start(const char* code_utf8);
MV_API mv_status MV_CALL mv_remote_pair_state_json(char* utf8, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_forget(const char* server_key_utf8);

/* 0.45: changing another computer's folders (docs/plans/desktop-client.md §6) where its
 * server lets this computer "change" files and marks that folder writable.
 * mv_remote_can_write / mv_remote_write_problem: whether it may at a key now, and why not in
 * words a command shows ("" when it may). [any-thread][no-block]
 * The rest BLOCK (a worker): mv_remote_exists (one stat), mv_remote_make_folder (a new folder
 * `name` in `parent_key`; an existing one is MV_ERR_PERMISSION_DENIED), mv_remote_add (a local
 * file up as `name`; the server never replaces, it names it "name (2).ext"; resumes by itself
 * after a dropped link), mv_remote_move (within one server, a rename when `to_parent_key` is
 * its own folder; `out_taken` 1 when the name is someone else's, nothing replaced),
 * mv_remote_remove (into that folder's trash on the server), mv_remote_fetch (the original
 * here, whole: its local path). `progress` gets the bytes so far; a non-zero return stops
 * the call (MV_ERR_CANCELLED). The out key / path: what fits, NUL-ended, with `out_bytes` the
 * whole size -- and MV_OK even when the buffer is short, since the change was made: never call
 * one of these again to size a buffer (it would upload or move a second time). */
typedef int32_t(MV_CALL* mv_remote_progress_fn)(uint64_t bytes, void* user);
MV_API mv_status MV_CALL mv_remote_can_write(const char* key_utf8, uint8_t* out_can);
MV_API mv_status MV_CALL mv_remote_write_problem(const char* key_utf8, char* utf8, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_exists(const char* key_utf8, uint8_t* out_exists);
MV_API mv_status MV_CALL mv_remote_make_folder(const char* parent_key_utf8, const char* name_utf8, char* out_key,
                                               uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_add(const char* parent_key_utf8, const char* local_path_utf8, const char* name_utf8,
                                       mv_remote_progress_fn progress, void* user, char* out_key, uint32_t cap,
                                       uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_move(const char* key_utf8, const char* to_parent_key_utf8, const char* name_utf8,
                                        uint8_t* out_taken, char* out_key, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_remove(const char* key_utf8);
MV_API mv_status MV_CALL mv_remote_fetch(const char* key_utf8, mv_remote_progress_fn progress, void* user,
                                         char* out_path, uint32_t cap, uint32_t* out_bytes);

/* 0.47: administering a paired server from this computer (docs/plans/remote-admin.md), behind
 * the owner's passphrase: the Mac's mv_chrome_remote_admin_* for the Windows chrome. The server
 * offers it only to a computer paired for good, never a phone or a guest. `server_key` is the
 * server's "remote:<id>/" key; one that is not a server here answers as an unknown server.
 * mv_remote_admin_offered: whether the server lets this computer administer it (connects if
 * needed). mv_remote_admin_unlock and mv_remote_admin_request write one JSON line:
 * {"ok":true,"answer":{...}} or {"ok":false,"error":"<status name>","why":"<refusal>",
 * "refusal":{...}}; why is "no-passphrase", "needs-unlock", "passphrase", "passphrase-changed",
 * "locked-out" (refusal.until, unix seconds), "slow-down" or "". `request_json` is one
 * {"do":...} verb as the host's own Phone access card sends it. The line is what fits,
 * NUL-ended, `out_bytes` its whole size, and MV_OK even when cut: a request may have changed
 * something, so never call one again to size a buffer -- pass 256 KiB.
 * The passphrase must already be NFC (the C# chrome normalises it, as the Mac's bridge does);
 * it is never kept: the key made from it stays in memory for the unlock's ten minutes,
 * re-unlocking after a dropped link, and mv_remote_admin_lock forgets it and tells the server.
 * mv_remote_admin_own_key: this computer's device key for the server as its lists show it (64
 * hex, "" unknown), so the chrome can mark its own row; buffer rules as mv_storage_report_json,
 * never blocks. Offered, unlock, request and lock BLOCK (a round trip; unlock runs Argon2id,
 * about a second): call them on a worker. [any-thread] */
MV_API mv_status MV_CALL mv_remote_admin_offered(const char* server_key_utf8, uint8_t* out_offered);
MV_API mv_status MV_CALL mv_remote_admin_unlock(const char* server_key_utf8, const char* passphrase_utf8, char* utf8,
                                                uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_admin_request(const char* server_key_utf8, const char* request_json_utf8,
                                                 char* utf8, uint32_t cap, uint32_t* out_bytes);
MV_API mv_status MV_CALL mv_remote_admin_lock(const char* server_key_utf8);
MV_API mv_status MV_CALL mv_remote_admin_own_key(const char* server_key_utf8, char* utf8, uint32_t cap,
                                                 uint32_t* out_bytes);

/* 0.19. Kinds the folder listing leaves out (Settings, "Show audio files" /
 * "Show documents"): MV_FOLDER_HIDE_AUDIO (MP3, M4A, M4P) and
 * MV_FOLDER_HIDE_DOCUMENTS (PDF, DOCX). The file a folder was opened on, and
 * the current stop, stay listed even when of a hidden kind, so opening one
 * explicitly still shows it. `set` re-applies the current listing on a worker
 * like mv_folder_set_sort (FOLDER_CHANGED) and applies to every later open;
 * unknown bits are dropped. Default 0, everything listed.
 * [any-thread][no-block] */
#define MV_FOLDER_HIDE_AUDIO 0x1u
#define MV_FOLDER_HIDE_DOCUMENTS 0x2u
MV_API mv_status MV_CALL mv_folder_set_hidden_kinds(mv_session_t session, uint32_t mask);

/* 0.20 (issue #210). The host is renaming the stop at `old_utf8` to
 * `new_utf8` (F2, in the open folder); call it from the job once the new
 * name is chosen and before the file moves. The first relist that finds
 * `new_utf8` and not `old_utf8` (the folder watcher's) keeps the stop
 * selected under its new name, where it would otherwise let the next one
 * slide into its place, and what is on screen stays (no decode; the
 * navigation cache is keyed by path, so leaving and coming back decodes it
 * again). A rename that never lands leaves nothing to follow. Opening
 * another folder forgets it. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_renamed(mv_session_t session, const char* old_utf8,
                                           const char* new_utf8);

/* 0.22 (issue #206). The kind filter, View > Show: a view of the listing,
 * set for as long as the user asks and never saved. `mask` is
 * MV_FOLDER_HIDE_* bits: STILLS (JPEG, HEIC, PNG, GIF... not RAW), CLIPS,
 * RAW (a RAW, or a RAW+JPEG pair whichever half leads), AUDIO, DOCUMENTS,
 * and UNMARKED, which keeps only the `kept_count` UTF-8 paths in `kept`
 * (the marks when "Marked" was chosen; copied, so the caller may free them).
 * The file a folder was opened on, and the current stop, stay on a relist;
 * the relist this call makes does not keep them unless they pass, so the
 * current stop moves to the nearest one that does. A filter that leaves
 * nothing keeps the current stop. Re-applies like mv_folder_set_hidden_kinds
 * (FOLDER_CHANGED) and applies to every later open; 0 lists everything.
 * Unknown bits are dropped. [any-thread][no-block] */
#define MV_FOLDER_HIDE_STILLS 0x4u
#define MV_FOLDER_HIDE_CLIPS 0x8u
#define MV_FOLDER_HIDE_RAW 0x10u
#define MV_FOLDER_HIDE_UNMARKED 0x20u
/* Still 0.20, stacked on #206 (issue #207): the cull filter, on each file's
 * rating and colour label (XMP xmp:Rating / xmp:Label, the sidecar wins),
 * read on a worker and cached by path + size + mtime, never at scan.
 * REJECTED hides rating -1; UNPICKED hides everything rated below one star;
 * a label in bits 8-10 (1 Red, 2 Yellow, 3 Green, 4 Blue, 5 Purple, shifted
 * by MV_FOLDER_LABEL_SHIFT) hides every file without that label. A mask with
 * any of these reads the ratings still missing before the relist this call
 * makes (the listing stays as it was until then), and choosing it again
 * re-applies it. A file not read yet counts as unrated and unlabelled until
 * the worker's own relist. */
#define MV_FOLDER_HIDE_REJECTED 0x40u
#define MV_FOLDER_HIDE_UNPICKED 0x80u
#define MV_FOLDER_LABEL_SHIFT 8u
#define MV_FOLDER_HIDE_OTHER_LABELS 0x700u
MV_API mv_status MV_CALL mv_folder_set_kind_filter(mv_session_t session, uint32_t mask,
                                                   const char* const* kept, uint32_t kept_count);

/* 0.20 (issue #207). The host rewrote `utf8_path`'s rating or label (PR 12's
 * writer): drops the rating and label the cull filter cached for it, which a
 * sidecar write cannot change the key of, so the next relist reads it again.
 * A read already running for it is not kept. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_note_metadata_written(mv_session_t session, const char* utf8_path);

/* 0.27 (#352). The Metadata pane's Location editor: what a person typed, read
 * by the core so both hosts accept the same forms (meta::parse_location in
 * src/meta/meta.h: decimal "38.7979, -9.3907", N/S/E/W on either side,
 * degrees-minutes-seconds "38°47′52″ N, 9°23′27″ W" or "38 47 52 N 9 23 27 W").
 * Pure: no session, no file, no I/O. MV_OK for every answer, an unreadable
 * one included (kind INVALID); MV_ERR_INVALID_ARG only for a null pointer or a
 * struct_size below the fields through `text`.
 *   POINT    lat / lon set; text = "38.79790° N, 9.39070° W" (the preview)
 *   BLANK    whitespace only: the editor's "remove the location"; text empty
 *   INVALID  text = one line saying why, for under the field
 * [any-thread][no-block] */
#define MV_LOCATION_POINT 0u
#define MV_LOCATION_BLANK 1u
#define MV_LOCATION_INVALID 2u
typedef struct mv_location_input {
  uint32_t struct_size; /* sizeof(mv_location_input), set by the caller */
  uint32_t kind;        /* MV_LOCATION_* */
  double lat, lon;      /* POINT: WGS 84 degrees, north / east positive */
  char text[128];       /* UTF-8, NUL-terminated (see above) */
} mv_location_input;
MV_API mv_status MV_CALL mv_meta_parse_location(const char* utf8, mv_location_input* out);

/* 0.48 (#813, docs/design/06 "Geotagging from a GPX track"). Match photos and
 * clips to a GPX track log by capture time and write their coordinates through
 * the metadata writer. No session: one process-wide geotag session
 * (src/abi/geotag_session.h), shared with the Mac chrome.
 *
 * mv_geotag_run runs `op` on a JSON request and keeps its JSON answer for the
 * calling thread; *out_answer_bytes is its size without the NUL, and
 * mv_geotag_answer copies it (cap must exceed it). The request and the
 * answers are in geotag_session.h and docs/design/06. Every op reads or writes
 * files: [worker-only][blocking]. Ops are serialised.
 * mv_geotag_cancel stops the running op between files; mv_geotag_progress is
 * how far it is. Both [any-thread][no-block]. mv_geotag_can_undo: the last
 * MV_GEOTAG_WRITE can be taken back with MV_GEOTAG_UNDO. [any-thread][no-block] */
#define MV_GEOTAG_PREVIEW 0u
#define MV_GEOTAG_OFFSET_FROM 1u
#define MV_GEOTAG_WRITE 2u
#define MV_GEOTAG_UNDO 3u
MV_API mv_status MV_CALL mv_geotag_run(uint32_t op, const char* request_json_utf8, uint32_t* out_answer_bytes);
MV_API mv_status MV_CALL mv_geotag_answer(char* utf8, uint32_t cap);
MV_API mv_status MV_CALL mv_geotag_cancel(void);
MV_API mv_status MV_CALL mv_geotag_progress(uint32_t* out_done, uint32_t* out_total);
MV_API mv_status MV_CALL mv_geotag_can_undo(uint32_t* out_can_undo);

/* 0.6 (PR 9). The immediate subdirectories of `utf8_dir` for the folder tree:
 * hidden, system and dot directories skipped, sorted case-insensitively. One
 * directory read, so call it from a worker, never the UI thread. Writes
 * "name	path
" lines (tabs and newlines in a name are flattened to spaces);
 * buffer rules as mv_folder_item_name. MV_ERR_IO if the directory cannot be
 * read. */
MV_API mv_status MV_CALL mv_list_subdirectories(const char* utf8_dir, char* utf8, uint32_t cap,
                                                uint32_t* out_bytes);

/* 0.7 (PR 10). The file at `utf8_path` changed on disk (a lossless rotate
 * rewrote it): drop its decoded pixels from the navigation LRU, so the next
 * mv_folder_select of it decodes the new bytes instead of republishing the
 * old texture. A path that is not cached is fine (MV_OK). Does not select,
 * decode or touch the file. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_forget(mv_session_t session, const char* utf8_path);

/* 0.14 (Milestone H, PR 22; docs/design/17 "UI and commands"). A listing that is
 * not a directory: search results, shown by the same gallery, filmstrip,
 * selection, keyboard model and thumbnail cache as a folder. Items keep the
 * order given (best match first; the sort order does not apply), are never
 * paired and are not watched. An item with a moment (`moments_ms[i]` >= 0)
 * is a clip that opens PAUSED on that frame (an exact seek: the keyframe
 * before it, decoded forward). `moments_ms` may be NULL (all -1).
 * mv_folder_directory reports "" while a list is open; its title is
 * mv_folder_list_title. FOLDER_READY carries the count, as for a folder.
 * mv_folder_open of a directory ends the list. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_open_list(mv_session_t session, const char* title_utf8,
                                             const char* const* paths_utf8,
                                             const int64_t* moments_ms, uint32_t count,
                                             uint32_t select_index, uint64_t* out_job_id);
/* The list's title ("guy on a skateboard"), or "" when a directory is open.
 * Buffer rules as mv_folder_item_name. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_list_title(mv_session_t session, char* utf8, uint32_t cap,
                                              uint32_t* out_bytes);
/* The moment an item opens on, -1 for none. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_item_moment(mv_session_t session, uint32_t index,
                                               int64_t* out_ms);

/* 0.20 (issue #226). The whole listing in one call under one lock, so a relist
 * of N stops costs the host one call instead of ~8N (mv_folder_item_at, the
 * four strings and the moment, each with a size query). One entry per stop, in
 * order; each entry's four strings are NUL-terminated in `strings` at the byte
 * offsets it names. Neither buffer is retained.
 *
 * `out_count` and `out_string_bytes` are required and always report what the
 * whole listing needs. If `entry_cap` or `string_cap` is too small (including
 * 0 with NULL buffers, the size query), nothing is written and the call returns
 * MV_ERR_INVALID_ARG: grow both and call again. The listing can change between
 * the two calls, so loop until MV_OK. [any-thread][no-block] */
typedef struct mv_folder_entry {
  mv_folder_item item;   /* as mv_folder_item_at */
  int64_t moment_ms;     /* as mv_folder_item_moment: -1 for none */
  uint32_t name_offset;  /* byte offsets into `strings` */
  uint32_t path_offset;
  uint32_t thumb_offset; /* "" until THUMB_READY for the stop */
  uint32_t pair_offset;  /* "" when pair_kind is MV_PAIR_NONE */
} mv_folder_entry;       /* 56 bytes */
MV_API mv_status MV_CALL mv_folder_entries(mv_session_t session, mv_folder_entry* entries,
                                           uint32_t entry_cap, char* strings,
                                           uint32_t string_cap, uint32_t* out_count,
                                           uint32_t* out_string_bytes);

/* 0.51 (#833) sensitive content. Local search (the AI pack) decides which
 * pictures are blurred: Settings -> Local search -> Sensitive content, off by
 * default. The app holds no list of its own; these calls ask the pack's set.
 *
 * mv_folder_item_reveal: "Show" (reveal 1) shows the item until the app quits,
 * in every window; "Hide again" (0) blurs it again. Pushes
 * MV_COMPLETION_THUMB_READY for the item so its tile re-reads.
 * mv_sensitive_refresh: the pack posted MV_ADDON_EVENT_AI_SENSITIVE (or a
 * mark changed): re-reads the set; when it moved, makes the blurred copies of
 * the folder's newly flagged items on the job system and pushes
 * MV_COMPLETION_FOLDER_CHANGED, so the chrome re-lists (flags and thumbs).
 * mv_path_sensitive / mv_path_reveal: the same for a path that is no folder
 * item (a People cover, a result elsewhere): *out_state 0 not in the set,
 * 1 blurred now, 2 shown this run. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_folder_item_reveal(mv_session_t session, uint32_t index, int32_t reveal);
MV_API mv_status MV_CALL mv_sensitive_refresh(mv_session_t session);
MV_API mv_status MV_CALL mv_path_sensitive(const char* utf8_path, int32_t* out_state);
MV_API mv_status MV_CALL mv_path_reveal(const char* utf8_path, int32_t reveal);
/* Whether the setting is on (the pack is attached and says so): the chromes
 * offer "Blur this one" and the like only then. */
MV_API mv_status MV_CALL mv_sensitive_enabled(int32_t* out_on);

/* -------------------------------------------------------------------------
 * PR 5 — video. docs/design/05-video-pipeline.md, docs/design/14-abi.md.
 *
 * Times are int64 NANOSECONDS everywhere, matching player::time_ns. No frame,
 * texture or ID3D11* ever crosses this line (docs/design/14 "What crosses, and what
 * does not"): the host learns a clip is open and sends it transport commands.
 * Pixels stay in C++.
 * ------------------------------------------------------------------------- */

typedef enum mv_play_state {
  MV_PLAY_STOPPED = 0,
  MV_PLAY_PLAYING = 1,
  MV_PLAY_PAUSED  = 2,
  MV_PLAY_ENDED   = 3
} mv_play_state;

typedef enum mv_decoder_kind {
  MV_DECODER_NONE = 0,
  MV_DECODER_D3D11VA = 1, /* hardware, on our own device */
  MV_DECODER_SOFTWARE = 2 /* CPU fallback. Must be visible, never silent. */
} mv_decoder_kind;

typedef struct mv_video_info {
  int64_t  duration_ns;
  uint32_t width;
  uint32_t height;
  double   frame_rate;      /* nominal only; presentation is on PTS */
  uint32_t audio_tracks;
  uint32_t video_tracks;
  uint32_t decoder;         /* mv_decoder_kind */
  uint32_t flags;           /* bit 0 = has audio, bit 1 = 10-bit */
  char     codec_name[32];  /* NUL-terminated, e.g. "hevc" */
} mv_video_info;

/* The F3 overlay and any managed diagnostics read this. Counters are separated
 * deliberately: a cadence hold is CORRECT on 24p content at 60 Hz, and merging
 * it with a starvation hold makes healthy playback look broken. */
typedef struct mv_video_stats {
  int64_t  position_ns;
  int64_t  audio_clock_ns;
  double   err_ms_p50;
  double   err_ms_p99;
  double   drift_slope_ms_per_min;
  double   playback_rate;
  uint64_t frames_presented;
  uint64_t frames_dropped_late;
  uint64_t holds_cadence;
  uint64_t holds_starved;
  uint64_t device_rebuilds;
  uint64_t position_discontinuities;
  uint32_t audio_master;    /* 0 => host-clock fallback */
  uint32_t fallback_reason;
} mv_video_stats;

/* [any-thread][no-block] Opens a clip. Returns immediately with a job id; the
 * answer arrives as MV_COMPLETION_VIDEO_OPENED. Bumps the view generation, so
 * in-flight work for the previous item is cancelled. */
MV_API mv_status MV_CALL mv_video_open(mv_session_t session, const char* utf8_path,
                                       uint64_t* out_job_id);

/* [any-thread][no-block] Idempotent; closing nothing is not an error. */
MV_API mv_status MV_CALL mv_video_close(mv_session_t session);

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_video_play(mv_session_t session);
MV_API mv_status MV_CALL mv_video_pause(mv_session_t session);

/* [any-thread][no-block] Issue #44 (ABI 0.11). `hold` 1 while an overlay covers
 * the canvas (the gallery): a playing clip pauses and a clip opened under the
 * hold stays paused on its first frame. `hold` 0 lifts it: the clip that was
 * playing on entry resumes if it is still the one on screen and `resume` is 1;
 * anything selected meanwhile waits for mv_video_play. `resume` is ignored
 * while holding. Play / pause under the hold are the user's and are kept. */
MV_API mv_status MV_CALL mv_video_set_hold(mv_session_t session, int32_t hold, int32_t resume);

/* [any-thread][no-block] `exact` 0 while dragging the scrubber (nearest
 * keyframe, no decode — instant); 1 on release or a typed position (decode
 * forward to the exact frame). docs/design/05's fast-then-accurate rule. */
MV_API mv_status MV_CALL mv_video_seek(mv_session_t session, int64_t position_ns,
                                       int32_t exact);

/* [any-thread][no-block] Paused only. +1 / -1. Backward is a keyframe seek plus
 * a forward decode, so it is not as cheap as forward. */
MV_API mv_status MV_CALL mv_video_step(mv_session_t session, int32_t frames);

/* [any-thread][no-block] 0.25 .. 4.0, clamped. Pitch-corrected via a chained
 * atempo filter (one instance only covers 0.5-2.0). */
MV_API mv_status MV_CALL mv_video_set_rate(mv_session_t session, double rate);

/* [any-thread][no-block] volume 0.0 .. 1.0. */
MV_API mv_status MV_CALL mv_video_set_volume(mv_session_t session, float volume);
MV_API mv_status MV_CALL mv_video_set_muted(mv_session_t session, int32_t muted);
/* [any-thread][no-block] 0.37: the Video Editor's sound look on the clip
 * playing (docs/plans/video-editor-look.md): every decoded sample scaled by
 * `volume` (0..2; 0 mutes) and faded in over the program's first
 * `fade_in_ms` and out over its last `fade_out_ms`, the program being the
 * `range_count` kept (in, out) source ranges in `ranges_ns` (flattened, read
 * during the call). Separate from the listener's volume and mute. volume 1
 * with no fades (or range_count 0 with volume 1) clears it. */
MV_API mv_status MV_CALL mv_video_set_sound_look(mv_session_t session, const int64_t* ranges_ns,
                                                 uint32_t range_count, float volume, int32_t fade_in_ms,
                                                 int32_t fade_out_ms);
MV_API mv_status MV_CALL mv_video_select_audio_track(mv_session_t session, uint32_t index);

/* [any-thread][no-block] A-B loop. b_ns < 0 clears it. */
MV_API mv_status MV_CALL mv_video_set_loop(mv_session_t session, int64_t a_ns, int64_t b_ns);

/* [any-thread][no-block] */
MV_API mv_status MV_CALL mv_video_position(mv_session_t session, int64_t* out_position_ns);
MV_API mv_status MV_CALL mv_video_state(mv_session_t session, uint32_t* out_state);
MV_API mv_status MV_CALL mv_video_get_info(mv_session_t session, mv_video_info* out_info);
MV_API mv_status MV_CALL mv_video_get_stats(mv_session_t session, mv_video_stats* out_stats);

/* 0.49: albums and collections (docs/plans/albums.md). One type for the owner's albums and the
 * app's suggested collections (trips, On this day, people, places, events, highlights): owner
 * decision 2026-12-14. A collection is a named, ordered list of references to items (files,
 * `photos:<id>` Photos items, `remote:<server>/<root>/<rel>` items on a paired computer); never a
 * copy or a move: no call here writes, moves or renames a media file. JSON in and out, as
 * {"do":"<verb>",...}:
 *   list                         {"albums":[{"id","name","count","cover":"<openable path or ''>",
 *                                 "kind","origin":"owner|app","first","last","place","pinned"}],
 *                                 "deleted":[{"id","name","count"}],"read_only":false}
 *   create  name [items]         {"id"}               items: openable paths, added in order
 *   rename  id name              {}
 *   delete  id / restore id      {}                   a deleted album is kept 30 days
 *   add     id items             {"entries":[...]}    an item already there is not added twice
 *   remove  id entries           {}
 *   move    id entry [before]    {}                   before "" or absent: to the end
 *   cover   id entry             {}                   "" : the first item
 *   items   id                   {"id","name","items":[{"entry","path","name",
 *                                 "state":"here|moved|missing|remote"}],"missing":N}
 *                                 resolves each file (a moved one is found by its fingerprint
 *                                 among the index's files of its size) and repoints moved ones.
 *   containing path              {"albums":[id,...]}  the live albums the item is in
 *   from_folder path [name] [subfolders] [follow]
 *                                {"id"}               a folder on this computer as an album:
 *                                 follow false (default), its media files now, in name order,
 *                                 as an ordinary album; follow true, kept in step with the folder
 *                                 (items read from it whenever listed or opened; no add, remove
 *                                 or reorder). name defaults to the folder's.
 *   follow  id [path] follow [subfolders]
 *                                {}                   start following `path`, or stop: the
 *                                 folder's files at that moment become the album's items.
 *                                 list gives "folder" and "subfolders"; items gives "folder" and,
 *                                 when the folder cannot be read, "folder_missing":true with
 *                                 the items kept from before.
 *   pin     id pinned            {}                   pinned to the top of the Collections view
 *   order   id [before]          {}                   its place among the collections
 * Suggestions (a producer's offers; nothing is stored until the owner answers): a suggestion is
 * {"kind":"trip|on-this-day|person|place|event|highlights","first":yyyymmdd,"last":yyyymmdd,
 *  "place":"..","people":[keys],"name":"..","items":[openable paths],"cover":index}; its stable
 * id comes from kind, first, last, place and people only (album.h suggestion_id).
 *   suggestions                  {"state":"ready|computing|unavailable","suggestions":[{"id",
 *                                 "kind","first","last","place","people","name","reason",
 *                                 "items":[paths],"count","cover":index,"cover_path"}]}
 *                                 what Local search suggests now (people, places, events, recent
 *                                 highlights), the answered ones left out. Computed in the
 *                                 background: "computing" until the first pass is done, then call
 *                                 again; "unavailable" without Local search. Pass an object back
 *                                 as keep's or dismiss's `suggestion`, edited if wanted (name,
 *                                 items, cover): its id does not change.
 *   pending suggestions:[...]    {"ids":[id per suggestion],"pending":[indexes not answered]}
 *   keep    suggestion           {"id"}               a kept collection; never offered again
 *   dismiss suggestion           {}                   never offered again (items not needed)
 * Errors: MV_ERR_INVALID_ARG for a bad request, an unknown album or entry, or a name that is
 * empty or over 256 bytes; MV_ERR_PERMISSION_DENIED while the album file is unreadable (it is
 * then never overwritten). Buffer rules as mv_folder_item_name, `needed` counting the NUL.
 * Reads and writes the album file, and `items`/`add` read files: [worker-thread]. */
MV_API mv_status MV_CALL mv_albums_call(const char* request_json_utf8, char* out_utf8, uint32_t cap,
                                        uint32_t* needed);
/* Bumped on every change to the albums, so a chrome refreshes only when it must. 0 before the
 * first call. [any-thread][no-block] */
MV_API uint64_t MV_CALL mv_albums_generation(void);

/* [any-thread][no-block] True when the path is a clip we can open, by MAGIC
 * BYTES not extension (CLAUDE.md: "Probe by magic bytes, never extension").
 * Lets the shell decide image-vs-video without opening anything. */
MV_API mv_status MV_CALL mv_probe_is_video(mv_session_t session, const char* utf8_path,
                                           int32_t* out_is_video);


#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* MEDIAVIEWER_MEDIAVIEWER_H */
