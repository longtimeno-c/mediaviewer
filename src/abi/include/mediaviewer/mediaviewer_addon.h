/* Copyright (C) 2026 longtimeno-c
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * MediaViewer add-ons — the host function table and the add-on entry point
 * (docs/design/18-import.md "What an add-on is, technically"; docs/design/14-abi.md rules).
 *
 * An add-on is one shared library (mv_import.dll / libmv_import.dylib) that
 * exports exactly one symbol, `mv_addon_get`. The host passes a FUNCTION
 * TABLE: the add-on does not link the core and does not reach into it. Flat
 * C, POD, status codes, correlation ids. Pointers passed into a call are
 * valid for that call only unless stated otherwise; the side that allocates,
 * frees.
 *
 * The same table serves both hosts (D9): the Windows host builds it over the
 * core DLL, the Mac host over the same static core in the app.
 *
 * Nothing about a user's files crosses to a log or the network through this
 * table (rule 6): `log` must never be given a path, a name, or a hash.
 */
#ifndef MEDIAVIEWER_ADDON_H
#define MEDIAVIEWER_ADDON_H

#include <stddef.h>
#include <stdint.h>

#include "mediaviewer.h"

#if defined(_WIN32)
#  define MV_ADDON_EXPORT __declspec(dllexport)
#else
#  define MV_ADDON_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The host function table's version. An add-on's manifest declares the range
 * it supports (host_api.min .. host_api.max); outside it the add-on is not
 * loaded and the app says it needs an update. Additive changes append fields
 * and bump this; `struct_size` lets an older add-on read a newer table.
 *
 * Negotiation (Milestone H, 2026-09-26): because every version only APPENDS,
 * this host still serves every layout from MV_ADDON_HOST_API_OLDEST up. An
 * add-on loads when its range meets [OLDEST, MV_ADDON_HOST_API]; mv_addon_get
 * receives min(MV_ADDON_HOST_API, the add-on's max) and the table's host_api
 * says the same. So Import 1.0.0 (host_api 1..1) keeps loading beside the
 * AI pack (2..2) without an update.
 *
 *   1  Milestone G: io, folder model, pairing, thumbnails, scheduling.
 *   2  Milestone H: stills and video frames as pixels, moment thumbnails,
 *      family pieces (docs/design/17 "The AI pack").
 *   3  2026-10-11, docs/design/25 PRs 58-59: screens and slots (screen_post ...
 *      locations_in), and the add-on side's "mv.slots.1" interface. */
#define MV_ADDON_HOST_API 3
#define MV_ADDON_HOST_API_OLDEST 1

/* Add-on completion kinds, posted through the host's completion queue with
 * mv_completion.kind = MV_COMPLETION_ADDON. job_id is the add-on's own id,
 * payload is the add-on event below. */
#define MV_COMPLETION_ADDON 100

typedef enum mv_addon_event_kind {
  MV_ADDON_EVENT_NONE = 0,
  MV_ADDON_EVENT_SCAN_DONE = 1,      /* a source scan finished; job_id = scan id */
  MV_ADDON_EVENT_PLAN_READY = 2,     /* a plan was (re)computed */
  MV_ADDON_EVENT_JOB_PROGRESS = 3,   /* throttled to ~4 Hz while copying */
  MV_ADDON_EVENT_JOB_DONE = 4,       /* finished, failed or cancelled; see the summary */
  MV_ADDON_EVENT_VOLUME_ARRIVED = 5,
  MV_ADDON_EVENT_VOLUME_REMOVED = 6,
  MV_ADDON_EVENT_VERIFY_DONE = 7,    /* verify-a-folder finished */
  /* Find duplicates (PR 54): the scan finished (payload = job state), and
   * one trash request settled (id = job; re-read the job's summary). */
  MV_ADDON_EVENT_DUPLICATES_DONE = 8,
  MV_ADDON_EVENT_DUPLICATE_TRASHED = 9,
  /* Check library (docs/plans/check-library.md): the check finished
   * (payload = job state); the report is summary_json(job). */
  MV_ADDON_EVENT_LIBRARY_CHECKED = 10,

  /* The AI pack (docs/design/17), 20 and up so a chrome can route by kind alone. */
  MV_ADDON_EVENT_AI_STATUS = 20,     /* indexing progress / state; poll mv.ai.1 status */
  MV_ADDON_EVENT_AI_SEARCH_DONE = 21,/* id = search id; payload = result count */
  MV_ADDON_EVENT_AI_ROOTS = 22,      /* the remembered roots, a root's progress or its scan changed */
  MV_ADDON_EVENT_AI_COMPUTE = 23,    /* the compute self-test finished; payload = mv_ai_backend */
  MV_ADDON_EVENT_AI_PEOPLE = 24,     /* the people clusters changed (PR 24) */
  /* #833: the pictures to blur may have changed; re-read the set
   * (mv.ai.1 each_sensitive). Carries no count. */
  MV_ADDON_EVENT_AI_SENSITIVE = 25
} mv_addon_event_kind;

/* ---- v2: pixels for the AI pack ------------------------------------------ */

/* Frames from a video, sampled for an index (docs/design/17 "Frame sampling"): a
 * decoder instance of its own, never the playback decoder. */
typedef struct mv_addon_sampler_options {
  uint32_t struct_size;
  uint32_t min_gap_ms;      /* drop keyframes closer than this to the last kept */
  uint32_t max_gap_ms;      /* decode forward to fill a longer keyframe gap */
  uint32_t max_long_edge;   /* frames are box-scaled to fit */
  int64_t start_ms;         /* resume: first frame at or after this time */
} mv_addon_sampler_options;

typedef struct mv_addon_video_info {
  int64_t duration_ms;
  uint32_t width;           /* display size, after rotation */
  uint32_t height;
  uint32_t hdr;             /* 1 = PQ / HLG, tone-mapped to SDR before the caller sees it */
  uint32_t reserved;
} mv_addon_video_info;

#define MV_ADDON_FRAME_KEYFRAME 1u  /* a real keyframe */
#define MV_ADDON_FRAME_GRID_FILL 2u /* decoded forward to honour max_gap_ms */
#define MV_ADDON_FRAME_END 4u       /* no more frames; no pixels written */

typedef struct mv_addon_sampled_frame {
  uint32_t width;
  uint32_t height;
  int64_t pts_ms;           /* from the start of the clip */
  int64_t pts_tb;           /* the same instant in the stream time base */
  int32_t tb_num;
  int32_t tb_den;
  uint32_t flags;           /* MV_ADDON_FRAME_* */
  uint32_t reserved;
} mv_addon_sampled_frame;

typedef struct mv_addon_file_entry {
  const char* path_utf8;      /* absolute */
  const char* relative_utf8;  /* from the walk root, '/'-separated */
  const char* name_utf8;
  uint64_t size;
  int64_t mtime_unix;
} mv_addon_file_entry;

/* Return non-zero to continue the walk, zero to stop it. */
typedef int32_t(MV_CALL* mv_addon_walk_fn)(void* user, const mv_addon_file_entry* entry);

/* walk_files2's entry (2026-10-05): the same file, and what it is. */
#define MV_ADDON_FILE_CLOUD_ONLY 0x1u /* its bytes are only in the cloud (a OneDrive online-only
                                       * file, an evicted iCloud Drive file): reading it downloads it */
typedef struct mv_addon_file_entry2 {
  uint32_t struct_size;
  uint32_t flags;             /* MV_ADDON_FILE_* */
  const char* path_utf8;      /* absolute */
  const char* relative_utf8;  /* from the walk root, '/'-separated */
  const char* name_utf8;
  uint64_t size;
  int64_t mtime_unix;
} mv_addon_file_entry2;

typedef int32_t(MV_CALL* mv_addon_walk2_fn)(void* user, const mv_addon_file_entry2* entry);

typedef struct mv_addon_volume {
  char volume_id[128];
  char root_utf8[1024];
  char label_utf8[256];
  char device_key[256];
  uint64_t total_bytes;
  uint64_t free_bytes;
  uint32_t removable;
  uint32_t network;
  uint32_t read_only;
  uint32_t reserved;
} mv_addon_volume;

/* What a file says about when and on what it was taken (the host's metadata
 * read; docs/design/06). has_date = 0 means the file carried no capture time and the
 * caller falls back to the file time, labelled as such (docs/design/18 "Date source"). */
typedef struct mv_addon_capture {
  int64_t taken_unix;       /* local wall-clock time as if it were UTC */
  uint32_t has_date;
  uint32_t reserved;
  char camera_utf8[128];    /* "Canon EOS R5"; empty when absent */
} mv_addon_capture;

/* #291 (docs/design/06 "Search text", 17 "Schema 4"): what a file's tags say,
 * from the host's meta_cache.db (read once per (path, size, mtime), a bounded
 * head read on a miss). `fields_utf8` holds the search fields as shown
 * (camera, lens, made-with, software, title, caption, keywords, creator),
 * joined by U+001F, cut at a whole field to fit; the add-on folds them. */
#define MV_ADDON_TAG_HAS_DATE 0x1u
#define MV_ADDON_TAG_HAS_LOCATION 0x2u
#define MV_ADDON_TAG_AI_GENERATED 0x4u
/* #606: the file is a clip with a GPS route in its telemetry (GoPro GPMF,
 * DJI); lat / lon are its first fix. The route is route_of's. An older host
 * never sets it. */
#define MV_ADDON_TAG_HAS_ROUTE 0x8u
typedef struct mv_addon_tag_facts {
  uint32_t struct_size;     /* the caller's sizeof */
  uint32_t flags;           /* MV_ADDON_TAG_* */
  int64_t taken_unix;       /* date taken, local wall-clock read as UTC (mv_addon_capture) */
  double lat;               /* WGS 84 degrees, north positive; HAS_LOCATION */
  double lon;               /* east positive */
  char camera_utf8[128];    /* "Canon EOS R5" */
  char lens_utf8[128];
  char made_with_utf8[128]; /* "ChatGPT", "Adobe Firefly" */
  char fields_utf8[2048];
  /* #405 (appended): the rating, colour label and exposure, for Local search's
   * rating: / label: / iso: / f: / mm: / shutter: terms. A host that knows
   * them returns a struct_size covering them (MV_ADDON_TAG_FACTS_V2_SIZE);
   * an older host's struct_size stops at fields_utf8. 0 = absent for every
   * number. Never part of fields_utf8. */
  int32_t rating;           /* 1..5, -1 rejected, 0 unrated */
  int32_t iso;              /* ISO speed */
  int32_t aperture_x100;    /* f/2.8 -> 280 */
  int32_t focal_mm;         /* whole millimetres */
  int32_t shutter_den;      /* N when the exposure time is 1/N s */
  int32_t reserved;
  int64_t shutter_us;       /* the exposure time in microseconds */
  char label_utf8[64];      /* the colour label as written: "Red" */
  /* (appended 2026-11-15): a clip's or an audio file's length from its
   * container header, read in the same bounded open as the rest (no decode);
   * 0 for a still, or when the header does not say. A host that knows it
   * returns a struct_size of MV_ADDON_TAG_FACTS_V3_SIZE. */
  int64_t duration_ms;
  /* #832 (appended, Clear-out): the picture's size as shown (after a still's
   * EXIF orientation or a clip's display matrix), 0 when the head does not
   * say; whether a clip has a sound track (1) or none (0), -1 for a still or
   * when nothing says; the software or encoder that wrote the file ("Lavf60.3.100",
   * "Instagram"), empty when none. Never part of fields_utf8. A host that
   * knows them returns a struct_size of MV_ADDON_TAG_FACTS_V4_SIZE. */
  uint32_t width;
  uint32_t height;
  int32_t audio;
  uint32_t reserved2;
  char software_utf8[128];
} mv_addon_tag_facts;
/* The size before #405's fields: what an older host or add-on passes. */
#define MV_ADDON_TAG_FACTS_V1_SIZE ((uint32_t)offsetof(mv_addon_tag_facts, rating))
#define MV_ADDON_TAG_FACTS_V2_SIZE ((uint32_t)offsetof(mv_addon_tag_facts, duration_ms))
#define MV_ADDON_TAG_FACTS_V3_SIZE ((uint32_t)offsetof(mv_addon_tag_facts, width))
#define MV_ADDON_TAG_FACTS_V4_SIZE ((uint32_t)sizeof(mv_addon_tag_facts))

/* A face the camera marked in a still's metadata (host face_hints). */
typedef struct mv_addon_face_hint {
  float x, y, w, h;   /* 0..1 of the picture as shown; x, y the top-left corner */
  float yaw_deg;      /* the head's turn as the camera wrote it (Apple's AngleInfoYaw), degrees; NaN when absent */
} mv_addon_face_hint;

/* #297 (Enhance, slice 4): a file's sound at full quality, and a new file
 * beside it with sound the add-on made (sound_open ... sound_write_close). */
typedef struct mv_addon_sound_info {
  uint32_t struct_size;     /* the caller's sizeof */
  uint32_t channels;        /* in what sound_read returns, interleaved */
  uint32_t sample_rate;     /* as asked */
  uint32_t source_rate;     /* the stream's own */
  uint32_t source_channels;
  uint32_t has_picture;     /* 1: a clip, a picture besides its sound */
  int64_t duration_ms;
} mv_addon_sound_info;

/* #297 (Enhance, slice 5): a clip's picture frame by frame, and a new clip
 * from new frames (frames_open ... clip_write_close). */
typedef struct mv_addon_frames_info {
  uint32_t struct_size;     /* the caller's sizeof */
  uint32_t width;           /* coded size: what frames_read returns */
  uint32_t height;
  uint32_t rotation;        /* clockwise display rotation, carried to a new clip */
  uint32_t hdr;             /* 1 = PQ / HLG */
  uint32_t reserved;
  double fps;
  int64_t duration_ms;
  int64_t frame_count;      /* an estimate */
} mv_addon_frames_info;

typedef struct mv_addon_clip_out {
  uint32_t struct_size;     /* the caller's sizeof */
  uint32_t width;           /* even, 16..8192 */
  uint32_t height;
  uint32_t sound_rate;      /* 0: the source's own sound is copied; else new sound (clip_write_sound) */
  uint32_t sound_channels;
  uint32_t reserved;
  const char* suffix_ascii; /* [a-z0-9_-]{1,32} */
} mv_addon_clip_out;

/* #297 (Enhance, slice 3): a photo at full resolution, and a new photo. */
typedef struct mv_addon_still_info {
  uint32_t struct_size;     /* the caller's sizeof */
  uint32_t width;           /* upright: what still_pixels returns */
  uint32_t height;
  uint32_t reserved;
} mv_addon_still_info;

/* Enhance's merge tools (docs/design/29 "Merge"): a still as a merge reads it
 * (still_open_as_shot), and one new photo made from several (still_write_merged). */
#define MV_ADDON_STILL_SCENE_LINEAR 1u /* a RAW's linear develop, no auto-brightening, 16 bits a sample */
typedef struct mv_addon_merge_out {
  uint32_t struct_size;       /* the caller's sizeof */
  uint32_t width;
  uint32_t height;
  uint32_t channels;          /* 3: RGB, a JPEG; 4: RGBA, a PNG (a panorama's full canvas, transparent edges) */
  uint32_t stride;            /* bytes a row, >= width * channels */
  uint32_t source_count;      /* 2..256 */
  const uint8_t* pixels;      /* 8-bit sRGB */
  /* Absolute paths or "photos:" keys. The first is the one whose metadata the
   * new photo carries (capture time, camera, lens, location) and beside which
   * it is written; every one is named in its XMP (xmpMM:Ingredients, by file
   * name only, never a folder). */
  const char* const* sources_utf8;
  const char* suffix_ascii;   /* [a-z0-9_-]{1,32}: "<stem>-<suffix>.jpg" */
  const char* kind_ascii;     /* "hdr" | "panorama" | "focus": the XMP's mvmerge:Kind */
} mv_addon_merge_out;

/* #406 (docs/design/17 "Cues"): a clip's own text, one cue at a time, in start
 * order: a chapter title or a text subtitle line (mov_text, SubRip, ASS,
 * WebVTT), markup removed. Bitmap subtitles are never sent. */
#define MV_ADDON_CUE_CHAPTER 1u
#define MV_ADDON_CUE_SUBTITLE 2u
typedef struct mv_addon_cue {
  uint32_t struct_size;
  uint32_t kind;            /* MV_ADDON_CUE_* */
  int64_t start_ms;         /* on the player's timeline */
  int64_t end_ms;
  const char* text_utf8;    /* valid during the call */
} mv_addon_cue;
/* Return 0 to stop the read (read_cues then returns MV_ERR_CANCELLED). */
typedef int32_t(MV_CALL* mv_addon_cue_fn)(void* user, const mv_addon_cue* cue);

/* #354 (docs/plans/document-search.md §2): a document's text, a paragraph at a
 * time in reading order, with the page (0-based) it starts on and the
 * document's page count. */
typedef struct mv_addon_doc_text {
  uint32_t struct_size;
  uint32_t page;
  uint32_t page_count;
  uint32_t reserved;
  const char* text_utf8;    /* valid during the call */
} mv_addon_doc_text;
/* Return 0 to stop the read (document_text then returns MV_ERR_CANCELLED). */
typedef int32_t(MV_CALL* mv_addon_doc_text_fn)(void* user, const mv_addon_doc_text* text);

#define MV_ADDON_COPY_MAX_TARGETS 4

typedef enum mv_addon_copy_outcome {
  MV_COPY_VERIFIED = 0,
  MV_COPY_WRITTEN_UNVERIFIED = 1,
  MV_COPY_NAME_TAKEN = 2,
  MV_COPY_WRITE_FAILED = 3,
  MV_COPY_VERIFY_FAILED = 4,
  MV_COPY_CANCELLED = 5
} mv_addon_copy_outcome;

/* One read of `source_utf8`, written and verified to every target
 * (io/verified_copy.h). Targets are final paths in existing directories and
 * are never overwritten. */
typedef struct mv_addon_copy_request {
  const char* source_utf8;
  const char* const* targets_utf8;
  uint32_t target_count;          /* 1 .. MV_ADDON_COPY_MAX_TARGETS */
  uint32_t read_back;             /* 1 = full uncached read-back; 0 = hash-on-read only */
  uint32_t retries;               /* docs/design/18: 1 */
  uint32_t reserved;
  /* Polled between buffers; non-zero cancels and leaves no temporary. */
  int32_t(MV_CALL* is_cancelled)(void* user);
  /* Bytes just read from the source (the ETA's input). May be NULL. */
  void(MV_CALL* on_progress)(void* user, uint64_t delta_bytes);
  /* Between buffers: blocks while the viewer needs the CPU / disk. May be NULL. */
  void(MV_CALL* yield)(void* user);
  void* user;
  /* Fault injection, honoured only by a host built with MV_ADDON_TEST_HOOKS
   * (tests and the PR 16 verify rig). fault_times = 0 disables it. */
  int32_t fault_target;
  uint32_t fault_times;
  uint64_t fault_offset;
} mv_addon_copy_request;

typedef struct mv_addon_copy_result {
  uint8_t source_hash[32];  /* BLAKE3-256 of the bytes read */
  uint64_t bytes;
  uint32_t source_unstable; /* the source read differently on the retry */
  uint32_t target_count;
  uint32_t outcome[MV_ADDON_COPY_MAX_TARGETS]; /* mv_addon_copy_outcome */
  uint32_t retried[MV_ADDON_COPY_MAX_TARGETS];
} mv_addon_copy_result;

typedef struct mv_addon_event {
  uint32_t kind;     /* mv_addon_event_kind */
  uint32_t status;   /* mv_status */
  uint64_t id;       /* scan / job id */
  int64_t payload;   /* kind-specific scalar. Never a pointer. */
} mv_addon_event;

/* ---- v3: screens and slots (2026-10-11, docs/design/25 §7, §10; PRs 58-59) ------
 *
 * An add-on adds to pages the app already has (an info-pane section, a search
 * provider, command-bar / path-bar / context-menu / status items, gallery tile
 * badges) and opens screens of its own (a window, a docked pane, a sheet).
 * What it contributes is in its manifest and is resolved ONCE, at load, off
 * the UI thread, into tables the chromes read. The host asks the add-on for
 * content through the "mv.slots.1" interface below, always on ONE worker
 * thread the host keeps for that add-on (never the UI, render or decode
 * threads); the add-on answers through the v3 rows of mv_host_api, from any
 * thread. Every request carries a generation: a newer request of the same
 * kind supersedes a queued one, and an answer for a generation that is no
 * longer current is dropped by the host (is_stale lets the add-on stop early).
 *
 * A screen is a VIEW TREE in JSON (docs/design/25 §10): node types stack, grid,
 * scroll, split, text, image, thumbnail, thumbnail_grid, list, table, button,
 * toggle, choice, slider, number, text_field, progress, separator, surface.
 * The host checks every tree and diff whole (src/addon/screen.h) and refuses
 * one that is not valid; every control and picture must carry a "label"
 * (VoiceOver / Narrator). A script add-on (PR 57) fills the same slots
 * through the same calls. */

/* Colours are 0xRRGGBBAA, from the host's theme (docs/design/25 §8 tokens). */
typedef struct mv_slot_theme {
  uint32_t canvas;
  uint32_t surface;
  uint32_t title;
  uint32_t body;
  uint32_t disabled;
  uint32_t hairline;
  uint32_t accent;
  uint32_t dark;            /* 1 when the chrome is dark */
} mv_slot_theme;

/* mv_addon_location.has is a set of bits (#606). Bit 0 alone was all an older
 * host sent, so `has != 0` still means "has coordinates":
 *   MV_ADDON_LOCATION_HAS          the file carries coordinates (lat / lon)
 *   MV_ADDON_LOCATION_ROUTE        it is a clip whose coordinates are the first
 *                                  fix of a GPS route in its telemetry (GoPro,
 *                                  DJI); route_of gives the route (locations_in,
 *                                  location_of)
 *   MV_ADDON_LOCATION_ROUTE_POINT  a point along the route of the asset the
 *                                  previous row named, under the same path
 *                                  (locations_of_index, from the index's
 *                                  tracks); HAS is set too, so a reader that
 *                                  only knows bit 0 takes it as one more
 *                                  position of that path */
#define MV_ADDON_LOCATION_HAS 0x1u
#define MV_ADDON_LOCATION_ROUTE 0x2u
#define MV_ADDON_LOCATION_ROUTE_POINT 0x4u

typedef struct mv_addon_location {
  uint32_t has;             /* 0: the file carries no coordinates; MV_ADDON_LOCATION_* */
  uint32_t has_altitude;
  double lat;               /* degrees, north positive */
  double lon;               /* degrees, east positive */
  double altitude_m;
} mv_addon_location;

typedef struct mv_addon_location_entry {
  const char* path_utf8;
  mv_addon_location location;
} mv_addon_location_entry;
/* Return non-zero to continue, zero to stop. */
typedef int32_t(MV_CALL* mv_addon_location_fn)(void* user, const mv_addon_location_entry* entry);

/* #606: one point of a clip's GPS route (route_of), WGS 84 degrees. */
typedef struct mv_addon_route_point {
  double lat;               /* north positive */
  double lon;               /* east positive */
} mv_addon_route_point;
/* One path (place_matches). NULL `path_utf8`: nothing new yet, still wanted?
 * Return non-zero to continue, zero to stop. */
typedef int32_t(MV_CALL* mv_addon_path_fn)(void* user, const char* path_utf8);

/* One place label (place_labels): `index` into the points asked about; `label_utf8`
 * "Sintra, Lisbon, Portugal", or "" for a point with none. Non-zero to continue. */
typedef int32_t(MV_CALL* mv_addon_label_fn)(void* user, uint32_t index, const char* label_utf8);

/* Asks for an info-pane section's tree for the file on screen. */
typedef struct mv_slot_info_request {
  uint32_t struct_size;
  uint32_t reserved;
  uint64_t generation;
  const char* section_id;       /* the manifest's info_sections[].id */
  const char* path_utf8;        /* the file on screen */
  mv_addon_location location;   /* parsed from location_text; has = 0 when none */
  const char* location_text;    /* the host's own "48.85837° N, 2.29448° E", or "" */
  mv_slot_theme theme;
  float width_pt;               /* the pane's content width */
  float scale;                  /* backing scale: a surface is width_pt * scale pixels wide */
} mv_slot_info_request;

#define MV_SLOT_SCOPE_FILES 1u  /* file search (Ctrl/Cmd+F, the base app) */
#define MV_SLOT_SCOPE_LOCAL 2u  /* Local search (the AI panel) */

typedef struct mv_slot_search_request {
  uint32_t struct_size;
  uint32_t scope;               /* MV_SLOT_SCOPE_* */
  uint64_t generation;
  const char* provider_id;
  const char* query_utf8;       /* as typed, minus a matched prefix ("place:") */
  const char* folded_utf8;      /* lowercase, diacritics dropped */
  const char* folder_utf8;      /* the folder on screen ("" for Local search over the index) */
} mv_slot_search_request;

typedef struct mv_slot_search_row {
  const char* path_utf8;        /* absolute */
  const char* why_utf8;         /* "Portugal": shown with the result; may be "" */
} mv_slot_search_row;

#define MV_SLOT_PLACE_INFO 0u
#define MV_SLOT_PLACE_WINDOW 1u
#define MV_SLOT_PLACE_PANE 2u
#define MV_SLOT_PLACE_SHEET 3u
/* Contribution API 8: on the add-on's own page in Settings -> Add-ons, opened
 * while that page shows (never by screen_show: MV_ERR_INVALID_ARG). */
#define MV_SLOT_PLACE_SETTINGS 4u
/* Contribution API 12 (docs/plans/edit-refresh.md S5): docked in the Edit
 * workspace's Enhance tab, opened only by the Edit workspace with a command
 * (mv_slots_screen_command); never by screen_show (MV_ERR_INVALID_ARG) or an item. */
#define MV_SLOT_PLACE_EDIT 5u

/* A window, pane, sheet, settings page or docked Edit screen of the add-on's
 * opened (manifest screens[]). */
typedef struct mv_slot_screen_request {
  uint32_t struct_size;
  uint32_t place;               /* MV_SLOT_PLACE_* */
  uint64_t generation;
  const char* screen_id;
  const char* path_utf8;        /* the file on screen when it opened, or "" */
  mv_slot_theme theme;
  float width_pt;
  float height_pt;
  float scale;
  uint32_t reserved;
} mv_slot_screen_request;

/* Badges for a folder the gallery shows: the add-on posts badges_post once per
 * badge for the whole folder. Never asked per tile. */
typedef struct mv_slot_badges_request {
  uint32_t struct_size;
  uint32_t reserved;
  uint64_t generation;
  const char* folder_utf8;
} mv_slot_badges_request;

#define MV_SLOT_EVENT_CLICK 1u     /* button */
#define MV_SLOT_EVENT_CHANGE 2u    /* toggle, choice, slider, number, text_field: value */
#define MV_SLOT_EVENT_SUBMIT 3u    /* text_field Return: value */
#define MV_SLOT_EVENT_SELECT 4u    /* list, table, thumbnail_grid: a JSON array of ids / paths */
#define MV_SLOT_EVENT_ACTIVATE 5u  /* Return / double-click on one row: a JSON string */
#define MV_SLOT_EVENT_OPEN 7u      /* reserved: opening is screen_open */
#define MV_SLOT_EVENT_CLOSE 8u     /* the person closed the window / pane / sheet */
#define MV_SLOT_EVENT_COMMAND 9u   /* a bar / path / context / status item: node_id = item id,
                                    * value = a JSON array of the paths it targets */
/* A `surface` with "interactive": true (2026-10-12): the pointer over it. A
 * trackpad pinch or a mouse wheel zooms; a trackpad two-finger scroll is left
 * to the pane. The chrome may scale / move the current pixels until new ones
 * arrive; none of it presents the canvas. Coordinates are in the surface,
 * 0..1 from its top-left. */
#define MV_SLOT_EVENT_ZOOM 10u     /* {"scale": factor (0.05..20, >1 in), "x", "y": the anchor} */
#define MV_SLOT_EVENT_PAN 11u      /* {"dx", "dy"}: the drag, in surface widths / heights (-10..10) */
#define MV_SLOT_EVENT_DOUBLE 12u   /* {"x", "y"}: a double-click */
/* 0.33 (#452): the button of a notice the add-on posted (notice_post) was
 * clicked in the system notification: screen_id = the notice's screen,
 * node_id = its action_id, value_json = the notice id as a JSON string. Not
 * checked against a tree (the window may be closed). */
#define MV_SLOT_EVENT_NOTICE 13u
/* #601: a single click on an "interactive" surface (no drag, not the first
 * click of a double-click where the chrome can tell): {"x", "y"}, 0..1 from
 * its top-left, as MV_SLOT_EVENT_DOUBLE. An add-on that does not use it
 * ignores it. */
#define MV_SLOT_EVENT_TAP 14u
/* 0.38 (contribution API 12, docs/plans/places-world-map.md): a surface with
 * "fill" was laid out at a new size: {"width", "height"} in points (1..20000)
 * and "scale", the backing scale (0.5..8). Sent once at first layout and again
 * when a resize settles (a live resize ended; never per frame of a drag). The
 * add-on draws for that size, at a scale it lowers to keep each side within
 * 4096 px. */
#define MV_SLOT_EVENT_RESIZE 15u
/* 0.40 (docs/plans/driftwire-menu-and-tunnel.md slice 1): a row of the add-on's
 * kept menu (host table keep_menu) was picked in the menu-bar item / tray
 * icon's menu: screen_id = the kept screen, node_id = the row's id,
 * value_json = a toggle's new value (true / false), a files row's chosen
 * paths (a JSON array of strings), or null for a button. Not checked against
 * a tree (the window may be closed). */
#define MV_SLOT_EVENT_MENU 16u

/* 0.33 (#452): a system notification an add-on asks for (notice_post). The
 * host shows it unless the screen it is about is the window in front of an
 * active app; clicking it opens that screen and brings it forward. Text is
 * the add-on's, and it is shown on a lock screen: never a path, a file name
 * or a secret (rule 6). */
typedef struct mv_addon_notice {
  uint32_t struct_size;
  uint32_t reserved;
  const char* screen_id;     /* the add-on's screen a click opens */
  const char* title_utf8;    /* <= 120 bytes */
  const char* body_utf8;     /* <= 400 bytes */
  const char* action_id;     /* one button (MV_SLOT_EVENT_NOTICE), or NULL / "" for none */
  const char* action_label;  /* its label, <= 40 bytes */
} mv_addon_notice;

typedef struct mv_slot_event {
  uint32_t struct_size;
  uint32_t kind;                /* MV_SLOT_EVENT_* */
  uint64_t generation;          /* the screen's (0 for an item) */
  const char* screen_id;        /* "" for an item */
  const char* node_id;
  const char* value_json;       /* checked against the tree; "" for a click */
} mv_slot_event;

/* The add-on side: query(addon, MV_SLOTS_INTERFACE) returns this when the
 * manifest contributes screens or slots. Every call runs on the host's worker
 * for this add-on, one at a time; it may take as long as it needs (a slow
 * provider never delays typing: the chrome does not wait for it). NULL entries
 * mean "nothing of that kind". */
#define MV_SLOTS_INTERFACE "mv.slots.1"
typedef struct mv_addon_slots {
  uint32_t struct_size;
  uint32_t reserved;
  mv_status(MV_CALL* info_section)(void* addon, const mv_slot_info_request* request);
  mv_status(MV_CALL* search)(void* addon, const mv_slot_search_request* request);
  mv_status(MV_CALL* screen_open)(void* addon, const mv_slot_screen_request* request);
  mv_status(MV_CALL* badges)(void* addon, const mv_slot_badges_request* request);
  void(MV_CALL* event)(void* addon, const mv_slot_event* event);
} mv_addon_slots;

/* One add-on asking another (mv_host_api.addon_request, docs/design/18). */
typedef void(MV_CALL* mv_addon_reply_fn)(void* user, const char* json_utf8);
#define MV_REQUEST_INTERFACE "mv.request.1"
typedef struct mv_addon_request_api {
  uint32_t struct_size;
  uint32_t reserved;
  /* On the add-on's slot worker. `caller_id` is the asking add-on's id, from
   * the host, so an add-on can answer only those it knows. `reply` once, with
   * the answer's JSON, before returning MV_OK. */
  mv_status(MV_CALL* handle)(void* addon, const char* caller_id, const char* method, const char* request_json,
                             mv_addon_reply_fn reply, void* user);
} mv_addon_request_api;

/* The answer to the host's place_labels (2026-11-10), its own interface so no
 * add-on that fills mv.slots.1 has to change. The label the Info pane would
 * show at a GPS point, "" for none. On the add-on's slot worker. `*needed` is
 * the bytes including the NUL; MV_ERR_INVALID_ARG when `capacity` is less.
 * MV_ERR_NOT_FOUND: no place database. */
#define MV_PLACE_LABELS_INTERFACE "mv.place_labels.1"
typedef struct mv_addon_place_labels {
  uint32_t struct_size;
  uint32_t reserved;
  mv_status(MV_CALL* place_label)(void* addon, double lat, double lon, char* out_utf8, uint32_t capacity,
                                  uint32_t* needed);
} mv_addon_place_labels;

typedef struct mv_host_api {
  uint32_t struct_size;
  uint32_t host_api;          /* MV_ADDON_HOST_API of the host */
  void* host;                 /* opaque; the first argument of every call */

  /* ---- io (worker threads only) ---------------------------------------- */
  mv_status(MV_CALL* walk_files)(void* host, const char* root_utf8, int32_t max_depth,
                                 mv_addon_walk_fn visit, void* user);
  /* MV_ERR_NOT_FOUND when nothing is at the path (2026-11-14); MV_ERR_IO for
   * any other failure (refused, a share that did not answer). */
  mv_status(MV_CALL* stat_file)(void* host, const char* path_utf8, uint64_t* out_size,
                                int64_t* out_mtime_unix, uint32_t* out_is_directory);
  mv_status(MV_CALL* make_directories)(void* host, const char* dir_utf8);
  mv_status(MV_CALL* remove_file)(void* host, const char* path_utf8);
  /* uncached = 1 reads from the device (verify-a-folder, read-back). */
  mv_status(MV_CALL* hash_file)(void* host, const char* path_utf8, uint32_t uncached,
                                int32_t(MV_CALL* is_cancelled)(void* user),
                                void(MV_CALL* yield)(void* user), void* user,
                                uint8_t out_hash[32]);
  mv_status(MV_CALL* copy_verified)(void* host, const mv_addon_copy_request* request,
                                    mv_addon_copy_result* out_result);
  /* Creates `path_utf8` with `bytes` and flushes it; fails if anything is
   * already there (the add-on's own reports; never a user's file). */
  mv_status(MV_CALL* write_new_file)(void* host, const char* path_utf8, const void* bytes,
                                     uint64_t length);
  mv_status(MV_CALL* volume_of)(void* host, const char* path_utf8, mv_addon_volume* out);
  mv_status(MV_CALL* list_volumes)(void* host, mv_addon_volume* out, uint32_t capacity,
                                   uint32_t* out_count);
  mv_status(MV_CALL* eject_volume)(void* host, const char* root_utf8);
  /* Calls `on_volume` (on the host's watcher thread; must not block) when a
   * volume mounts (event 0) or goes away (event 1). NULL stops watching. One
   * watcher per add-on. */
  mv_status(MV_CALL* watch_volumes)(void* host,
                                    void(MV_CALL* on_volume)(void* user, uint32_t event,
                                                             const char* root_utf8),
                                    void* user);

  /* ---- the folder model, metadata, pairing, thumbnails ------------------ */
  mv_status(MV_CALL* capture_info)(void* host, const char* path_utf8, mv_addon_capture* out);
  /* The viewer's own pairing (io/pairing.h, PR 7): for each name, the index
   * of its partner (UINT32_MAX when unpaired) and the pair kind (0 none,
   * 1 RAW+JPEG, 2 Live Photo). Names are one directory's file names. */
  mv_status(MV_CALL* pair_names)(void* host, const char* const* names_utf8, uint32_t count,
                                 uint32_t* out_partner, uint32_t* out_kind);
  /* The viewer's JPEG-512 thumbnail for a file (cache hit or made now, on
   * the calling worker). Writes the thumbnail's path. */
  mv_status(MV_CALL* thumbnail_path)(void* host, const char* path_utf8, char* out_utf8,
                                     uint32_t capacity);

  /* ---- scheduling ------------------------------------------------------- */
  /* Non-zero while the present loop is busy (panning, playing, loading): a
   * background import waits between buffers (docs/design/18 "Priority"). */
  int32_t(MV_CALL* should_yield)(void* host);
  /* Posts to the host's completion queue; the host's chrome drains it. Any
   * thread; never blocks. */
  void(MV_CALL* post_event)(void* host, const mv_addon_event* event);
  uint64_t(MV_CALL* next_correlation_id)(void* host);

  /* ---- places ----------------------------------------------------------- */
  /* The add-on's per-user data folder (import.db lives here), created. */
  mv_status(MV_CALL* data_dir)(void* host, char* out_utf8, uint32_t capacity);
  /* The user's default photo folder: Pictures\MediaViewer / ~/Pictures/MediaViewer. */
  mv_status(MV_CALL* default_library_dir)(void* host, char* out_utf8, uint32_t capacity);

  /* Never a path, a file name, or a hash (rule 6). level: 0 info, 1 warn, 2 error. */
  void(MV_CALL* log)(void* host, int32_t level, const char* message_ascii);

  /* ---- v2 (Milestone H): pixels. Worker threads only; every call may read
   * and decode for tens of milliseconds. Pixels are 8-bit sRGB RGB, tightly
   * packed (stride = width * 3). A buffer too small returns
   * MV_ERR_INVALID_ARG with the size written, so the caller can grow it. -- */

  /* A still at first-pixel quality: the embedded RAW preview or a DCT-scaled
   * JPEG, never a full RAW develop (docs/design/17 step 6). Colour-managed to sRGB,
   * EXIF-oriented, long edge <= max_long_edge. */
  mv_status(MV_CALL* decode_still_rgb)(void* host, const char* path_utf8, uint32_t max_long_edge,
                                       uint8_t* out_rgb, uint64_t cap, uint32_t* out_width,
                                       uint32_t* out_height);
  /* The sampler: keyframes, min/max gaps, rotation, the SDR tone-map for
   * PQ/HLG (docs/design/17 steps 1, 2 and 4). `out_sampler` is closed with
   * sampler_close on the thread that uses it. */
  mv_status(MV_CALL* sampler_open)(void* host, const char* path_utf8,
                                   const mv_addon_sampler_options* options,
                                   mv_addon_video_info* out_info, void** out_sampler);
  /* The next sampled frame. MV_OK with MV_ADDON_FRAME_END at the end. */
  mv_status(MV_CALL* sampler_next)(void* host, void* sampler, uint8_t* out_rgb, uint64_t cap,
                                   mv_addon_sampled_frame* out_frame);
  void(MV_CALL* sampler_close)(void* host, void* sampler);
  /* The frame shown at `pts_ms` (decoded forward from the keyframe before
   * it), for "find similar" on a paused frame that was never sampled. For a
   * document (PDF, DOCX; #354) `pts_ms` is a 0-based page index and the page
   * is drawn by the viewer's own renderer: a document result's tile. */
  mv_status(MV_CALL* video_frame_rgb)(void* host, const char* path_utf8, int64_t pts_ms,
                                      uint32_t max_long_edge, uint8_t* out_rgb, uint64_t cap,
                                      uint32_t* out_width, uint32_t* out_height);
  /* A result tile for a moment inside a clip, in the viewer's own JPEG-512
   * cache (keyed by the file and the moment): `rgb` may be NULL to look one
   * up, else it is encoded and stored. Writes the JPEG's path. MV_ERR_IO on a
   * lookup miss. */
  mv_status(MV_CALL* moment_thumbnail)(void* host, const char* path_utf8, int64_t pts_ms,
                                       const uint8_t* rgb, uint32_t width, uint32_t height,
                                       char* out_utf8, uint32_t capacity);
  /* The version folder of an installed, verified piece of this add-on's
   * family ("ai-faces", "ai-cuda"; docs/design/17 per-piece Install/Remove).
   * MV_ERR_IO when the piece is not installed; MV_ERR_CORRUPT when it fails
   * verification (its files are never handed out). */
  mv_status(MV_CALL* piece_dir)(void* host, const char* piece_id, char* out_utf8,
                                uint32_t capacity);

  /* A clip's soundtrack for the audio index (sounds and speech, docs/design/17
   * "Audio", 2026-09-27): mono float PCM at `sample_rate`, from `start_ms`,
   * its own decoder (never the player's). MV_ERR_UNSUPPORTED_FORMAT: the file
   * has no audio. `out_duration_ms` may be NULL. */
  mv_status(MV_CALL* audio_open)(void* host, const char* path_utf8, uint32_t sample_rate,
                                 int64_t start_ms, int64_t* out_duration_ms, void** out_audio);
  /* Up to `max_samples` more samples into `out`; `*out_count` 0 is the end.
   * `*out_start_ms` is the first sample's time on the player's timeline. */
  mv_status(MV_CALL* audio_read)(void* host, void* audio, float* out, uint32_t max_samples,
                                 uint32_t* out_count, int64_t* out_start_ms);
  void(MV_CALL* audio_close)(void* host, void* audio);

  /* ---- sharing an index (2026-09-28, docs/design/17 "Sharing an index") ---------- */
  /* The JPEG-512 the viewer's cache already holds for a file (pts_ms < 0) or
   * for one of its moments, as bytes. Never makes one: MV_ERR_IO on a miss.
   * A short buffer returns MV_ERR_INVALID_ARG with *out_size set. */
  mv_status(MV_CALL* thumbnail_jpeg)(void* host, const char* path_utf8, int64_t pts_ms,
                                     uint8_t* out, uint64_t cap, uint64_t* out_size);
  /* Stores a JPEG-512 made on another machine under this machine's stamp of
   * the file (it must exist). The bytes are untrusted: the host decodes them
   * and refuses anything but a JPEG whose long edge is at most 512. */
  mv_status(MV_CALL* thumbnail_store_jpeg)(void* host, const char* path_utf8, int64_t pts_ms,
                                           const uint8_t* jpeg, uint64_t size);

  /* ---- the Recycle Bin / Trash (2026-10-03, PR 54 find duplicates) -------- */
  /* [worker-thread] Moves one file to the Recycle Bin (Windows) or the Trash
   * (macOS). Never a permanent delete: where the location has no bin (a
   * network share, some removable drives, the bin turned off) nothing is
   * removed and *out_refused is set to 1. Appended, so an add-on reads it
   * only when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* recycle_file)(void* host, const char* path_utf8, uint32_t* out_refused);

  /* ---- cloud files (2026-10-05, docs/plans/document-search.md slice 0) ------- */
  /* [worker-thread] walk_files, with the files only a cloud provider has
   * (OneDrive online-only, evicted iCloud Drive) listed too and flagged
   * MV_ADDON_FILE_CLOUD_ONLY. walk_files leaves those out: everything it lists
   * can be read without the network. MV_ERR_IO after files were visited
   * means the listing is partial (a share dropped mid-walk): what was visited
   * is real, and what was not may still exist. Appended: read it only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* walk_files2)(void* host, const char* root_utf8, int32_t max_depth,
                                  mv_addon_walk2_fn visit, void* user);

  /* ---- settings (2026-10-11, docs/design/25 "Settings page") ------------- */
  /* [any-thread] This add-on's value for `key_utf8` on its own settings page,
   * as JSON text: true / false, a number, or a string. The page's default
   * when the person has not changed it. MV_ERR_IO when the add-on's page has
   * no such key. A short buffer returns MV_ERR_INVALID_ARG with *out_size
   * (bytes including the NUL) set. Appended: read it only when `struct_size`
   * covers it and the pointer is non-NULL. (PR 56.) */
  mv_status(MV_CALL* settings_get)(void* host, const char* key_utf8, char* out_utf8,
                                   uint32_t capacity, uint32_t* out_size);

  /* ---- v3: screens and slots (2026-10-11, docs/design/25 PRs 58-59) -------
   * [any-thread][no-block] unless noted. A call for a generation that is no
   * longer current returns MV_ERR_CANCELLED and changes nothing. A tree or
   * diff the vocabulary refuses returns MV_ERR_INVALID_ARG and the screen
   * keeps what it had; the host logs why (never a path). Read these only when
   * the table's host_api is 3 or more. */

  /* A whole view tree for one of the add-on's screens or info sections. */
  mv_status(MV_CALL* screen_post)(void* host, const char* screen_id, uint64_t generation,
                                  const char* tree_json);
  /* A diff against the tree last posted for `screen_id` (screen.h). */
  mv_status(MV_CALL* screen_diff)(void* host, const char* screen_id, uint64_t generation,
                                  const char* diff_json);
  /* Pixels for a `surface` node: 8-bit BGRA, premultiplied, sRGB. Copied. At
   * most 4096 x 4096. */
  mv_status(MV_CALL* surface_post)(void* host, const char* screen_id, const char* surface_id,
                                   uint64_t generation, const uint8_t* bgra, uint32_t width,
                                   uint32_t height, uint32_t stride);
  /* Rows for a search request; `done` = 1 on the last batch (the chrome stops
   * saying "searching"). Rows of a stale generation are dropped. */
  mv_status(MV_CALL* search_post)(void* host, const char* provider_id, uint64_t generation,
                                  const mv_slot_search_row* rows, uint32_t count, uint32_t done);
  /* "Still reading tags: done of total", while a provider works. */
  void(MV_CALL* search_progress)(void* host, const char* provider_id, uint64_t generation,
                                 uint32_t done, uint32_t total);
  /* Non-zero when no request of that generation is current any more. */
  int32_t(MV_CALL* is_stale)(void* host, uint64_t generation);
  /* The files in the folder of `generation` (a badges request) that carry
   * `badge_id`. replace = 1 replaces the badge's set, 0 adds to it. A table
   * the gallery reads: the add-on is never asked per tile. */
  mv_status(MV_CALL* badges_post)(void* host, const char* badge_id, uint64_t generation,
                                  const char* const* paths_utf8, uint32_t count, uint32_t replace);
  /* A status item's text ("" hides it until the next post). */
  mv_status(MV_CALL* status_post)(void* host, const char* item_id, const char* text_utf8);
  /* Opens (show = 1) or closes (0) one of the add-on's window / pane / sheet
   * screens, as the person could from an item. Opening calls screen_open. */
  mv_status(MV_CALL* screen_show)(void* host, const char* screen_id, uint32_t show);
  /* [worker-thread] A file's coordinates, from the host's metadata read
   * (cached by path + size + mtime). MV_OK with has = 0 when it has none. */
  mv_status(MV_CALL* location_of)(void* host, const char* path_utf8, mv_addon_location* out);
  /* [worker-thread] Every file in `folder_utf8` (not recursive) with its
   * coordinates, read at background priority (it waits while the viewer
   * presents) and cached as location_of, so a second pass reads nothing.
   * `generation` is the search or badges request it serves: when it goes
   * stale the walk stops with MV_ERR_CANCELLED. */
  mv_status(MV_CALL* locations_in)(void* host, const char* folder_utf8, uint64_t generation,
                                   mv_addon_location_fn visit, void* user);
  /* ---- tags (#291, docs/plans/metadata-search-and-place.md slice 4) ----------- */
  /* [worker-thread] A file's tag facts (mv_addon_tag_facts above), from the
   * host's meta_cache.db: a folder the viewer has shown costs no read.
   * MV_ERR_IO when the file cannot be read. Appended: read it only when
   * `struct_size` covers it and the pointer is non-NULL. It is the last row,
   * after PR 56's settings_get and #348's v3 rows (docs/design/14); host API
   * not bumped. */
  mv_status(MV_CALL* tag_facts)(void* host, const char* path_utf8, mv_addon_tag_facts* out);
  /* ---- cues (#406, docs/design/17 "Cues") ------------------------------------ */
  /* [worker-thread] A clip's chapter titles and text subtitle cues (mv_addon_cue
   * above), in start order, from `start_ms` (a resume: nothing starting earlier)
   * to `max_ms`, at most `max_cues`. A file with neither returns MV_OK at once,
   * having read only its header. MV_ERR_IO when it cannot be opened;
   * MV_ERR_CANCELLED when `visit` returned 0. Appended after tag_facts: read it
   * only when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* read_cues)(void* host, const char* path_utf8, int64_t start_ms, int64_t max_ms,
                                uint32_t max_cues, mv_addon_cue_fn visit, void* user);
  /* ---- the index's coordinates (#398, docs/design/17 "Places over the index") -- */
  /* [worker-thread] Every asset of the Local search index (the AI pack's
   * index.db, schema 4's lat / lon) that has coordinates, as locations_in
   * visits a folder's: `path_utf8` is the index's own key for the asset (a
   * file path, or "photos:<id>" for the Mac Photos library), `location.has`
   * is 1, no altitude. Served from what the index already holds: no file and
   * no file's metadata is read, and the index is locked for one batch's
   * SELECT at a time, never across `visit`. `generation` is the search
   * request it serves: when it goes stale, or the add-on is being removed,
   * the walk stops with MV_ERR_CANCELLED. `visit` returning 0 stops it with
   * MV_OK, as locations_in. MV_ERR_NOT_FOUND when no index is attached (the
   * AI pack is not loaded), or it went during the walk (what was visited
   * stands). Appended after read_cues: read it only when `struct_size`
   * covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* locations_of_index)(void* host, uint64_t generation, mv_addon_location_fn visit,
                                         void* user);
  /* ---- place terms (#441, docs/design/17 "Places over the index") ---------- */
  /* [worker-thread] Which assets of the Local search index are in the place
   * `place_utf8` names ("portugal", the text after place: / in:), as the
   * loaded add-on whose search provider declares the `place:` prefix for
   * Local search (Places) answers it over the whole index. `visit` gets each
   * matching path (the index's own key, as locations_of_index gives it); it
   * is called on the caller's thread, and with NULL about every 20 ms while
   * the provider works, so the caller can stop waiting. Blocks until the
   * provider is done. MV_ERR_NOT_FOUND when no loaded add-on declares
   * `place:` (Places is not installed) or it went meanwhile: the caller
   * matches nothing, never every geotagged file. MV_ERR_CANCELLED when
   * `visit` returned 0. Appended after locations_of_index: read it only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* place_matches)(void* host, const char* place_utf8, mv_addon_path_fn visit, void* user);
  /* ---- notices and the background (#452, docs/design/28 "In the background") */
  /* [any-thread][no-block] Shows `notice` as a system notification under
   * `notice_id` (a later post with the same id replaces it), or takes it back
   * (NULL). Shown only while it is not in plain sight: the host skips it when
   * its screen is the front window of the active app. A host that cannot
   * show notifications (none allowed, or the OS has none for an unbundled
   * build) opens the screen instead. MV_ERR_NOT_FOUND before the add-on is
   * attached (retry) or for a screen it does not have. Appended after
   * place_matches: read it, notice_authorize and keep_alive only when
   * `struct_size` covers them and the pointer is non-NULL. */
  mv_status(MV_CALL* notice_post)(void* host, const char* notice_id, const mv_addon_notice* notice);
  /* [any-thread][no-block] The person turned on something that notifies: the
   * host asks the OS for permission now (once; it never asks at launch). */
  mv_status(MV_CALL* notice_authorize)(void* host);
  /* [any-thread][no-block] While `on`, closing every MediaViewer window (and
   * Quit, on the Mac) leaves this process running with a menu-bar item (Mac)
   * or a notification-area icon (Windows): `label_utf8` (<= 120 bytes) as its
   * first line, Open <screen_id's title>, Open MediaViewer, Quit MediaViewer.
   * Off (the default) changes nothing: the last window closing quits.
   * MV_ERR_NOT_FOUND before the add-on is attached (retry). */
  mv_status(MV_CALL* keep_alive)(void* host, uint32_t on, const char* screen_id, const char* label_utf8);
  /* ---- documents (#354, docs/plans/document-search.md §2) -------------------- */
  /* [worker-thread] A document's text (mv_addon_doc_text above), in reading
   * order: a DOCX as the viewer lays it out (paragraphs, table cells row by
   * row, each with the page that shows it). MV_ERR_UNSUPPORTED_FORMAT for a
   * PDF, whose text the AI pack reads itself (PDFium in the pack, so both
   * hosts' indexes agree), and for anything not a document; MV_ERR_CORRUPT
   * for one that does not parse; MV_ERR_PERMISSION_DENIED for one that is
   * password-protected; MV_ERR_CANCELLED when `visit` returned 0.
   * A document's page as pixels is video_frame_rgb with `pts_ms` its 0-based
   * index (and moment_thumbnail stores its tile the same way). Appended after
   * keep_alive: read it only when `struct_size` covers it and the
   * pointer is non-NULL. */
  mv_status(MV_CALL* document_text)(void* host, const char* path_utf8, mv_addon_doc_text_fn visit, void* user);
  /* ---- busy (#510, docs/design/18 "Updates") ---------------------------------- */
  /* [any-thread][no-block] Work the person would not want cut off is running
   * (a Driftwire transfer): `what_utf8` (<= 120 bytes) names it for "Waiting
   * for … to finish" ("a Driftwire transfer"); "" or NULL says it has ended.
   * The host's Restart now waits for it, and an update of this add-on does
   * not reload it under it. Never a path or a file name (rule 6).
   * MV_ERR_NOT_FOUND before the add-on is attached (retry). Appended after
   * document_text: read it only when `struct_size` covers it and the pointer
   * is non-NULL. */
  mv_status(MV_CALL* busy_post)(void* host, const char* what_utf8);
  /* ---- sound (#297, Enhance slice 4) ------------------------------------------- */
  /* [worker-thread] A file's sound (an audio file's, or a clip's first audio
   * track) as interleaved float PCM at `sample_rate` (8000..192000), with
   * `channels` 1..8 (mixed or spread), or 0 for the source's own (up to 8).
   * Its own decoder, never the player's. MV_ERR_UNSUPPORTED_FORMAT: no sound
   * (or one that cannot be read, such as FairPlay). `out_info` may be NULL;
   * its struct_size says how much the caller has. Appended after busy_post:
   * read these seven only when `struct_size` covers them and the pointers
   * are non-NULL. */
  mv_status(MV_CALL* sound_open)(void* host, const char* path_utf8, uint32_t sample_rate, uint32_t channels,
                                 mv_addon_sound_info* out_info, void** out_sound);
  /* Up to `max_frames` more frames (every channel of one instant) into `out`
   * (room for max_frames * channels floats); `*out_frames` 0 is the end. */
  mv_status(MV_CALL* sound_read)(void* host, void* sound, float* out, uint32_t max_frames, uint32_t* out_frames);
  void(MV_CALL* sound_close)(void* host, void* sound);
  /* [worker-thread] A new file beside `source_utf8` (rule 5: the source is
   * read, never written): "<stem>-<suffix>.m4a" for an audio file; for a
   * clip, its picture stream-copied with this sound in place of its own, in
   * its own MP4 / MOV, else Matroska. The sound is the OS's AAC; where the OS
   * has no AAC encoder, FLAC (a ".flac", or a clip in Matroska). `suffix_ascii` is [a-z0-9_-]{1,32}.
   * Hidden until sound_write_finish publishes it under the first free name;
   * sound_write_close before that leaves nothing. `*out_with_picture` (may
   * be NULL) says whether the source's picture is in it. */
  mv_status(MV_CALL* sound_write_open)(void* host, const char* source_utf8, uint32_t sample_rate,
                                       uint32_t channels, const char* suffix_ascii, uint32_t* out_with_picture,
                                       void** out_writer);
  /* `frames` whole frames of interleaved float PCM in [-1, 1]. */
  mv_status(MV_CALL* sound_write)(void* host, void* writer, const float* interleaved, uint32_t frames);
  /* Finishes and publishes; writes the new file's path (to show its name;
   * never to log, rule 6). The writer is still closed with sound_write_close. */
  mv_status(MV_CALL* sound_write_finish)(void* host, void* writer, char* out_path_utf8, uint32_t capacity);
  void(MV_CALL* sound_write_close)(void* host, void* writer);
  /* ---- a clip's picture (#297, Enhance slice 5) --------------------------------- */
  /* [worker-thread] Every frame of a clip in display order, 8-bit sRGB RGB at
   * its coded size, on a decoder of its own (never the player's).
   * MV_ERR_UNSUPPORTED_FORMAT: no picture. Appended after sound_write_close:
   * read these eight only when `struct_size` covers them and the pointers are
   * non-NULL. */
  mv_status(MV_CALL* frames_open)(void* host, const char* path_utf8, mv_addon_frames_info* out_info,
                                  void** out_frames);
  /* The next frame into `out_rgb` (width * height * 3, tightly packed; a
   * short `capacity` is MV_ERR_INVALID_ARG). `*out_got` 0 is the end;
   * `*out_pts_us` is its time on the player's timeline. */
  mv_status(MV_CALL* frames_read)(void* host, void* frames, uint8_t* out_rgb, uint64_t capacity, int64_t* out_pts_us,
                                  uint32_t* out_got);
  void(MV_CALL* frames_close)(void* host, void* frames);
  /* [worker-thread] A new clip beside `source_utf8` (rule 5: only read):
   * "<stem>-<suffix>.<ext>", its frames encoded on a hardware encoder
   * (docs/design/11) at `options` size, BT.709, with the source's frame times
   * and rotation; its sound the source's (copied) or new (clip_write_sound).
   * Its own MP4 / MOV, else Matroska. MV_ERR_UNSUPPORTED_FORMAT: no hardware
   * encoder at that size. Hidden until clip_write_finish publishes it under
   * the first free name; clip_write_close before that leaves nothing. */
  mv_status(MV_CALL* clip_write_open)(void* host, const char* source_utf8, const mv_addon_clip_out* options,
                                      void** out_writer);
  /* One frame, RGB with `stride` bytes a row, at `pts_us` (frames in order). */
  mv_status(MV_CALL* clip_write_frame)(void* host, void* writer, const uint8_t* rgb, uint32_t stride, int64_t pts_us);
  /* New sound, `frames` whole frames interleaved, kept near the frames written. */
  mv_status(MV_CALL* clip_write_sound)(void* host, void* writer, const float* interleaved, uint32_t frames);
  mv_status(MV_CALL* clip_write_finish)(void* host, void* writer, char* out_path_utf8, uint32_t capacity);
  void(MV_CALL* clip_write_close)(void* host, void* writer);
  /* ---- a photo (#297, Enhance slice 3) ------------------------------------------- */
  /* [worker-thread] A still at full resolution as the export path decodes it
   * (a RAW's own develop, ICC to sRGB, upright), 8-bit sRGB RGB: seconds for
   * a RAW. Unlike decode_still_rgb, never a preview. Appended after
   * clip_write_close: read these four only when `struct_size` covers them
   * and the pointers are non-NULL. */
  mv_status(MV_CALL* still_open)(void* host, const char* path_utf8, mv_addon_still_info* out_info, void** out_still);
  /* Its pixels into `out_rgb` (width * height * 3, tightly packed). */
  mv_status(MV_CALL* still_pixels)(void* host, void* still, uint8_t* out_rgb, uint64_t capacity);
  void(MV_CALL* still_close)(void* host, void* still);
  /* [worker-thread] A new photo beside `source_utf8` (rule 5: only read):
   * "<stem>-<suffix>.jpg" (".png" for a PNG source), JPEG quality 92, with the
   * source's metadata as an export carries it (Orientation 1, the written
   * size, no stale thumbnail), under the first free name. Writes its path. */
  mv_status(MV_CALL* still_write)(void* host, const char* source_utf8, const uint8_t* rgb, uint32_t width,
                                  uint32_t height, uint32_t stride, const char* suffix_ascii, char* out_path_utf8,
                                  uint32_t capacity);
  /* ---- select this path (#601, docs/design/27 "The folder map") ------------------ */
  /* [any-thread][no-block] Asks the viewer to show `path_utf8`, as a click on
   * its gallery tile would: a Places folder-map dot. `screen_id` / `generation`
   * name the info section the request comes from (the file on screen when it
   * was asked); the path must be a file of that file's own folder. The chrome
   * opens it only if its listing holds it, and never opens a folder or
   * another app. MV_ERR_CANCELLED for a stale generation; MV_ERR_INVALID_ARG
   * for a path outside that folder or a screen that is not an info section
   * (a window has no file to step from). Appended after still_write: read it
   * only when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* open_item)(void* host, const char* screen_id, uint64_t generation, const char* path_utf8);
  /* ---- a clip's route (#606, docs/design/27 "Routes") ------------------------- */
  /* [worker-thread] The GPS route in a clip's telemetry (GoPro GPMF, DJI
   * subtitle telemetry), in order, at most `capacity` points: the whole
   * route thinned so the first and last fix are kept and the rest evenly
   * spaced. `*out_count` is how many were written. MV_OK with 0 for a still
   * (its first kilobyte says so; nothing opens it as a clip) or a clip with
   * no telemetry fix. MV_ERR_IO when the file cannot be read. Every packet of
   * the telemetry track is read, so a long clip costs a few hundred small
   * reads; the host keeps the last answers by path + size + mtime. Never a
   * path or a point in a log (rule 6). Appended after open_item: read it
   * only when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* route_of)(void* host, const char* path_utf8, mv_addon_route_point* out, uint32_t capacity,
                               uint32_t* out_count);
  /* ---- watching folder trees (docs/plans/index-watcher.md) ---------------------- */
  /* [worker-thread] Watches `count` folder trees for the add-on, replacing the
   * set it watched before; count 0 stops. `on_change` runs on the host's
   * watcher thread and must not block: `root` indexes `roots_utf8`, `dir_utf8`
   * is the folder whose listing changed (under that root, spelled from it).
   * Flags: MV_ADDON_TREE_SUBTREE, everything below `dir_utf8` (a folder moved
   * in, renamed or removed; or a name that may have been one, or is gone);
   * MV_ADDON_TREE_OVERFLOW, events were lost: the whole root (`dir_utf8` is
   * the root). out_ok (count bytes, may be NULL) is 0 for a root that could
   * not be watched. Once a call returns, no callback of the old set runs.
   * MV_ERR_IO: none could be watched. Appended after route_of: read it only
   * when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* watch_tree)(void* host, const char* const* roots_utf8, uint32_t count,
                                 void(MV_CALL* on_change)(void* user, uint32_t root, const char* dir_utf8,
                                                          uint32_t flags),
                                 void* user, uint8_t* out_ok);
  /* ---- the Video Editor's cut (Enhance in the editor, ABI 0.35) ------------------ */
  /* [worker-thread] Keep only these source ranges of an open frames_open /
   * sound_open: `count` (in, out) pairs in nanoseconds on the player's
   * timeline, in source order (an editor_items event's "ranges_ns"). Called
   * once, before the first read. What falls outside is decoded and dropped;
   * what is kept comes back on the edit's own timeline (the first range's in
   * is 0, each next range follows the last), so frames_read's pts and the
   * sound's sample count are the program's. MV_ERR_INVALID_ARG after a read
   * or for ranges as mv_slots_editor_item refuses them. Appended after
   * watch_tree: read these two only when `struct_size` covers them and the
   * pointers are non-NULL. */
  mv_status(MV_CALL* frames_keep)(void* host, void* frames, const int64_t* ranges_ns, uint32_t count);
  mv_status(MV_CALL* sound_keep)(void* host, void* sound, const int64_t* ranges_ns, uint32_t count);
  /* ---- the Remove brush (docs/plans/edit-adjust.md slice 7) ----------------------- */
  /* [any-thread] What the person brushed over the photo being edited at
   * `path_utf8`, as round dabs of three floats each: u and v across and down
   * the edited picture still_open answers with (0..1), and the radius over its
   * longer side. Up to `capacity` dabs into `out_dabs` (NULL with 0 asks the
   * count); `*out_count` is how many there are, 0 when nothing is brushed or
   * another photo is being edited. Appended after sound_keep: read only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* still_mask)(void* host, const char* path_utf8, float* out_dabs, uint32_t capacity,
                                 uint32_t* out_count);
  /* ---- show files as a list (0.38, docs/plans/places-world-map.md) --------------- */
  /* [any-thread][no-block] Asks the viewer to show `count` files (1..10 000) as
   * a result list titled `title_utf8` (at most 200 bytes), as Local search's
   * results open: item `select` on the canvas, the viewer window brought
   * forward. From one of the add-on's open windows, panes or sheets
   * (`screen_id`, under its `generation`), never an info section. Each path is
   * an absolute file path or a "photos:" key, valid UTF-8, at most 4096 bytes.
   * It opens and selects only; a file that is gone is skipped as a search
   * result's would be. MV_ERR_CANCELLED for a stale generation;
   * MV_ERR_INVALID_ARG for a bad path, count, title or screen. Appended after
   * still_mask: read it only when `struct_size` covers it and the pointer is
   * non-NULL. */
  mv_status(MV_CALL* open_list)(void* host, const char* screen_id, uint64_t generation, const char* title_utf8,
                                const char* const* paths_utf8, uint32_t count, uint32_t select);
  /* ---- faces of a picture (docs/plans/edit-refresh.md S10, Restore faces) --------- */
  /* [worker-thread] The faces the AI pack's People model finds in `rgb`
   * (width x height, 8-bit RGB, `stride` bytes a row; at most 16384 a side
   * and 100 megapixels) and, when `other_rgb` is given (the same size and
   * stride: that picture changed, a restored face), each face's cosine to the
   * face of `other_rgb` at the same place. UTF-8 JSON into `out_json`,
   * NUL-terminated (mediaviewer_ai.h faces_json):
   *   {"faces":[{"x":,"y":,"w":,"h":,"score":,"lm":[10 numbers],"sim":}, …]}
   * boxes and the five landmarks (right eye, left eye, nose, mouth corners;
   * x, y) 0..1 of the picture, "sim" only with `other_rgb` (-1: no face
   * there). `*out_needed` is the size with its NUL; MV_ERR_INVALID_ARG when
   * `capacity` is short. MV_ERR_NOT_FOUND without Local search (or an older
   * pack), MV_ERR_PERMISSION_DENIED while People is off. The pixels are only
   * read; nothing is kept or written. Appended after open_list (still_extend
   * follows): read only when `struct_size` covers it and the pointer is
   * non-NULL. */
  mv_status(MV_CALL* still_faces)(void* host, const uint8_t* rgb, uint32_t width, uint32_t height, uint32_t stride,
                                  const uint8_t* other_rgb, char* out_json, uint32_t capacity, uint32_t* out_needed);
  /* ---- Extend on the canvas (docs/plans/edit-refresh.md S6) ---------------------- */
  /* [any-thread] The new frame the person dragged past the edges of the photo
   * being edited at `path_utf8`, for Enhance's Extend: out_ltrb[0..3] are the
   * left, top, right and bottom margins, each a fraction (0..1) of the edited
   * picture still_open answers with (left and right of its width, top and
   * bottom of its height). The part of the frame inside the photo is already a
   * crop on the edit, so still_open answers the cropped picture. All four 0
   * when no frame is set or another photo is being edited (the add-on then
   * uses its own preset). Appended after still_faces, last: read only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* still_extend)(void* host, const char* path_utf8, float* out_ltrb);
  /* ---- the kept menu's rows (docs/plans/driftwire-menu-and-tunnel.md) ---------- */
  /* [any-thread][no-block] Rows of this add-on's own for the menu keep_alive
   * shows, after its first line and before the host's Open / Quit rows:
   * {"items":[...]}, at most 16, each {"kind":"text","label"} (a line that
   * does nothing), {"kind":"toggle","id","label","value":bool} (a checkmark),
   * {"kind":"button","id","label"}, {"kind":"files","id","label"} (the host
   * asks for files with its own open panel and hands the paths back; nothing
   * when the person cancels) or {"kind":"separator"}. Labels <= 120 bytes,
   * never a path or file name (rule 6); ids [a-z0-9_], <= 64. NULL, "" or an
   * empty list removes them. Picking a row sends MV_SLOT_EVENT_MENU.
   * MV_ERR_INVALID_ARG for a bad list; MV_ERR_NOT_FOUND before the add-on is
   * attached (retry). Appended after still_extend: read only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* keep_menu)(void* host, const char* menu_json);
  /* ---- the phone's catalogue (docs/plans/mobile.md §5, docs/design/17) -------- */
  /* [any-thread, CPU only] A smaller JPEG of a JPEG, long edge at most
   * `max_edge` (8..512), `quality` 1..100: decoded at a DCT scale and averaged
   * down, never enlarged; an image already small enough is encoded again at
   * this quality. `*out_size` is always the bytes needed; MV_ERR_INVALID_ARG
   * with it larger than `capacity`: call again. MV_ERR_CORRUPT: not a JPEG.
   * Appended after keep_menu: read this and place_labels only when
   * `struct_size` covers them and the pointer is non-NULL. */
  mv_status(MV_CALL* jpeg_shrink)(void* host, const uint8_t* jpeg, uint64_t jpeg_size, uint32_t max_edge,
                                  uint32_t quality, uint8_t* out, uint64_t capacity, uint64_t* out_size);
  /* [worker-thread] Place labels for GPS points, as the loaded add-on that
   * answers `place:` (Places) names them, under the person's own settings.
   * `visit` is called on the caller's thread, once per point in order; 0 stops
   * it (MV_ERR_CANCELLED). Blocks until done. MV_ERR_NOT_FOUND when no loaded
   * add-on can (Places is not installed, or too old). Nothing is sent
   * anywhere: the labels come from the database on this machine (rule 6). */
  mv_status(MV_CALL* place_labels)(void* host, const mv_addon_route_point* points, uint32_t count,
                                   mv_addon_label_fn visit, void* user);
  /* ---- add-ons calling add-ons (docs/design/18 "Add-ons calling add-ons") ------ */
  /* [worker-thread] One request to the loaded add-on `addon_id`, answered on
   * its slot worker: the only way one add-on reaches another. `method` and
   * `request_json` mean what that add-on documents; the host tells it who is
   * asking. `reply` gets the answer's JSON once, on the caller's thread,
   * before this returns. Blocks until answered, at most 30 s
   * (MV_ERR_TIMEOUT). Never from a slot worker: the answering add-on's worker
   * may be busy with this caller's own work. MV_ERR_NOT_FOUND: that add-on
   * is not installed, not loaded, too old for this, or does not know the
   * method (the caller offers to install it). Appended after place_labels:
   * read only when `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* addon_request)(void* host, const char* addon_id, const char* method, const char* request_json,
                                    mv_addon_reply_fn reply, void* user);
  /* [worker-thread] A JPEG-512 made now and stored nowhere: the viewer's cache
   * is the viewer's. `pts_ms` < 0: the file's own picture (a still's, an audio
   * file's cover art); >= 0: a clip's moment or a document's page. `*out_size`
   * is always the bytes needed; MV_ERR_INVALID_ARG with it larger than
   * `capacity`: call again. MV_ERR_UNSUPPORTED_FORMAT: it has no picture.
   * Appended after addon_request: read only when `struct_size` covers it and
   * the pointer is non-NULL. */
  mv_status(MV_CALL* thumbnail_make)(void* host, const char* path_utf8, int64_t pts_ms, uint8_t* out,
                                     uint64_t capacity, uint64_t* out_size);
  /* ---- the phone's catalogue from Local search (docs/plans/phone-access-addon.md §2) ----
   * [worker-thread] Local search's phone_publish / phone_cancel / phone_json
   * (mediaviewer_ai.h), for the Phone access add-on: the AI pack is not a slot
   * add-on, so addon_request cannot reach it. MV_ERR_NOT_FOUND while the pack
   * is not loaded (or too old). catalogue_json: `*out_size` is always the bytes
   * needed with the NUL; MV_ERR_INVALID_ARG with it larger than `capacity`:
   * call again. Appended after thumbnail_make: read only when `struct_size`
   * covers them and the pointer is non-NULL. */
  mv_status(MV_CALL* catalogue_publish)(void* host, const char* destination_utf8);
  mv_status(MV_CALL* catalogue_cancel)(void* host);
  mv_status(MV_CALL* catalogue_json)(void* host, char* out_utf8, uint32_t capacity, uint32_t* out_size);
  /* [any-thread] 1: this load of Local search should attach for Settings
   * (folders and settings) without opening the towers, starting indexing
   * threads, or downloading weights. 0 or NULL: load models as today. The
   * first search or set_setting "start" then opens them, as does anything
   * else that asks for work (Resume, Rescan, an export or import). Appended
   * after catalogue_json: the pack reads it only when `struct_size` covers it. */
  uint32_t(MV_CALL* ai_models_held)(void* host);
  /* [any-thread, CPU only] A person's round cover cut from a JPEG, as the
   * desktop's People covers are: `box` (x, y, w, h in 0..1 of the picture as
   * shown) squared at 1.6 times its longer side, kept inside the picture,
   * averaged down to at most `max_edge` (8..512) and encoded at `quality`
   * 1..100. `*out_size` is always the bytes needed; MV_ERR_INVALID_ARG with it
   * larger than `capacity`: call again. MV_ERR_CORRUPT: not a JPEG.
   * Appended after ai_models_held: read only when `struct_size` covers it and
   * the pointer is non-NULL. */
  mv_status(MV_CALL* jpeg_face_crop)(void* host, const uint8_t* jpeg, uint64_t jpeg_size, const float box[4],
                                     uint32_t max_edge, uint32_t quality, uint8_t* out, uint64_t capacity,
                                     uint64_t* out_size);
  /* [worker-thread] The faces the camera marked in a still's XMP (MWG regions
   * of Type "Face", as an iPhone writes them; "Focus" and other types are not
   * faces), at most `capacity`, in the file's order. Each box is in 0..1 of
   * the picture as shown (EXIF orientation applied), x / y its top-left
   * corner. `*out_count` is the number written. MV_OK with 0 for a file
   * without any. Only a hint: Local search still finds and measures each face
   * itself (docs/design/17 "Faces the camera marked"). Appended after
   * jpeg_face_crop: read only when `struct_size` covers it and the pointer is
   * non-NULL. */
  mv_status(MV_CALL* face_hints)(void* host, const char* path_utf8, mv_addon_face_hint* out, uint32_t capacity,
                                 uint32_t* out_count);
  /* [any-thread, CPU only] #833: a JPEG thumbnail blurred past recognition,
   * as the desktop's blurred tiles are (image/sensitive_blur.h), same size,
   * for the shared packs a phone reads. `*out_size` is always the bytes
   * needed; MV_ERR_INVALID_ARG with it larger than `capacity`: call again.
   * MV_ERR_CORRUPT: not a JPEG. Appended after face_hints: read only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* jpeg_sensitive_blur)(void* host, const uint8_t* jpeg, uint64_t jpeg_size, uint8_t* out,
                                          uint64_t capacity, uint64_t* out_size);
  /* ---- Clear-out (#832 S3) ---------------------------------------------------- */
  /* [worker-thread] One item to its own place's bin, never a permanent
   * delete: a file to the Trash (the Recycle Bin on Windows), a paired
   * server's file (a remote key) to that folder's hidden trash on the server.
   * `*out_refused` = 1 when the place has none (a network share, some
   * removable drives) and nothing was removed. `out_at` gets where it went (a
   * path in the Trash, or the server trash's own name) for put_back_item:
   * `*out_size` is always the bytes needed with its NUL, and when `cap` is
   * smaller the item is still binned and the answer MV_ERR_INVALID_ARG; ask
   * with room (4096). A Photos item is MV_ERR_UNSUPPORTED_FORMAT: only
   * PhotoKit, with the system's own prompt, deletes from Photos. The add-on
   * has already asked the person. Appended after jpeg_sensitive_blur (#833): read only when
   * `struct_size` covers it and the pointer is non-NULL. */
  mv_status(MV_CALL* trash_item)(void* host, const char* key_utf8, uint32_t* out_refused, char* out_at, uint32_t cap,
                                 uint32_t* out_size);
  /* [worker-thread] trash_item undone: the item from `at_utf8` back to its
   * key, its folders made again, never replacing: `*out_taken` = 1 when a
   * file of that name is there now (both kept). MV_ERR_NOT_FOUND when the bin
   * no longer has it (emptied, or put back already). Appended with trash_item. */
  mv_status(MV_CALL* put_back_item)(void* host, const char* key_utf8, const char* at_utf8, uint32_t* out_taken);
  /* [worker-thread] #832 S4, the clear-out journal: Photos keys ("photos:<id>")
   * about to be deleted on purpose, noted before PhotoKit is asked. The
   * host's backup moves their copies to its trash however many there are
   * (its library-reset guard counts only the others). A key never deleted
   * expires from the journal by itself. `withdraw` = 1 takes keys out again
   * (the person declined the system's prompt for them). MV_ERR_IO when the
   * journal could not be saved; MV_ERR_UNSUPPORTED_FORMAT on a host with no
   * Photos library. Appended after put_back_item. */
  mv_status(MV_CALL* note_deleted_photos)(void* host, const char* const* keys_utf8, uint32_t count, uint32_t withdraw);
  /* ---- merging photos (Enhance's merge tools, docs/design/29 "Merge") ----------- */
  /* [worker-thread] A still as a merge reads it: never with the edit the person
   * is making in Edit (each frame of a bracket must be as it was shot). Without
   * flags: still_open's picture (a RAW's own develop, ICC to sRGB, upright),
   * 8-bit sRGB, read with still_pixels; info->reserved is 8. With
   * MV_ADDON_STILL_SCENE_LINEAR: a RAW's linear develop with a fixed white
   * point (no auto-brightening) and sRGB primaries, upright, 16 bits a sample
   * (65535 the camera's white level), read with still_pixels16; info->reserved
   * is 16; MV_ERR_UNSUPPORTED_FORMAT for a file that is not a RAW. Closed with
   * still_close. Appended after note_deleted_photos: read these four only when
   * `struct_size` covers them and the pointers are non-NULL. */
  mv_status(MV_CALL* still_open_as_shot)(void* host, const char* path_utf8, uint32_t flags,
                                         mv_addon_still_info* out_info, void** out_still);
  /* Its 16-bit pixels into `out_rgb` (width * height * 3 samples; `capacity`
   * counts samples). MV_ERR_INVALID_ARG for an 8-bit still. */
  mv_status(MV_CALL* still_pixels16)(void* host, void* still, uint16_t* out_rgb, uint64_t capacity);
  /* [worker-thread] A file's tags by key, as Exiv2 names them
   * ("Exif.Photo.ExposureBiasValue", "Exif.CanonFi.FocusDistanceUpper",
   * "Xmp.aux.ApproximateFocusDistance"): a JSON object of the keys found and
   * their raw values ({"Exif.Photo.ExposureTime":"1/250"}), at most 64 keys
   * (also "File.PixelWidth" and "File.PixelHeight", as stored),
   * NUL-terminated into `out_json`. `*out_needed` is the size with its NUL;
   * MV_ERR_INVALID_ARG when `capacity` is short. MV_ERR_IO when the file
   * cannot be read. The file's sidecar wins, as the Info pane reads it. */
  mv_status(MV_CALL* tag_values)(void* host, const char* path_utf8, const char* const* keys_utf8, uint32_t count,
                                 char* out_json, uint32_t capacity, uint32_t* out_needed);
  /* [worker-thread] One new photo made from several (rule 5: the sources are
   * only read): "<stem>-<suffix>.jpg" beside the first source (".png" for
   * RGBA), JPEG quality 92, carrying the first source's metadata as an export
   * does (Orientation 1, the written size, no stale thumbnail) and the
   * sources' file names in its XMP; under the first free name. A Photos-library
   * first source makes a new library photo (the key is written). Writes its path. */
  mv_status(MV_CALL* still_write_merged)(void* host, const mv_addon_merge_out* merge, char* out_path_utf8,
                                         uint32_t capacity);
} mv_host_api;

#define MV_ADDON_TREE_SUBTREE 1u
#define MV_ADDON_TREE_OVERFLOW 2u

typedef struct mv_addon_api {
  uint32_t struct_size;
  uint32_t reserved;
  const char* id;        /* "import"; static storage in the add-on */
  const char* version;   /* "1.0.0" */
  void* addon;           /* opaque */
  /* Stops the add-on's threads and closes its files. The library is unloaded
   * only after this returns. [ui-thread] */
  void(MV_CALL* shutdown)(void* addon);
  /* A named interface ("mv.import.1"), or NULL. The pointer lives until
   * shutdown. */
  const void*(MV_CALL* query)(void* addon, const char* interface_id);
} mv_addon_api;

/* The one export. Returns MV_ERR_UNSUPPORTED_FORMAT when `host_api` is
 * outside the add-on's supported range (the host then reports "needs an
 * update" rather than loading it). */
typedef mv_status(MV_CALL* mv_addon_get_fn)(uint32_t host_api, const mv_host_api* host,
                                            mv_addon_api* out);
#define MV_ADDON_ENTRY_SYMBOL "mv_addon_get"

/* Optional second export (#507). The host calls it when the add-on is removed
 * without keeping its data, after its shutdown and before its files go, on
 * the remover's worker; the add-on is not loaded (mv_addon_get was not
 * called for it). It deletes whatever the add-on keeps outside `data_dir`
 * (the folder about to be deleted), e.g. secrets in the OS's store. An
 * add-on with nothing outside its data folder leaves it out. */
typedef mv_status(MV_CALL* mv_addon_forget_fn)(const char* data_dir_utf8);
#define MV_ADDON_FORGET_SYMBOL "mv_addon_forget"

/* Optional third export (2026-11-14, the Phone access add-on). The host calls
 * it on EVERY removal, with keep_data 1 or 0, after its shutdown and before
 * MV_ADDON_FORGET_SYMBOL and before its files go, on the remover's worker; the
 * add-on is not loaded. It undoes what it set up outside the app that must not
 * outlive it (a login entry it registered, a program it installed for it),
 * never the person's data. A failing call never blocks the removal. */
typedef mv_status(MV_CALL* mv_addon_removed_fn)(const char* data_dir_utf8, uint32_t keep_data);
#define MV_ADDON_REMOVED_SYMBOL "mv_addon_removed"

/* ---------------------------------------------------------------------------
 * Host-side management, exported by the Windows core DLL for the C# chrome
 * (the Mac host calls src/addon directly). [worker-thread] unless noted:
 * these read and hash files. JSON out follows mediaviewer_import.h's buffer
 * rule (cap / needed, MV_ERR_INVALID_ARG when short).
 *
 * Add-on events arrive on the session's completion queue as
 * mv_completion{kind = MV_COMPLETION_ADDON, job_id = event id,
 * generation = mv_addon_event_kind, status, payload}.
 * ------------------------------------------------------------------------- */

/* [{"id","name","version","dir","size","state":"ok|needs_update|invalid",
 *   "why","loaded","description","hint_on","hint_text","settings","commands":[...]}] for
 * every add-on folder present (the last four from docs/design/25's contributions;
 * empty for an older manifest). Empty array when none. */
MV_API mv_status MV_CALL mv_addon_installed_json(char* out, uint32_t cap, uint32_t* needed);

/* Checks a downloaded manifest and its signature against the pinned key
 * before anything else is fetched: {"ok","why","id","name","version",
 * "installed_size","description","hint_on","hint_text",
 * "archive":{"path","sha256","size"}}. [any-thread] */
MV_API mv_status MV_CALL mv_addon_check_manifest(const void* manifest, uint32_t manifest_len,
                                                 const void* signature, uint32_t signature_len,
                                                 char* out, uint32_t cap, uint32_t* needed);

/* SHA-256 of a file, lowercase hex (the archive, before it is opened). */
MV_API mv_status MV_CALL mv_addon_sha256_file(const char* path_utf8, char out[65]);

/* A fresh staging folder under the add-ons folder: extract there, put
 * manifest.json and manifest.json.sig beside the files, then install. */
MV_API mv_status MV_CALL mv_addon_make_staging(char* out_utf8, uint32_t cap);

/* Verifies the staged folder (signature, every file, nothing extra) and moves
 * it into place. The staging folder is consumed either way. */
MV_API mv_status MV_CALL mv_addon_install(const char* staged_dir_utf8);

/* Milestone H: a family's installed bytes and its ceiling (0 = none), for
 * "Install local search, downloads ~N GB, uses ~N GB" and the 5 GB rule
 * (docs/design/17): the chrome refuses before downloading a piece that would not
 * fit, and mv_addon_install refuses it again (MV_ERR_UNSUPPORTED_FORMAT).
 * `family` is the parent's id ("ai"). [worker-thread] */
MV_API mv_status MV_CALL mv_addon_family_usage(const char* family, uint64_t* out_used,
                                               uint64_t* out_ceiling);

/* Unloads if loaded, then removes every version; keep_data = 0 also deletes
 * the add-on's data (import.db) and first calls its MV_ADDON_FORGET_SYMBOL,
 * if it has one. Every removal but a reinstall first calls its
 * MV_ADDON_REMOVED_SYMBOL. keep_data = 2 (0.43): removed to install again at
 * once, its data kept and that call skipped. Locked files are removed at next
 * start. */
MV_API mv_status MV_CALL mv_addon_remove(const char* id, uint32_t keep_data);

/* Re-verifies, loads the native library, and returns the named interface
 * ("mv.import.1") plus the absolute path of the add-on's chrome entry (for
 * Windows, the chrome assembly). Events post to `session`'s queue. A second
 * load of a loaded add-on returns the same interface. MV_ERR_UNSUPPORTED_FORMAT:
 * the add-on needs an update. MV_ERR_CORRUPT: it failed verification. */
/* 0.46: one-shot for the next mv_addon_load of "ai" through the host door:
 * the pack attaches without opening the towers (Settings → Local search).
 * 0 (the default) loads models as today. Search, install, Resume and Faces
 * leave this at 0. Consumed by that load. [any-thread, no-block] */
MV_API void MV_CALL mv_ai_hold_models(uint32_t hold);

MV_API mv_status MV_CALL mv_addon_load(mv_session_t session, const char* id,
                                       const char* interface_id, const void** out_interface,
                                       char* out_chrome_utf8, uint32_t chrome_cap);

/* mv_addon_load through the add-on's reader door (MV_AI_READER_ENTRY_SYMBOL,
 * mediaviewer_ai.h), for a window whose process does not host the add-ons
 * (docs/design/18 "One host process", 2026-10-07): the same interface over the
 * same data, read-only, so search works in every window while one process
 * indexes. It never sweeps the store. A process loads an add-on one way only:
 * MV_ERR_INVALID_ARG if it is loaded the other way. MV_ERR_NOT_FOUND: nothing
 * is indexed yet. MV_ERR_IO (also from mv_addon_load): the add-on verified but
 * the OS would not load its library; mv_last_error_message() says why. */
MV_API mv_status MV_CALL mv_addon_load_reader(mv_session_t session, const char* id,
                                              const char* interface_id, const void** out_interface,
                                              char* out_chrome_utf8, uint32_t chrome_cap);

/* 0.29 (issue #402): mv_addon_load for a window whose process does not host
 * the add-ons, for an add-on that only reads (one that fills screens and
 * slots): the add-on's own entry and interface, so every window shows its
 * contributions, but the store is never swept (the host window may be
 * installing into it). A process loads an add-on one way only (as above). */
MV_API mv_status MV_CALL mv_addon_load_guest(mv_session_t session, const char* id,
                                             const char* interface_id, const void** out_interface,
                                             char* out_chrome_utf8, uint32_t chrome_cap);

/* 0.29 (issue #402): every installed add-on a window loads for its screens and
 * slots alone (it contributes some; not Import, the AI family or a piece),
 * from its newest signed manifest WITHOUT hashing any file, so a window finds
 * Places without hashing the AI pack:
 *   [{"id","name","version","description","state":"ok|needs_update","loaded"}]
 * Loading one still verifies its files. [worker-thread] */
MV_API mv_status MV_CALL mv_addon_slot_addons_json(char* out, uint32_t cap, uint32_t* needed);

/* docs/design/25 (2026-10-03): the commands the LOADED add-ons' manifests
 * contribute, for the host's command table:
 *   [{"addon","id","name","windows","mac","modes","payload"}]
 * "[]" when none is loaded or none declares any. [any-thread] (no file is
 * read: the manifests were verified at load). */
MV_API mv_status MV_CALL mv_addon_commands_json(char* out, uint32_t cap, uint32_t* needed);

/* Shuts the add-on down (its jobs stop, resumable) and unloads it. [ui-thread] */
MV_API mv_status MV_CALL mv_addon_unload(const char* id);

/* Quit (not Remove), once, after the chrome has gone: every loaded add-on is
 * taken out of the loaded set and nothing is unloaded. Import's stop (its jobs
 * cancel and clean their temporaries) starts on a thread of its own; the AI
 * family is not stopped at all, since a chrome read may still be inside it.
 * Returns at once. [ui-thread][no-block] */
MV_API mv_status MV_CALL mv_addon_quit(void);

/* After mv_addon_quit: waits up to `timeout_ms` for the stops it started.
 * MV_OK when no add-on code can run any more; MV_ERR_TIMEOUT when some still
 * may (a model load, an inference batch, a copy step), and the host must then
 * end the process without running static destructors or DLL detach
 * (TerminateProcess), which that code may still be using. Its data is safe to
 * lose mid-step: SQLite WAL transactions and temporaries renamed into place.
 * [any-thread] */
MV_API mv_status MV_CALL mv_addon_quit_wait(uint32_t timeout_ms);

/* ---------------------------------------------------------------------------
 * Screens and slots, the chrome's side (docs/design/25 PRs 58-59; ABI 0.25,
 * additive). The Windows chrome reads the core's registry (src/addon/slots.h)
 * through these; the Mac chrome has the same calls as mv_chrome_slots_* in its
 * bridge. Add-ons that fill slots are loaded with mv_addon_load(session, id,
 * MV_SLOTS_INTERFACE, ...), which attaches what their manifest contributes;
 * mv_addon_unload / mv_addon_remove detach every item at once (call them off
 * the UI thread: detaching waits for a call the add-on is in).
 *
 * [any-thread][no-block] for every call: reads copy a table, requests post to
 * an add-on's worker and return. JSON out follows the buffer rule above. The
 * shapes are slot_registry's (contributions_json, info_json, screens_json,
 * search_json, badges_json, status_json in src/addon/slots.h).
 * ------------------------------------------------------------------------- */

/* What changed (bits): 1 contributions, 2 info, 4 screens, 8 search, 16
 * badges, 32 status, 64 notices and keep-alive (0.33), 128 an add-on asked
 * for the Local search index and none is attached (0.38: the chrome starts
 * the AI pack as its search button would, without opening the panel, or calls
 * mv_slots_index_unavailable). Called on any thread; must not block (the
 * chrome hops to its dispatcher). NULL clears it. */
typedef void(MV_CALL* mv_slots_changed_fn)(void* user, uint32_t bits);
MV_API mv_status MV_CALL mv_slots_set_listener(mv_slots_changed_fn fn, void* user);
/* 0.38: the chrome will not attach an index for the requests so far (no AI
 * pack installed, or it would not load): an add-on waiting in
 * locations_of_index stops waiting (MV_ERR_NOT_FOUND). [any-thread][no-block] */
MV_API mv_status MV_CALL mv_slots_index_unavailable(void);

MV_API mv_status MV_CALL mv_slots_contributions_json(char* out, uint32_t cap, uint32_t* needed);
MV_API mv_status MV_CALL mv_slots_info_json(char* out, uint32_t cap, uint32_t* needed);
MV_API mv_status MV_CALL mv_slots_screens_json(char* out, uint32_t cap, uint32_t* needed);
MV_API mv_status MV_CALL mv_slots_search_json(uint32_t scope, char* out, uint32_t cap, uint32_t* needed);
MV_API mv_status MV_CALL mv_slots_badges_json(char* out, uint32_t cap, uint32_t* needed);
MV_API mv_status MV_CALL mv_slots_status_json(char* out, uint32_t cap, uint32_t* needed);
/* 0.33 (#452): {"ask": n (bumped by each notice_authorize), "keep": [{"addon","screen","title","label",
 * "menu"? (0.40: the rows keep_menu gave, as given)}],
 * "notices": [{"addon","id","screen","title","body","action","action_label","revision"}]}.
 * Change bit 64. */
MV_API mv_status MV_CALL mv_slots_notices_json(char* out, uint32_t cap, uint32_t* needed);
/* 0.33 (#452): a notice's button was clicked: the add-on gets
 * MV_SLOT_EVENT_NOTICE. MV_ERR_NOT_FOUND when the notice is gone. */
MV_API mv_status MV_CALL mv_slots_notice_action(const char* addon, const char* notice_id, const char* action_id);
/* 0.40: a row of a kept add-on's menu was picked: the add-on gets
 * MV_SLOT_EVENT_MENU. `value_json`: a toggle's new value, a files row's paths
 * (a JSON array of strings), NULL for a button. MV_ERR_NOT_FOUND when the row
 * is gone; MV_ERR_INVALID_ARG for a value that does not fit its kind. */
MV_API mv_status MV_CALL mv_slots_menu_action(const char* addon, const char* item, const char* value_json);

/* The Metadata pane shows `path_utf8`; `location_text` is the pane's own
 * "Location" value ("" none). Sections that need a location are not asked
 * for a file without one. */
MV_API mv_status MV_CALL mv_slots_request_info(const char* path_utf8, const char* location_text,
                                               const mv_slot_theme* theme, float width_pt, float scale,
                                               uint64_t* out_generation);
MV_API mv_status MV_CALL mv_slots_clear_info(void);
/* MV_SLOT_SCOPE_FILES (file search, the folder `folder_utf8`) or
 * MV_SLOT_SCOPE_LOCAL (Local search). An empty query clears and asks nobody. */
MV_API mv_status MV_CALL mv_slots_search(uint32_t scope, const char* query_utf8, const char* folder_utf8,
                                         uint64_t* out_generation);
/* The gallery shows `folder_utf8`: one badges request per add-on with badges. */
MV_API mv_status MV_CALL mv_slots_request_badges(const char* folder_utf8, uint64_t* out_generation);
MV_API mv_status MV_CALL mv_slots_open_screen(const char* addon, const char* screen, const char* path_utf8,
                                              const mv_slot_theme* theme, float width_pt, float height_pt,
                                              float scale);
MV_API mv_status MV_CALL mv_slots_close_screen(const char* addon, const char* screen);
/* A control changed (MV_SLOT_EVENT_CLICK .. ACTIVATE). MV_ERR_INVALID_ARG when
 * the tree refuses it (not that node, not that kind, out of range). */
MV_API mv_status MV_CALL mv_slots_event(const char* addon, const char* screen, const char* node,
                                        uint32_t kind, const char* value_json);
/* A bar / path / context / status item; `paths_json` a JSON array of paths. */
MV_API mv_status MV_CALL mv_slots_invoke(const char* addon, const char* item, const char* paths_json);
/* 0.29 (#410): one of a slot add-on's manifest commands ran; `paths_json` is
 * the JSON array of the files its payload names ("[]" for none). The add-on
 * gets MV_SLOT_EVENT_COMMAND with node_id = the command id. MV_ERR_NOT_FOUND
 * for an add-on or command it does not have. */
MV_API mv_status MV_CALL mv_slots_command(const char* addon, const char* command, const char* paths_json);
/* 0.35: a Video Editor button (`editor_items`, contribution API 11) for the
 * clip at `path_utf8`. `ranges_ns` holds `range_count` (in, out) pairs: the
 * edit's kept source ranges in source order, none when nothing is cut. The
 * add-on gets MV_SLOT_EVENT_COMMAND with node_id = the item id and value
 * {"path": "...", "ranges_ns": [in, out, ...]}. MV_ERR_INVALID_ARG for a range
 * that is empty, negative or out of order; MV_ERR_NOT_FOUND for an add-on or
 * item it does not have. */
MV_API mv_status MV_CALL mv_slots_editor_item(const char* addon, const char* item, const char* path_utf8,
                                              const int64_t* ranges_ns, uint32_t range_count);
/* 0.38: the last list an add-on asked the viewer to show (host table
 * open_list): {"revision": n, "addon", "title", "paths": [...], "select": i},
 * or {"revision": 0} before any. The revision only grows; a chrome acts on
 * each once (Mac mv_chrome_open_list, Windows mv_folder_open_list) and brings
 * the viewer forward. Buffer rule as mv_slots_info_json. */
MV_API mv_status MV_CALL mv_slots_open_list_json(char* out, uint32_t cap, uint32_t* needed);
/* 0.39 (docs/plans/edit-refresh.md S5): the Edit workspace's command to a
 * docked screen (place "edit", MV_SLOT_PLACE_EDIT): the screen opens first
 * when it is not open (on `path_utf8`, the file on screen, `width_pt` wide),
 * then the add-on gets MV_SLOT_EVENT_COMMAND with screen_id = node_id =
 * `screen` and value `value_json`, one JSON object of at most 4096 bytes
 * (Enhance's {"photo": "remove|restyle|detail|extend", "run": true}).
 * MV_ERR_NOT_FOUND for an add-on without such a screen; MV_ERR_INVALID_ARG for
 * a value that is not an object. [ui-thread][no-block] */
MV_API mv_status MV_CALL mv_slots_screen_command(const char* addon, const char* screen, const char* path_utf8,
                                                 const char* value_json, float width_pt, float scale);
/* A surface's BGRA (premultiplied). *out_needed = bytes; MV_ERR_INVALID_ARG
 * when `cap` is short, MV_ERR_NOT_FOUND when there is none. */
MV_API mv_status MV_CALL mv_slots_surface(const char* addon, const char* screen, const char* surface,
                                          uint8_t* out, uint64_t cap, uint32_t* out_width,
                                          uint32_t* out_height, uint64_t* out_revision,
                                          uint64_t* out_needed);
/* docs/design/25 §7: Local search is a provider. The chrome says when the AI
 * pack attached (1) or went (0); the registry then lists it as the
 * local-scope provider. Its own results stay in its panel. */
MV_API mv_status MV_CALL mv_slots_local_search_provider(uint32_t on);
/* 0.31 (#441): what Local search can do with `query_utf8`'s place terms
 * (place:x, in:<word>, and their -negations, read as the AI pack's parser
 * reads them). Bits: MV_SLOTS_PLACE_TERMS the query has one;
 * MV_SLOTS_PLACE_PROVIDER a loaded add-on answers them (Places is
 * installed). NULL or "" asks only the second. A query with place terms and
 * no provider gets no results and the chrome says Places is needed; the help
 * line names place: only when there is a provider. */
#define MV_SLOTS_PLACE_TERMS 1u
#define MV_SLOTS_PLACE_PROVIDER 2u
MV_API mv_status MV_CALL mv_slots_place_terms(const char* query_utf8, uint32_t* out_flags);
/* [worker-thread] The viewer's JPEG-512 of a still, by path (a cache hit or
 * made now on the calling thread), for a screen's thumbnail / thumbnail_grid
 * tile. MV_ERR_UNSUPPORTED_FORMAT for a clip. */
MV_API mv_status MV_CALL mv_slots_thumbnail_path(const char* path_utf8, char* out, uint32_t cap,
                                                 uint32_t* needed);

/* docs/plans/edit-adjust.md slice 5: the edit of the still being edited, for
 * Enhance's copy (the host table's still_open answers that path with the
 * edit applied). `edit` is the host's edit geometry then colour as this build
 * lays them out (the host and this library are built together); `size` must
 * match, else MV_ERR_INVALID_ARG. A NULL path clears it. [ui-thread][no-block] */
MV_API mv_status MV_CALL mv_edit_still_set(const char* path_utf8, const void* edit, uint32_t size);
/* Slice 7: the Remove brush over that still, `count` dabs of three floats (u,
 * v, radius; the host table's still_mask says how), for Enhance's Remove. A
 * NULL path or 0 dabs clears it. [ui-thread][no-block] */
MV_API mv_status MV_CALL mv_edit_still_mask(const char* path_utf8, const float* dabs, uint32_t count);
/* docs/plans/edit-refresh.md S6: Extend's frame over that still, the margins
 * past its edges as the host table's still_extend answers them (`ltrb` left,
 * top, right, bottom; each 0..1 of the edited picture's width or height). A
 * NULL path or NULL `ltrb` clears it. [ui-thread][no-block] */
MV_API mv_status MV_CALL mv_edit_still_extend(const char* path_utf8, const float* ltrb);
/* Slice 6: Open closed eyes for the still at `path_utf8`: the frames of the
 * same moment, the AI pack's same-person faces (People must be on), the
 * transfer, and a new file beside the photo. `note_out` gets what happened,
 * for the adjust pane (UTF-8). Reads files and runs the pack's face model:
 * [worker-thread]. */
MV_API mv_status MV_CALL mv_open_closed_eyes(const char* path_utf8, char* note_out, uint32_t cap,
                                             uint32_t* needed);
/* The wand menu's "Improve faces from your photos" (owner 2026-11-04): each
 * face replaced by a clearly better one of the same person from the same
 * moment or their other photos in People, turned the same way, in this
 * photo's light; a new file beside the photo. As mv_open_closed_eyes. */
MV_API mv_status MV_CALL mv_improve_faces(const char* path_utf8, char* note_out, uint32_t cap, uint32_t* needed);
/* docs/plans/edit-refresh.md S3: the faces and eye landmarks of the still at
 * `path_utf8`, the AI pack's eyes_json answer with no candidates
 * (mediaviewer_ai.h: {"faces":[{"x","y","w","h","lm":[10 numbers]}]}, 0..1 of
 * the upright still), for the red-eye ring's snap and Find eyes.
 * MV_ERR_NOT_FOUND without the pack, MV_ERR_INVALID_ARG while People is off.
 * Runs the pack's face model: [worker-thread]. */
MV_API mv_status MV_CALL mv_eyes_json(const char* path_utf8, char* out, uint32_t cap, uint32_t* needed);
/* docs/plans/edit-refresh.md S8: the Faces tool's fix for the still at
 * `path_utf8`: `fix` -1 Do all (each face's best fix), 0 Open eyes, 1 Improve
 * face (addon_media.h face_fix; appended values follow). Only the faces whose
 * boxes the canvas chose change: `boxes` holds `count` x, y, w, h quads (0..1
 * of the upright still, as mv_eyes_json gave them), matched to this run's
 * answer; NULL means every face. The same moment's frames and People's
 * donors as mv_open_closed_eyes, a new file beside the photo ("-eyes.jpg" for
 * Open eyes, else "-faces.jpg"), `note_out` what happened. [worker-thread] */
MV_API mv_status MV_CALL mv_adjust_faces(const char* path_utf8, int32_t fix, const float* boxes, uint32_t count,
                                         char* note_out, uint32_t cap, uint32_t* needed);
/* As mv_adjust_faces, and `written_out` the new file's path ("" when nothing
 * was fixed), so the host opens the result. MV_OK once the fix has run, even
 * when a buffer is short: that buffer is left "" and its `*_needed` says how
 * long it was (calling again would run the fix again). [worker-thread] */
MV_API mv_status MV_CALL mv_adjust_faces_to(const char* path_utf8, int32_t fix, const float* boxes, uint32_t count,
                                            char* note_out, uint32_t cap, uint32_t* needed, char* written_out,
                                            uint32_t written_cap, uint32_t* written_needed);

/* ---------------------------------------------------------------------------
 * Open add-ons (docs/design/25): add-ons from other makers, one `.mvaddon` file
 * each, signed by its publisher. Data only under contribution API 1-2 (themes,
 * settings pages, keymap packs, theme shape):
 * nothing here loads code. They live beside the add-ons above, under their
 * own folder, and neither set of calls sees the other's.
 *
 * The core downloads nothing: the chrome fetches a link into a temporary file
 * and hands its path here, exactly as it hands over a file the user picked.
 * [worker-thread]: every call reads and hashes files. JSON out follows the
 * buffer rule above (cap / needed, MV_ERR_INVALID_ARG when short).
 * ------------------------------------------------------------------------- */

/* The contribution API this host serves (an add-on's manifest declares the
 * range it was written for).  1  themes.  2  settings pages, keymap packs,
 * theme shape (PR 56).  3  scripts, permissions, commands (PR 57).
 * 4  screens; 5  chrome slots and search providers (docs/design/25 §7);
 * 6  the screen `link` node and a button's `copy` (2026-10-19);
 * 7  `opens` on a status item (#512, 2026-10-20);
 * 8  a screen in place "settings", MV_SLOT_PLACE_SETTINGS (2026-10-21);
 * 9  `reveal` on a screen stack (2026-10-28);
 * 10 a surface's "glow" and a progress bar's "glow" look (2026-10-28);
 * 11 `editor_items`, the Video Editor's bar (2026-11-02);
 * 12 a `surface` with "fill" and MV_SLOT_EVENT_RESIZE (2026-11-04);
 * 13 a screen in place "edit", MV_SLOT_PLACE_EDIT (2026-11-04);
 * 14 a progress bar's "detail" and "timed" (2026-11-05);
 * 15 a `text_field` with "secure" (2026-11-14, the Phone access add-on);
 * 16 a `text`'s "symbol" and five more glyphs (2026-11-18, Phone access). */
#define MV_ADDON_CONTRIBUTION_API 16

/* What a package is, for the consent sheet; installs and creates nothing.
 * MV_OK whenever the JSON was written, whatever it says:
 *   {"ok","why","detail","message","sha256","relation":"fresh|update|repair|
 *    downgrade|other_publisher","installed_version","adds","can":[...],
 *    "cannot","id","name","version",
 *    "description","licence","size","update_url",
 *    "publisher":{"name","url","key","fingerprint"},"api":{"min","max"},
 *    "themes":[{"id","name"}],"settings":bool,"keymaps":[{"id","name"}]}
 * The add-on's fields are present whenever its publisher's signature held,
 * so a refusal can still say whose add-on it was. */
MV_API mv_status MV_CALL mv_open_addon_inspect(const char* package_utf8, char* out, uint32_t cap,
                                               uint32_t* needed);

/* Installs the package the user agreed to. `approved_sha256` is the "sha256"
 * mv_open_addon_inspect returned for the sheet that was shown; a file that
 * has changed since is refused ("changed"). {"ok","why","message","id",
 * "version"}. Call it ONCE, with `cap` of 1024 or more (less is
 * MV_ERR_INVALID_ARG and nothing is installed): the ask-for-the-size-first
 * pattern would install twice. */
MV_API mv_status MV_CALL mv_open_addon_install(const char* package_utf8,
                                               const char* approved_sha256, char* out,
                                               uint32_t cap, uint32_t* needed);

/* [{"folder","id","name","version","state":"ok|needs_update|invalid","why",
 *   "description","licence","size","update_url","publisher":{...},
 *   "themes":[{"id","name"}],"settings":bool,"keymaps":[{"id","name"}]}],
 *   re-verified. "[]" when none are installed;
 * the folder is not created. */
MV_API mv_status MV_CALL mv_open_addon_list_json(char* out, uint32_t cap, uint32_t* needed);

/* Removes every version of the add-on in `folder` (the list's "folder"). */
MV_API mv_status MV_CALL mv_open_addon_remove(const char* folder);

/* A theme of an installed, verified add-on, as both chromes read it:
 *   {"addon","id","name","theme":{"font","dark":{"canvas":"#rrggbbaa",...}
 *    |null,"light":{...}|null}}
 * MV_ERR_NOT_FOUND: no such add-on or theme. MV_ERR_CORRUPT: the add-on no
 * longer verifies, and the chrome returns to its default. */
MV_API mv_status MV_CALL mv_open_addon_theme_json(const char* addon_id, const char* theme_id,
                                                  char* out, uint32_t cap, uint32_t* needed);

/* ---- PR 56: declarative contributions (contribution API 2) ---------------
 * Settings pages, keymap packs (docs/design/25 "Settings page", "Keymap").
 * [worker-thread]: each re-verifies the add-on, and a write goes to disk. */

/* The settings page of add-on `addon_id` (an open add-on's dotted id, or a
 * first-party add-on's plain id) with each value folded in, in the order the
 * manifest wrote it:
 *   {"id","title","sections":[{"title","help","items":[{"type":"toggle|
 *    choice|number|text","key","label","help","enabled_by","default","value",
 *    number: "min","max","step","unit"; choice: "options":[{"value","label"}];
 *    text: "max_length","placeholder"}]}]}
 * MV_ERR_NOT_FOUND when the add-on has no page or is not installed. */
MV_API mv_status MV_CALL mv_addon_settings_json(const char* addon_id, char* out, uint32_t cap,
                                                uint32_t* needed);

/* Stores one value from that page (JSON text: true, 15, "english"):
 * {"ok","message"}; "message" says why when it was refused. */
MV_API mv_status MV_CALL mv_addon_setting_set(const char* addon_id, const char* key,
                                              const char* value_json, char* out, uint32_t cap,
                                              uint32_t* needed);

/* Forgets what was chosen on add-on `addon_id`'s page: Remove without "keep
 * its settings". MV_OK when nothing was stored. */
MV_API mv_status MV_CALL mv_addon_settings_forget(const char* addon_id);

/* One keymap pack of an installed open add-on, for the shell to apply:
 *   {"addon","id","name","bindings":[{"command","keys":[...]}]}
 * MV_ERR_NOT_FOUND when the add-on or pack is gone. */
MV_API mv_status MV_CALL mv_open_addon_keymap_json(const char* addon_id, const char* pack_id,
                                                   char* out, uint32_t cap, uint32_t* needed);
/* ---------------------------------------------------------------------------
 * Script add-ons (docs/design/25 §9 A, PR 57, ABI 0.26): installed open add-ons
 * whose manifest has `scripts` run in the core's Lua sandbox, each on a worker
 * of its own, never on the caller's thread. Limits: 64 MB of memory, 100
 * million instructions and 1 s per task; over one, the add-on stops and
 * mv_script_status_json says which and why. No network, no file access
 * beyond the permissions its manifest named (folder.read, thumbnails,
 * selection), read through `session`'s folder model.
 * ------------------------------------------------------------------------- */

/* The shell's listener: called on ANY thread (a script's worker, the reload's)
 * with `what` 1 when a notice is waiting (mv_script_take_notices_json) and 2
 * when an add-on started or stopped (re-read mv_script_commands_json; Settings
 * re-reads mv_script_status_json). It must not block or call back into the
 * core: post to the UI thread and return. NULL stops it. [any-thread] */
MV_API mv_status MV_CALL mv_script_set_listener(void(MV_CALL* listener)(void* user, uint32_t what),
                                                void* user);

/* Stops what runs and starts every installed script add-on that verifies.
 * Reads and hashes files: [worker-thread]. The first call fixes the session
 * whose folder model scripts read. Call it after the chrome is up, never
 * before first pixel. An open add-on installed or removed through
 * mv_open_addon_install / mv_open_addon_remove reloads them by itself. */
MV_API mv_status MV_CALL mv_script_reload(mv_session_t session);

/* Settings "Start again" for one add-on. [worker-thread] */
MV_API mv_status MV_CALL mv_script_restart(const char* addon_id);

/* Quit: every script is told to stop at once, then its worker is joined.
 * A script stops at its next instruction check (every few thousand VM
 * instructions, and inside the library loops that can run long), so this
 * waits that long, not for a task to finish; the workers wind down
 * together. It joins threads: call it at quit, never on the render thread
 * and never from a script's own callback. [any-thread], not [no-block] */
MV_API mv_status MV_CALL mv_script_stop_all(void);

/* The commands of the add-ons running (or starting), for the command table:
 *   [{"addon","id","name","key","modes","payload"}]
 * "key" is a portable label ("Ctrl+Shift+K"). A key that clashes with the
 * base app's is the shell's to drop (shell/commands.h). [any-thread][no-block] */
MV_API mv_status MV_CALL mv_script_commands_json(char* out, uint32_t cap, uint32_t* needed);

/* Runs a command: posts its function to the add-on's worker with
 * `payload_json` (a JSON value; NULL for null) and returns. MV_ERR_BUSY when
 * it could not be posted (stopped, unknown, or its queue full).
 * [any-thread][no-block] */
MV_API mv_status MV_CALL mv_script_run_command(const char* addon_id, const char* command_id,
                                               const char* payload_json);

/* What the shell's command table did with each row's key, for Settings:
 * [{"addon","id","note"}] (shell/commands.h addon_command_notes_json).
 * [any-thread][no-block] */
MV_API mv_status MV_CALL mv_script_set_key_notes(const char* notes_json);

/* For Settings: [{"id","state":"running|starting|stopped","stop":"none|memory|
 * instructions|time|load_error|stopped","message","last_error","memory_peak",
 * "tasks","commands":[{"id","name","key","note"}]}]. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_script_status_json(char* out, uint32_t cap, uint32_t* needed);

/* The lines scripts asked to show (mv.notify), oldest first, each already
 * prefixed with its add-on's name: [{"addon","text"}]. Taken: a second call
 * returns "[]". A short buffer takes nothing. [any-thread][no-block] */
MV_API mv_status MV_CALL mv_script_take_notices_json(char* out, uint32_t cap, uint32_t* needed);

/* The base app's own card watch, for the one-time "Install Import?" hint
 * when a card appears and Import is not installed (docs/design/18). Posts
 * MV_ADDON_EVENT_VOLUME_ARRIVED (payload 1 for removable media, 0 otherwise)
 * to `session`. enable = 0 stops it. Reads nothing on the card. */
MV_API mv_status MV_CALL mv_volume_watch(mv_session_t session, uint32_t enable);

/* The render loop says whether it is presenting frames (panning, zooming,
 * playing, loading). Background add-on work waits between buffers while it
 * is (docs/design/18 "Priority"). [any-thread][no-block] */
MV_API void MV_CALL mv_present_set_busy(uint32_t busy);

#ifdef __cplusplus
}
#endif

#endif /* MEDIAVIEWER_ADDON_H */
