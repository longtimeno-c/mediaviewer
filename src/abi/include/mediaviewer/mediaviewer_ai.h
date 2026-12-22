/* Copyright (C) 2026 longtimeno-c
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The AI pack's interface to the chrome (docs/design/17-local-ai-search.md,
 * Milestone H, PRs 20-24), obtained with
 * mv_addon_api.query(addon, MV_AI_INTERFACE). Both chromes call it: the WinUI
 * AI chrome through function pointers in C#, the SwiftUI AI.bundle through
 * this header. Flat C, POD, status codes (docs/design/14).
 *
 * Rich, read-mostly data (settings, roots, people) crosses as UTF-8 JSON in a
 * caller buffer: `cap` bytes, `needed` reports the full size including the
 * NUL; a short buffer returns MV_ERR_INVALID_ARG with `needed` set and the
 * caller retries. The hot paths (status, results) are POD.
 *
 * Threads: [no-block] returns at once; [worker-thread] may read the index or
 * run the text tower (~10 ms) and belongs off the UI thread. Indexing,
 * searching and the compute self-test run on the add-on's own lowest-priority
 * workers and report through the host completion queue (MV_COMPLETION_ADDON,
 * kinds MV_ADDON_EVENT_AI_*).
 *
 * Privacy (rule 6): paths, queries, embeddings and face data stay in this
 * process and in the add-on's data folder. Nothing here logs one, and the
 * download that installed the pack carried no identifier.
 */
#ifndef MEDIAVIEWER_AI_H
#define MEDIAVIEWER_AI_H

#include <stdint.h>

#include "mediaviewer_addon.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MV_AI_INTERFACE "mv.ai.1"

/* A second export beside mv_addon_get (docs/design/23, the search agent): the same
 * table over the same data folder, read-only. index.db and faces.db open
 * SQLITE_OPEN_READONLY, the text towers only load, nothing is scanned or
 * indexed, and every call that would change the index, the people or the
 * settings returns MV_ERR_UNSUPPORTED_FORMAT. The app stays the one writer;
 * the reader catches up with what it commits. A pack without this symbol
 * predates the reader and must not be loaded by one. Portable: the Mac search
 * agent hosts it today, and a Windows host (a Premiere/Resolve bridge) can
 * load it the same way. */
#define MV_AI_READER_ENTRY_SYMBOL "mv_ai_reader_get"

/* Where inference runs (docs/design/17 "Runtime"). CPU is always underneath. */
typedef enum mv_ai_backend {
  MV_AI_BACKEND_CPU = 0,
  MV_AI_BACKEND_CUDA = 1,      /* Windows vendor piece "ai-cuda" */
  MV_AI_BACKEND_OPENVINO = 2,  /* Windows vendor piece "ai-openvino" */
  MV_AI_BACKEND_COREML = 3     /* macOS, in the Mac Core pack */
} mv_ai_backend;

/* Settings -> Local search -> Compute. */
typedef enum mv_ai_compute {
  MV_AI_COMPUTE_AUTO = 0,
  MV_AI_COMPUTE_CPU_ONLY = 1,
  MV_AI_COMPUTE_CUDA = 2,
  MV_AI_COMPUTE_OPENVINO = 3,
  MV_AI_COMPUTE_COREML = 4
} mv_ai_compute;

/* Settings -> Local search -> Search quality (docs/design/17 PR 20 spike): which
 * tower indexes. Changing it migrates: the old index answers until the new
 * one completes (PR 23). */
typedef enum mv_ai_quality {
  MV_AI_QUALITY_AUTO = 0,      /* High on an accelerated provider, else Fast */
  MV_AI_QUALITY_FAST = 1,      /* CLIP ViT-B/32 */
  MV_AI_QUALITY_HIGH = 2       /* CLIP ViT-L/14 */
} mv_ai_quality;

typedef enum mv_ai_state {
  MV_AI_STATE_IDLE = 0,        /* every enabled root is indexed */
  MV_AI_STATE_INDEXING = 1,
  MV_AI_STATE_PAUSED = 2,      /* the user paused it */
  MV_AI_STATE_YIELDING = 3,    /* waiting for the viewer; see yield_reason */
  MV_AI_STATE_LOADING = 4,     /* loading the model / running the compute self-test;
                                  yield_reason VIEWER while it waits for a quiet viewer */
  MV_AI_STATE_ERROR = 5        /* the model would not load; see provider_fault */
} mv_ai_state;

typedef enum mv_ai_yield {
  MV_AI_YIELD_NONE = 0,
  MV_AI_YIELD_VIEWER = 1,      /* playing, panning, a slideshow, a transition */
  MV_AI_YIELD_BATTERY = 2,     /* on battery below the threshold */
  MV_AI_YIELD_FRAMES = 3       /* the present loop dropped a frame recently */
} mv_ai_yield;

/* The index's search scope. */
typedef enum mv_ai_scope {
  MV_AI_SCOPE_FOLDER = 0,      /* the given folder only (default) */
  MV_AI_SCOPE_TREE = 1,        /* the folder and below */
  MV_AI_SCOPE_ALL = 2          /* every indexed folder */
} mv_ai_scope;

#define MV_AI_KIND_PHOTOS 1u
#define MV_AI_KIND_VIDEOS 2u
/* #354 (docs/plans/document-search.md): documents (PDF, DOCX), indexed only
 * while the "document_files" setting is on, for their words. A result's
 * pts_ms is then the 0-based page that matched. */
#define MV_AI_KIND_DOCUMENTS 4u
/* #355 (docs/plans/audio-search.md): standalone audio files (MP3, M4A, M4P),
 * indexed only while the "audio_files" setting is on. An older chrome's 3
 * still means photos and videos, and 11 photos, videos and audio; ALL widened
 * from 3 to 11 (#355), then to 15 (#354). */
#define MV_AI_KIND_AUDIO 8u
#define MV_AI_KIND_ALL 15u

/* What a search looks for, OR'ed into `kinds` (2026-09-27, audio). None of
 * these set means all three. */
#define MV_AI_FIND_PICTURES 0x10u     /* what a photo or frame shows (CLIP) */
#define MV_AI_FIND_SOUNDS 0x20u       /* what a clip sounds like (CLAP): "dog barking" */
#define MV_AI_FIND_SPEECH 0x40u       /* what is said in a clip (Whisper transcripts) */
#define MV_AI_FIND_TEXT 0x80u         /* the words in a document (#354): keyword match over its
                                         passages. A quoted phrase is matched in documents too,
                                         whatever these bits say */

/* What a folder's VIDEOS are indexed for (Settings "Index videos for", and per
 * folder). Photos are always pictures. Sound needs the ai-audio piece and
 * covers both sounds and speech. */
#define MV_AI_MEDIA_DEFAULT 0u        /* per folder: follow the setting */
#define MV_AI_MEDIA_PICTURES 1u
#define MV_AI_MEDIA_SOUND 2u
#define MV_AI_MEDIA_BOTH 3u

/* What a folder's DOCUMENTS are indexed for (#354; Settings "Documents", and
 * per folder with root_set_documents). The setting "doc_index" is 0 Off, 1
 * Words (the default), 2 Words and pages; a folder's choice is that plus one,
 * with 0 following the setting. Words and pages also finds a document's pages
 * by what they look like (slice D2): its first pages, and any page mostly
 * covered by images, through the picture tower already installed. */
#define MV_AI_DOCS_DEFAULT 0u
#define MV_AI_DOCS_OFF 1u
#define MV_AI_DOCS_WORDS 2u
#define MV_AI_DOCS_PAGES 3u

/* Why a result matched (mv_ai_result.match), a bit set. */
#define MV_AI_MATCH_PICTURE 1u
#define MV_AI_MATCH_SOUND 2u
#define MV_AI_MATCH_SPEECH 4u
/* #291: the file's tags matched (camera, lens, made-with, software, title,
 * caption, keywords, creator); result_snippet is the tag ("Canon EOS R5"). */
#define MV_AI_MATCH_TAGS 8u
/* #406: text the file carries matched (a chapter title or a text subtitle
 * line); result_snippet says which ("Chapter: Birthday cake", "Subtitle:
 * suited and booted") and is shown as it is, unquoted. A document's words
 * (#354) match as this too: the snippet is the passage, pts_ms its page. */
#define MV_AI_MATCH_TEXT 16u

#define MV_AI_STATUS_INDEX_FULL 1u     /* over the index size cap: indexing stopped */
#define MV_AI_STATUS_FACES_ON 2u       /* the People opt-in is on */
#define MV_AI_STATUS_FACES_READY 4u    /* ...and the ai-faces piece is loaded */
#define MV_AI_STATUS_NO_MODELS 8u      /* the Core pack's models failed to load */
#define MV_AI_STATUS_AUDIO_READY 16u   /* the ai-audio piece is loaded (sounds + speech) */
#define MV_AI_STATUS_FIRST_COMPILE 32u /* LOADING, and the model is being prepared for this
                                          machine for the first time (Core ML's first compile,
                                          minutes; later starts read its cache) */
#define MV_AI_STATUS_PEOPLE_RERUN 64u  /* People is re-analysing every photo and clip
                                          (people_reanalyse, or a new face model): see
                                          people_scan_total / _done (2026-10-03) */
#define MV_AI_STATUS_SMALL_FALLBACK 256u /* Auto runs the small tower because the accelerated
                                           provider failed the large one on this machine
                                           (2026-10-05): provider_detail_utf8 says why */
#define MV_AI_STATUS_PEOPLE_SETTLING 128u /* ...every one is analysed: the faces are being
                                             filed into the people (seconds) */
#define MV_AI_STATUS_DOCS_READY 512u   /* the ai-docs piece is loaded (#354 D3): document
                                          words also match by meaning */
#define MV_AI_STATUS_TIER_UNCHOSEN 1024u /* no model tier chosen yet (#482): the add-on's
                                            picker should open; nothing is fetched until one
                                            is (settings_json "tiers", "machine") */
#define MV_AI_STATUS_FETCHING 2048u    /* models of the chosen tier are still arriving
                                          (fetch_state, fetch_done_bytes / _total_bytes):
                                          search opens once the picture tower is verified */
#define MV_AI_STATUS_MODELS_HELD 4096u /* Settings attached the pack without opening the
                                          towers (issue #292, 2026-11-14): folders and
                                          settings are live; search and indexing wait for
                                          the first search or Start indexing */

/* The model downloader (#482 T3): mv_ai_status::fetch_state. */
typedef enum mv_ai_fetch_state {
  MV_AI_FETCH_IDLE = 0,
  MV_AI_FETCH_DOWNLOADING = 1,
  MV_AI_FETCH_WAITING = 2,  /* Hugging Face did not answer: retrying by itself
                               (fetch_retry_seconds); Cancel stays available */
  MV_AI_FETCH_GONE = 3,     /* a pinned file is gone (404): needs an app update */
  MV_AI_FETCH_FAILED = 4,   /* a file never matched its SHA-256 */
  MV_AI_FETCH_DONE = 5
} mv_ai_fetch_state;

/* Settings -> Local search -> the Photos library (issue #72; macOS only):
 * PhotoKit's authorization, as the add-on sees it. */
typedef enum mv_ai_photos_access {
  MV_AI_PHOTOS_UNSUPPORTED = 0,    /* no Photos library source here (Windows) */
  MV_AI_PHOTOS_NOT_DETERMINED = 1, /* never asked: the chrome asks, on a click */
  MV_AI_PHOTOS_DENIED = 2,
  MV_AI_PHOTOS_RESTRICTED = 3,
  MV_AI_PHOTOS_LIMITED = 4,
  MV_AI_PHOTOS_FULL = 5
} mv_ai_photos_access;

/* Sharing an index (2026-09-28, docs/design/17 "Sharing an index"): what an export
 * carries besides the index rows, and what an import takes from a file. */
#define MV_AI_DRY_RUN 1u               /* person_refine_json / people_dedupe_json: look first */
#define MV_AI_ASSIGN_PIN 1u            /* faces_assign: the faces become the user's */
#define MV_AI_ASSIGN_UNDO 2u           /* faces_assign: an undo, putting faces back where they
                                          were: nothing is recorded against where they are
                                          now, and person 0 leaves them unassigned */
#define MV_AI_TRANSFER_PEOPLE 1u       /* face vectors, people and their names: the file
                                          then identifies the people in it. Off by default */
#define MV_AI_TRANSFER_THUMBS 2u       /* the viewer's cached JPEG-512 tiles (never made) */
#define MV_AI_TRANSFER_DOCUMENTS 4u    /* #354 D3 (.mvindex v2): documents with their text
                                          (passages), passage vectors and page pictures: the
                                          file then holds what the documents say. Off by default */

/* Polled by the status line (~4 Hz while visible). [no-block]
 * Append only. The Windows chrome mirrors this field for field as MvAiStatus
 * (src.managed/MediaViewer.Interop/Ai.cs): append a field there too, and list it
 * in tools/abi-layout/main.cpp. CI's ABI smoke test compares the two. */
typedef struct mv_ai_status {
  uint32_t struct_size;
  uint32_t state;              /* mv_ai_state */
  uint32_t yield_reason;       /* mv_ai_yield */
  uint32_t backend;            /* mv_ai_backend actually running */
  uint32_t provider_fault;     /* why Auto / the chosen provider fell back: 0 none,
                                * 1 not in this build, 2 runtime missing (CUDA / cuDNN),
                                * 3 failed, 4 mismatch vs CPU, 5 slower than CPU */
  uint32_t quality;            /* mv_ai_quality in effect (never AUTO) */
  uint64_t assets_total;       /* known in enabled roots */
  uint64_t assets_done;
  uint64_t assets_failed;
  uint64_t frames_indexed;     /* rows searchable now, current model */
  double assets_per_second;    /* measured over the last minute of work; 0 unknown */
  double frames_per_second;
  double eta_low_seconds;      /* a range from completed work; -1 unknown */
  double eta_high_seconds;
  uint64_t index_bytes;        /* index.db + faces.db on disk */
  uint64_t migrate_total;      /* assets a quality change must re-embed; 0 none */
  uint64_t migrate_done;
  uint64_t faces_total;        /* 0 unless Faces is on */
  uint32_t people;             /* clusters */
  uint32_t flags;              /* MV_AI_STATUS_* */
  char active_root_utf8[1024]; /* display only */
  char model_utf8[64];         /* "CLIP ViT-L/14 fp16" */
  /* Audio (2026-09-27): clips to index for sound / speech, and done. */
  uint64_t sound_total;
  uint64_t sound_done;
  uint64_t speech_total;
  uint64_t speech_done;
  /* The Photos library (issue #72, macOS): assets only iCloud has, so nothing
   * local could be indexed (an iCloud-only clip's poster is). Not failed, not
   * pending: counted apart. */
  uint64_t assets_unavailable;
  /* People (2026-10-03, docs/design/17 "People model"): assets the People pass must
   * (re-)analyse with the current face model, and those it has. While
   * MV_AI_STATUS_PEOPLE_RERUN is set this is the re-run's progress. */
  uint64_t people_scan_total;
  uint64_t people_scan_done;
  char people_model_utf8[64];  /* "AdaFace IR-50": the face model in use; "" none */
  /* The opt-in iCloud fetch (2026-10-05, macOS; settings "icloud_videos"): clips
   * only iCloud has are downloaded a couple ahead of the indexer, indexed like a
   * local clip, then deleted. icloud_videos_left counts those not yet indexed
   * from their original (0 with the option off, and on Windows). */
  uint64_t icloud_videos_left;
  uint64_t icloud_videos_fetched;  /* downloaded since the pack started */
  uint32_t icloud_fetch;           /* mv_ai_icloud_fetch */
  float icloud_fetch_progress;     /* the download in progress, 0..1 */
  /* The accelerated provider's own message for provider_fault, or for the large
   * tower's failure under MV_AI_STATUS_SMALL_FALLBACK (2026-10-05), with paths
   * replaced ("<model>", "<path>"). "" when it gave none. Display only. */
  char provider_detail_utf8[256];
  /* Cloud files in indexed folders (2026-10-05; settings "cloud_files"): files
   * OneDrive (Windows) or iCloud Drive (macOS) keeps online-only. They are
   * listed but never read, since reading one downloads it; with the option on
   * a couple at a time are brought down in place, indexed, and made
   * online-only again. cloud_files_left counts those not yet indexed, with
   * the option on or off (so Settings can say "N only in OneDrive"). Read
   * these only when struct_size covers them. */
  uint64_t cloud_files_left;
  uint64_t cloud_files_fetched;    /* brought down and indexed since the pack started */
  uint32_t cloud_fetch;            /* mv_ai_icloud_fetch: the same states */
  float cloud_fetch_progress;      /* the file in progress, 0..1 */
  /* The text passes (2026-10-15): a clip's own text (#406: chapter titles and
   * text subtitles), and text read in pictures by the OS (#403: photos, and
   * the moments a clip's picture pass kept). Assets to do and done, failed and
   * unavailable counted as done, as for sound. text_total is 0 with "read_text"
   * off or no OS reader. While either is short the state is not IDLE. Read
   * these only when struct_size covers them. */
  uint64_t cues_total;
  uint64_t cues_done;
  uint64_t text_total;
  uint64_t text_done;
  /* Documents (#354): PDFs and DOCX files to read for their words, and those
   * read (failed and locked counted as read, as above). docs_locked are
   * password-protected and skipped ("3 protected PDFs skipped"); docs_failed
   * did not open (broken, or no reader for them). 0 while "document_files"
   * is off. Read these only when struct_size covers them. */
  uint64_t docs_total;
  uint64_t docs_done;
  uint64_t docs_locked;
  uint64_t docs_failed;
  /* Page pictures (#354 D2): documents at Words and pages whose words are
   * read, and those whose pages are pictured (failed and locked counted as
   * done). 0 while no folder is at Words and pages. While short the state is
   * not IDLE. Read these only when struct_size covers them. */
  uint64_t pages_total;
  uint64_t pages_done;
  /* Meaning (#354 D3): with the ai-docs piece, documents whose words are read,
   * and those whose passages are embedded by its text model (failed counted
   * as done). 0 without the piece. While short the state is not IDLE. Read
   * these only when struct_size covers them. */
  uint64_t meaning_total;
  uint64_t meaning_done;
  /* Scanned pages (#354 D4): documents whose words are read, and those whose
   * pages with no text layer the OS has read (a document with none is done
   * with its words; failed and locked counted as done). 0 where the OS has
   * no text reader. While short the state is not IDLE. Read these only when
   * struct_size covers them. */
  uint64_t scans_total;
  uint64_t scans_done;
  /* Model tiers (#482): the tier in force ("default", "potato", ...; "" before
   * the pack is read) and the downloader's progress over every file that tier
   * needs for the installed pieces. Read these only when struct_size covers them. */
  char tier_utf8[32];
  uint32_t fetch_state;        /* mv_ai_fetch_state */
  uint32_t fetch_files_done;
  uint32_t fetch_files_total;
  uint32_t fetch_retry_seconds; /* WAITING: the next try, from now */
  uint64_t fetch_done_bytes;
  uint64_t fetch_total_bytes;
} mv_ai_status;

typedef enum mv_ai_icloud_fetch {
  MV_AI_ICLOUD_OFF = 0,            /* the option is off, or there is no Photos library */
  MV_AI_ICLOUD_DOWNLOADING = 1,
  MV_AI_ICLOUD_WAIT_NETWORK = 2,   /* offline, or on an expensive / Low Data network */
  MV_AI_ICLOUD_WAIT_POWER = 3,     /* on battery: downloads wait for power */
  MV_AI_ICLOUD_WAIT_INDEXER = 4,   /* two clips are downloaded and waiting to be indexed */
  MV_AI_ICLOUD_LOW_DISK = 5,       /* under 10 GB free */
  MV_AI_ICLOUD_PAUSED = 6,         /* indexing is paused */
  MV_AI_ICLOUD_DONE = 7,           /* nothing left only in iCloud */
  MV_AI_ICLOUD_RETRY_LATER = 8     /* iCloud did not answer for every clip tried: next launch */
} mv_ai_icloud_fetch;

/* One result: a photo, or the best moment of a clip with the others grouped
 * under it (docs/design/17 "Ranking"). */
typedef struct mv_ai_result {
  uint64_t asset_id;
  int64_t pts_ms;              /* -1 for a photo; a document's page (0-based, #354) */
  float score;                 /* cosine similarity, higher is closer */
  uint32_t kind;               /* MV_AI_KIND_PHOTOS, _VIDEOS, _DOCUMENTS or _AUDIO */
  uint32_t more_in_clip;       /* other matching moments in the same clip */
  uint32_t match;              /* MV_AI_MATCH_*: what matched at pts_ms (picture, sound, speech) */
} mv_ai_result;

typedef struct mv_ai_api {
  uint32_t struct_size;
  uint32_t reserved;
  void* ctx;

  /* ---- state and settings (PR 20, 23) ------------------------------------ */
  mv_status(MV_CALL* status)(void* ctx, mv_ai_status* out);                      /* [no-block] */
  /* {"compute":0..4,"quality":0..2,"pause_on_battery_percent":30,
   *  "battery_override":false, "video_index":1..3 (in effect: an unset choice is Pictures, or Both once
   *  ai-audio is installed), "video_index_setting":0..3, "audio_ready":bool,
   *  "index_cap_bytes":N,"faces":false,"min_score":0.2,"precision":0..4,
   *  "icloud_videos":false (macOS: download iCloud-only clips to index them, 2026-10-05),
   *  "cloud_files":false (fetch online-only OneDrive / iCloud Drive files in indexed folders
   *  to index them, then make them online-only again; 2026-10-05), "cloud_provider":"onedrive" |
   *  "icloud" | "" (none on this platform), "cloud_supported":bool (Windows only: false when
   *  this Windows has no Cloud Files API, before 10 1709; 2026-10-07),
   *  "audio_files":false (index MP3 / M4A / M4P: the chrome forwards File types "Show audio
   *  files" here; #355),
   *  "document_files":false (index PDF / DOCX: the chrome forwards File types "Show
   *  documents" here; #354), "doc_index":0..2 (0 Off, 1 Words, the default, 2 Words and
   *  pages), "pdf_available":bool (the pack's PDFium loaded: PDFs can be read here),
   *  "read_only":bool (loaded through MV_AI_READER_ENTRY_SYMBOL: a second window's reader,
   *  2026-10-07),
   *  "available":{"cuda":bool,"openvino":bool,"coreml":bool},
   *  "models":[{"quality":1,"name":"CLIP ViT-B/32","dim":512},...],
   *  "tier":"default" (the choice, "" = none yet: the picker opens; #482),
   *  "tiers":{...} (the pack's models/tiers.json: every tier with its model names, licences,
   *  download and disk sizes, written by tools/package/ai-models.py),
   *  "machine":{"arch","cores","ram_bytes","free_bytes","chip","accelerator","laptop",
   *  "recommended"} (the local check: computed here, never sent anywhere),
   *  "runtime":"1.30.0"}  [no-block] */
  mv_status(MV_CALL* settings_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);
  /* key: "compute" | "quality" | "pause_on_battery_percent" | "battery_override"
   * | "index_cap_bytes" | "min_score" | "reload" | "icloud_videos" (1 / 0, saved)
   * | "cloud_files" (1 / 0, saved)
   * | "audio_files" (1 / 0, saved; #355: the base app's File types "Show audio files", which
   * each chrome sends when the pack loads and when the toggle changes. On: every enabled root
   * is walked again and its audio files queued. Off: audio results go at once and their rows
   * are deleted)
   * | "document_files" (1 / 0, saved; #354: File types "Show documents", sent as audio_files
   * is. On: every enabled root is walked again and its documents queued. Off: document
   * results go at once and their rows, text included, are deleted)
   * | "doc_index" (0 Off, 1 Words, 2 Words and pages; saved; #354: what folders that follow
   * the setting index their documents for. A change walks every root again: Off drops
   * their documents and their text; below Words and pages drops their page pictures)
   * | "retry_large" (any value: forget that the accelerated provider failed the large tower
   * here, MV_AI_STATUS_SMALL_FALLBACK, and let Auto try it again; 2026-10-05)
   * | "video_index" (MV_AI_MEDIA_*, 0 = Pictures, plus
   * Sound once the ai-audio piece is installed) | "precision" (0 broader .. 2 the calibrated
   * "nothing found" rule, the default .. 4 stricter; out of range clamps; saved; read by each
   * search as it starts, so it needs no reload or re-index, and the chrome re-runs an open
   * search; docs/design/17 "Precision scale"); value: a JSON number. Compute re-creates the
   * sessions (no re-index); quality starts a migration. "reload" (any value)
   * re-reads the installed pieces after one is installed or removed: People
   * (ai-faces) and Sound (ai-audio) are picked up at once, without reopening
   * the picture towers (indexing and search go on); a vendor piece (ai-cuda) carries its own
   * runtime and takes effect the next time the app starts.
   * "battery_override" (1 / 0) is "Index anyway": indexing ignores the
   * pause_on_battery_percent pause (yield_reason BATTERY) for this spell on
   * battery. It is never saved: the machine going back to AC ends it (the next
   * unplug pauses again), as does the app restarting; settings_json reports it
   * as "battery_override":bool. The saved threshold is unchanged.
   * "resume_root" (a root id; 0 = every one) resumes a root held since start because its
   * indexing was left unfinished (issue #299, docs/design/17 "Unfinished roots wait for
   * Resume"): walked first, then indexed from its last committed frame. A root not held is
   * left alone.
   * "tier" (a JSON string: a tier id of settings_json "tiers"; #482): the model tier. Saved;
   * fetches what it needs from Hugging Face (fetch_state), then re-indexes with its towers
   * while the old index answers, and deletes the old tier's files once the new one covers
   * the folders. "fetch_cancel" (any value) stops a download in progress (kept to resume);
   * "fetch_retry" (any value) starts it again. [no-block] */
  mv_status(MV_CALL* set_setting)(void* ctx, const char* key, const char* value_json);
  /* Pause / resume all indexing. [no-block] */
  mv_status(MV_CALL* pause)(void* ctx, uint32_t paused);

  /* ---- remembered roots (PR 21, 23) --------------------------------------- */
  /* [{"id":1,"path":"...","recursive":true,"enabled":true,"assets":N,
   *   "done":N,"frames":N,"bytes":N,"last_scan":unix,
   *   "cloud_only":N (online-only files not yet indexed, 2026-10-05),
   *   "audio":N (the audio files among "assets", folders only; #355),
   *   "docs":0..3 (MV_AI_DOCS_*: the folder's Documents choice; #354), "documents":N (its
   *   documents, not among "assets"), "documents_done":N (read, failed or locked),
   *   "error":"unreadable" (present when the last walk of the folder failed: offline,
   *   moved, no access; the rows are kept),
   *   "held":bool (left unfinished last session, it waits for set_setting "resume_root";
   *   issue #299)}] [worker-thread] */
  mv_status(MV_CALL* roots_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);
  /* "Index this folder" / "... and subfolders": remembers a root and starts
   * work in the background; results become searchable as they commit. A
   * folder already covered returns that root's id. [no-block] */
  mv_status(MV_CALL* index_folder)(void* ctx, const char* dir_utf8, uint32_t recursive,
                                   uint64_t* out_root_id);
  mv_status(MV_CALL* root_set_enabled)(void* ctx, uint64_t root_id, uint32_t enabled);
  mv_status(MV_CALL* root_rescan)(void* ctx, uint64_t root_id);
  /* Forgets the root and deletes its rows (and its faces). [worker-thread] */
  mv_status(MV_CALL* root_remove)(void* ctx, uint64_t root_id);
  /* 0 not covered, 1 covered and indexing, 2 covered and complete. [no-block] */
  mv_status(MV_CALL* folder_coverage)(void* ctx, const char* dir_utf8, uint32_t* out_state);
  /* The viewer opened `dir`: if a root covers it, queue its delta. [no-block] */
  mv_status(MV_CALL* note_folder_opened)(void* ctx, const char* dir_utf8);
  /* Deletes every row and vector (the thumbnail cache is untouched); waits
   * for the indexer to let go. [worker-thread] */
  mv_status(MV_CALL* clear_index)(void* ctx);

  /* ---- search (PR 22, 23) ------------------------------------------------- */
  /* Natural-language query. `scope_dir` may be NULL for MV_AI_SCOPE_ALL.
   * Runs on a worker; MV_ADDON_EVENT_AI_SEARCH_DONE carries the id and the
   * result count. A description nothing answers ("nothing found": the
   * calibrated gate, not the least-bad ten) lists what the rest of the query
   * allows, newest by date created first (#412).
   * The query language (docs/design/17 "Query syntax"): a named
   * person narrows to them, "quoted words" must be said, -x leaves x out,
   * video / photo and in: / before: / after: filter; the kind bits here and
   * the query's must both hold. [no-block] */
  mv_status(MV_CALL* search_text)(void* ctx, const char* query_utf8, const char* scope_dir_utf8,
                                  uint32_t scope, uint32_t kinds, uint64_t* out_search_id);
  /* Find similar: a still (pts_ms = -1) or the frame of a clip at pts_ms,
   * embedded on demand when it was never sampled. [no-block] */
  mv_status(MV_CALL* search_similar)(void* ctx, const char* path_utf8, int64_t pts_ms,
                                     const char* scope_dir_utf8, uint32_t scope, uint32_t kinds,
                                     uint64_t* out_search_id);
  mv_status(MV_CALL* result_count)(void* ctx, uint64_t search_id, uint32_t* out_count);
  mv_status(MV_CALL* result_at)(void* ctx, uint64_t search_id, uint32_t index,
                                mv_ai_result* out);
  mv_status(MV_CALL* result_path)(void* ctx, uint64_t search_id, uint32_t index, char* out_utf8,
                                  uint32_t cap);
  /* The tile: the moment's JPEG in the viewer's cache (made on a miss).
   * [worker-thread] */
  mv_status(MV_CALL* result_thumb)(void* ctx, uint64_t search_id, uint32_t index,
                                   char* out_utf8, uint32_t cap);
  /* Every matching moment of the clip at `path`, in time order: the scrub
   * bar's markers and N / Shift+N. `out_ms` may be NULL to count. */
  mv_status(MV_CALL* clip_matches)(void* ctx, uint64_t search_id, const char* path_utf8,
                                   int64_t* out_ms, float* out_scores, uint32_t cap,
                                   uint32_t* out_count);
  mv_status(MV_CALL* search_release)(void* ctx, uint64_t search_id);

  /* ---- people (PR 24; everything here is inert until faces are on) -------- */
  /* The separate opt-in ("Find people in your photos"). Off deletes every
   * face vector, crop and name at once. [no-block] */
  mv_status(MV_CALL* faces_enable)(void* ctx, uint32_t enable);
  /* [{"id":7,"name":"","faces":42,"cover_face":9,"cover_path":"...","cover_ms":-1,
   *   "cover_box":[x,y,w,h]}]  (box in 0..1 of the image) [worker-thread] */
  mv_status(MV_CALL* people_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);
  /* [{"face":9,"path":"...","pts_ms":-1,"box":[x,y,w,h],"score":0.9}] */
  mv_status(MV_CALL* person_faces_json)(void* ctx, uint64_t person_id, char* out, uint32_t cap,
                                        uint32_t* needed);
  mv_status(MV_CALL* person_rename)(void* ctx, uint64_t person_id, const char* name_utf8);
  /* [worker-thread] */
  mv_status(MV_CALL* person_merge)(void* ctx, uint64_t into_id, uint64_t from_id);
  /* "Not this person": the face leaves the cluster and never rejoins it.
   * [worker-thread] */
  mv_status(MV_CALL* face_reject)(void* ctx, uint64_t face_id);
  /* Split: these faces become a new person. [worker-thread] */
  mv_status(MV_CALL* face_split)(void* ctx, const uint64_t* face_ids, uint32_t count,
                                 uint64_t* out_person_id);
  /* Photos and moments of a person. [no-block] */
  mv_status(MV_CALL* search_person)(void* ctx, uint64_t person_id, const char* scope_dir_utf8,
                                    uint32_t scope, uint64_t* out_search_id);
  /* "This person": the largest face in the still / frame on screen. The
   * search's result count is 0 when no face is found there. [no-block] */
  mv_status(MV_CALL* search_this_person)(void* ctx, const char* path_utf8, int64_t pts_ms,
                                         uint64_t* out_search_id);
  /* The JPEG a face was found in: the still's JPEG-512, or the moment's
   * (made on a miss), for every format the viewer decodes (RAW, HEIC, clips).
   * The chrome crops it in the view with the face's box; no crop is ever
   * written (PR 24 "never ... crops"). people_json's "cover_face" names the
   * cover's face id. [worker-thread] */
  mv_status(MV_CALL* face_thumb)(void* ctx, uint64_t face_id, char* out_utf8, uint32_t cap);

  /* ---- audio (2026-09-27) ------------------------------------------------- */
  /* What a remembered folder's videos are indexed for (MV_AI_MEDIA_*; 0
   * follows Settings "video_index"). Adding Sound queues its clips; removing
   * it keeps what was indexed until the folder is removed. [no-block] */
  mv_status(MV_CALL* root_set_media)(void* ctx, uint64_t root_id, uint32_t media);
  /* The words that matched, for a speech result ("...we are now landing in
   * Lisbon..."), empty otherwise. */
  mv_status(MV_CALL* result_snippet)(void* ctx, uint64_t search_id, uint32_t index, char* out_utf8,
                                     uint32_t cap);

  /* ---- query language (2026-09-28, docs/design/17 "Query syntax") ---------------- */
  /* search_text parses its query in the pack (people, "words said",
   * -exclusions, video / photo, in: / before: / after: file dates), so both
   * chromes mean the same by the same words. This names people for the word
   * being typed; pass the field untrimmed (a trailing space means the word is
   * finished). [{"id":1,"name":"Tristan","completion":"Tristan "}], best
   * first, at most five; the chrome sets the field to `completion` when one
   * is accepted (Tab). [worker-thread] */
  mv_status(MV_CALL* suggest_json)(void* ctx, const char* query_utf8, char* out, uint32_t cap,
                                   uint32_t* needed);

  /* ---- people refinement on request (2026-09-28, docs/design/17 "People refinement") */
  /* "Refine": re-checks every face filed under this person against them and
   * everyone else, in passes, and files the misplaced ones out (to another
   * person, to nobody, or to a new person when several leave together).
   * Faces the user placed (split, named cover, merged) are never moved. Runs
   * only when called; nothing refines People in the background.
   * `out_removed` (may be NULL): faces that left the person. Posts
   * MV_ADDON_EVENT_AI_PEOPLE when anything moved. [worker-thread] */
  mv_status(MV_CALL* person_refine)(void* ctx, uint64_t person_id, uint32_t* out_removed);

  /* ---- appended 2026-09-28 (docs/design/23): an NLE hand-off's clip length -------- */
  /* The length of a result's clip in ms, as the index recorded it; 0 for a
   * still or a clip whose length is not known yet. An FCPXML asset needs it
   * (nle/fcpxml.h). Check struct_size before calling. [worker-thread] */
  mv_status(MV_CALL* result_duration)(void* ctx, uint64_t search_id, uint32_t index,
                                      int64_t* out_ms);
  /* ---- sharing an index (2026-09-28, docs/design/17 "Sharing an index") ---------- */
  /* Writes the index of `root_ids` (NULL / 0: every root) to `dest_utf8` (a
   * .mvindex file, through dest.part), with the MV_AI_TRANSFER_* extras in
   * `flags`. Runs on the pack's own thread while indexing goes on;
   * MV_ERR_BUSY while another export or import is queued or running. Progress
   * and the outcome: transfer_json, MV_ADDON_EVENT_AI_STATUS as it moves and
   * when it ends. [no-block] */
  mv_status(MV_CALL* export_index)(void* ctx, const char* dest_utf8, const uint64_t* root_ids,
                                   uint32_t root_count, uint32_t flags, uint64_t* out_job);
  /* What a file holds, and what an import would do with it here:
   * {"version":1,"created":unix,"from":"macOS arm64","model":"CLIP ViT-L/14",
   *  "picture_usable":true,"adopt_quality":0 (1 / 2: an empty index here takes
   *  the file's Quality), "why_not":"" | "model" (another tower) | "no_models" |
   *  "loading" (the models are not in yet: import decides again once they are),
   *  "people":{"faces":N,"people":N,"ready":bool,"match":bool} | null,
   *  "thumbs":N, "roots":[{"id":1,"name":"2024","path":"/Volumes/photo/2024",
   *  "recursive":true,"assets":N,"exists":bool}]}
   * "exists": that path is a folder on this machine. MV_ERR_UNSUPPORTED_FORMAT:
   * not an index file, or one from a newer pack. [worker-thread] */
  mv_status(MV_CALL* inspect_export)(void* ctx, const char* file_utf8, char* out, uint32_t cap,
                                     uint32_t* needed);
  /* Merges a file into this index. map_json: [{"id":<file root>,"path":"<folder
   * here>"}]; a root left out is not imported. Rows this machine has finished
   * stay; the folders are rescanned afterwards, so a file that differs here is
   * indexed again. Indexing pauses while it runs, and the calls that change
   * folders (index_folder, root_set_enabled, root_set_media, root_remove),
   * clear_index and faces_enable answer MV_ERR_BUSY until it ends rather than
   * wait for it. MV_AI_TRANSFER_PEOPLE turns People on (it needs the ai-faces
   * piece). [no-block] */
  mv_status(MV_CALL* import_index)(void* ctx, const char* file_utf8, const char* map_json,
                                   uint32_t flags, uint64_t* out_job);
  /* The last export / import: {"id":1,"kind":"export"|"import","running":bool,
   *  "done":bool,"status":<mv_status>,"fraction":0.4,"outcome":{counts} | null}
   * [no-block] */
  mv_status(MV_CALL* transfer_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);
  /* Stops the running export (its .part is removed) or import (what it had
   * not committed is rolled back). [no-block] */
  mv_status(MV_CALL* transfer_cancel)(void* ctx);

  /* ---- the Photos library (issue #72; macOS) ------------------------------ */
  /* The system Photos library (iCloud Photos included) as one more remembered
   * root. Read-only and local-only: PhotoKit is asked with network access off,
   * nothing is written to the library, and an iCloud-only original is counted
   * in assets_unavailable, never downloaded. Its root has "path":"photos:",
   * "kind":"photos", "access" and "unavailable" in roots_json. Its results'
   * paths are "photos:<localIdentifier>": not files. result_thumb and
   * face_thumb answer that key for a still (the chrome draws it from
   * PhotoKit); scope_dir "photos:" scopes a search to the library.
   * The add-on never raises the permission prompt: the chrome asks first (a
   * click), then calls this. MV_ERR_PERMISSION_DENIED until access is
   * granted; MV_ERR_UNSUPPORTED_FORMAT where there is no Photos library
   * source. [no-block] */
  mv_status(MV_CALL* index_photos_library)(void* ctx, uint64_t* out_root_id);
  /* mv_ai_photos_access. [no-block] */
  mv_status(MV_CALL* photos_access)(void* ctx, uint32_t* out_access);

  /* ---- people in the open folder (2026-09-28, docs/design/17 "People in the open folder") */
  /* people_json narrowed to `scope_dir` and `scope` (mv_ai_scope, as
   * search_text takes them): the people with a face in a photo or clip there.
   * "faces" counts their faces there and "cover_*" is the clearest of those;
   * a person with none is left out. Which people qualify at all (the minimum
   * faces, or a name) is judged over the whole index, so a folder never
   * shows a cluster Everywhere would not. NULL / MV_AI_SCOPE_ALL is
   * people_json. [worker-thread] */
  mv_status(MV_CALL* people_in_json)(void* ctx, const char* scope_dir_utf8, uint32_t scope, char* out,
                                     uint32_t cap, uint32_t* needed);

  /* ---- merge duplicates on request (2026-10-03, docs/design/17 "Merge duplicates") */
  /* "Merge duplicates": person_refine's check for everyone at once (misfiled
   * faces move, unassigned faces join or regroup), then people whose faces
   * vouch for each other become one: an unnamed person into a named one, two
   * unnamed into the larger, two with the same name into the larger. Two
   * people named differently are never merged; nor a pair a split kept
   * apart, nor one whose face was rejected from the other. Pins nothing.
   * Runs only when called. `out_merged` / `out_moved` (may be NULL): people
   * merged away, faces that moved. Posts MV_ADDON_EVENT_AI_PEOPLE when
   * anything changed. [worker-thread] */
  mv_status(MV_CALL* people_dedupe)(void* ctx, uint32_t* out_merged, uint32_t* out_moved);

  /* ---- re-analysing people (2026-10-03, docs/design/17 "People model") ---------- */
  /* "Re-analyse faces": every photo and clip is analysed again with the face
   * model the pack carries now, in the background like any People pass. A
   * face found where one was before keeps its person, name, pin and "not
   * this person" (so a new model inherits the user's people); a new face
   * waits. When every asset is done the pack settles once: it re-checks every
   * person's faces with the new vectors (the user's pinned faces never move),
   * files the waiting faces into the people they match, groups the rest, and
   * merges people that turn out to be one. Progress: mv_ai_status
   * MV_AI_STATUS_PEOPLE_RERUN / _SETTLING and people_scan_*. The same happens
   * by itself when a pack update brings a new face model. MV_ERR_INVALID_ARG
   * while People is off or its piece is not loaded. Posts
   * MV_ADDON_EVENT_AI_PEOPLE as faces move. [no-block] */
  mv_status(MV_CALL* people_reanalyse)(void* ctx);

  /* ---- the index's coordinates (#398, docs/design/17 "Places over the index") -- */
  /* Every indexed asset whose tags gave coordinates (assets.lat / lon, schema
   * 4), in id order: `path_utf8` the asset's key, `location.has` =
   * MV_ADDON_LOCATION_HAS. #606: a GoPro or DJI clip's row is followed by
   * its route (schema 11's tracks, at most 128 points), one row a point under
   * the same path with MV_ADDON_LOCATION_HAS | MV_ADDON_LOCATION_ROUTE_POINT. Reads
   * index.db only, never a file; the index is locked for one batch's SELECT
   * (512 rows), never while `visit` runs, so indexing goes on between
   * batches. `visit` returning 0 stops it: MV_ERR_CANCELLED. The host serves
   * this to other add-ons as the host table's locations_of_index (Places'
   * `place:` over the whole index). Works through the reader door too.
   * Appended: read it only when `struct_size` covers it and the pointer is
   * non-NULL. [worker-thread] */
  mv_status(MV_CALL* each_location)(void* ctx, mv_addon_location_fn visit, void* user);

  /* ---- documents (#354, docs/plans/document-search.md) ----------------------------- */
  /* What a remembered folder's documents are indexed for (MV_AI_DOCS_*; 0
   * follows Settings "doc_index"). Off drops the folder's documents and their
   * text at once (a walk), on queues them; below MV_AI_DOCS_PAGES drops their
   * page pictures. Appended: read it only when
   * `struct_size` covers it and the pointer is non-NULL. [no-block] */
  mv_status(MV_CALL* root_set_documents)(void* ctx, uint64_t root_id, uint32_t docs);

  /* ---- eyes open (docs/plans/edit-adjust.md slice 6; owner 2026-11-02) ----------- */
  /* The faces in the still `path_utf8` and, for each, the faces of the same
   * person in `candidates_utf8` (paths, one a line: the host picks the frames
   * of the same moment): the People face model's embedding, cosine at or
   * over its same_person. Owner call 2026-11-02: face data may serve this
   * edit (docs/design/12). JSON:
   *   {"faces":[{"x":,"y":,"w":,"h":,"lm":[10 numbers],"person":id,
   *              "name":"Anna","photos":37,
   *              "donors":[{"path":"…","lm":[…],"sim":0.83}, …]}, …]}
   * Boxes and the five landmarks (right eye, left eye, nose, mouth corners;
   * x, y) are 0..1 of the upright still; donors best first; "person" is the
   * People cluster the face matches, 0 for none; for a match, "photos" counts
   * People's other stills of them and "name" is theirs when they have one
   * (docs/plans/edit-refresh.md S8, appended keys). Reads the stills through the
   * host; writes nothing. MV_ERR_INVALID_ARG while People is off or its piece
   * is not loaded. Appended: read it only when `struct_size` covers it and
   * the pointer is non-NULL. [worker-thread] */
  mv_status(MV_CALL* eyes_json)(void* ctx, const char* path_utf8, const char* candidates_utf8, char* out,
                                uint32_t cap, uint32_t* needed);
  /* ---- correcting people (2026-11-02, docs/design/17 "Correcting people") ---------- */
  /* Appended: read each only when `struct_size` covers it and the pointer is
   * non-NULL. Every write posts MV_ADDON_EVENT_AI_PEOPLE. */
  /* "Move to": these faces are `person_id` (an existing person): each leaves
   * the person it was in for good (as "not this person"), and any "not this
   * person" from `person_id` is withdrawn. MV_AI_ASSIGN_PIN makes them the
   * user's: anchors the refinement never moves. MV_AI_ASSIGN_UNDO is a
   * chrome's Undo of its last action (a move, a reject, a Yes on an unknown
   * face): the faces go back with no "not this person" recorded against
   * where they are now, and `person_id` 0 returns them to nobody.
   * MV_ERR_INVALID_ARG for a face or person that does not exist. [worker-thread] */
  mv_status(MV_CALL* faces_assign)(void* ctx, const uint64_t* face_ids, uint32_t count, uint64_t person_id,
                                   uint32_t flags);
  /* "Yes, this is <name>" (1) / "Unpin" (0): a face's place becomes the
   * user's, or not. Faces filed under nobody are left alone. [worker-thread] */
  mv_status(MV_CALL* faces_pin)(void* ctx, const uint64_t* face_ids, uint32_t count, uint32_t pinned);
  /* face_reject for several faces at once, and what became of them: each
   * leaves its person for good, with the frames of the same clip in that
   * person that are the same face, and is filed under another existing
   * person it clearly matches, else nobody (never a new person of its own).
   * {"unassigned":N,"spread":N,"to":[{"id":7,"name":"Ben","faces":2}],
   *  "faces":[{"face":9,"from":3,"to":7,"pinned":false}]}
   * ("spread": frames that went with them; "faces": every face that left,
   * those frames included, with the person it left and whether it was
   * pinned, so an Undo can put each back with faces_assign and
   * MV_AI_ASSIGN_UNDO). [worker-thread] */
  mv_status(MV_CALL* faces_reject_json)(void* ctx, const uint64_t* face_ids, uint32_t count, char* out,
                                        uint32_t cap, uint32_t* needed);
  /* person_rename, pinning `cover_face` (0: the grid's cover), the face the
   * user saw when naming, unless it is not this person's or too poor to be
   * an anchor. [worker-thread] */
  mv_status(MV_CALL* person_rename_cover)(void* ctx, uint64_t person_id, const char* name_utf8,
                                          uint64_t cover_face);
  /* person_merge with the covers the user saw (0: the grid's), and a token
   * person_merge_undo takes (`out_undo` may be NULL). [worker-thread] */
  mv_status(MV_CALL* person_merge_covers)(void* ctx, uint64_t into_id, uint64_t from_id, uint64_t cover_into,
                                          uint64_t cover_from, uint64_t* out_undo);
  /* Puts a merge of this session back: the faces still in `into` return to
   * the person they came from, with its id, name, pins and corrections.
   * MV_ERR_NOT_FOUND when it can no longer be undone. [worker-thread] */
  mv_status(MV_CALL* person_merge_undo)(void* ctx, uint64_t token);
  /* A person's faces for its sheet, doubtful first:
   * [{"face":9,"path":"...","pts_ms":-1,"box":[x,y,w,h],"score":0.9,"pinned":false,
   *   "quality":0.6,"support":0.42,"rival":0.31,"rival_id":12,"rival_name":"Ben",
   *   "check":true,"doubtful_pin":false}]
   * support: how well the person's own faces vouch for it (-1: nothing to go
   * by); rival: the best other person's (-1: nobody near); check: worth the
   * user's look (low or contested support, or a pin that agrees with none of
   * the person's other pins). [worker-thread] */
  mv_status(MV_CALL* person_review_json)(void* ctx, uint64_t person_id, char* out, uint32_t cap,
                                         uint32_t* needed);
  /* Unknown faces: unassigned faces clear enough to name, in the order the
   * user answers best: suggested for a named person first (surest first),
   * then for anyone, then the clearest; each with the person it most
   * resembles (0: nobody near). The order is kept between pages until the
   * people change.
   * {"total":N,"faces":[{"face":..,"path":..,"pts_ms":..,"box":[..],"quality":..,
   *   "suggest":7,"suggest_name":"Anna","score":0.27}]}  `limit` <= 200. [worker-thread] */
  mv_status(MV_CALL* unknown_faces_json)(void* ctx, uint32_t offset, uint32_t limit, char* out, uint32_t cap,
                                         uint32_t* needed);
  /* "Might also be <name>": unnamed people and unknown faces that resemble
   * this person, best first, at most `limit` of each; never one kept apart
   * from it (a split, a rejection, a photo together).
   * {"people":[{"id":..,"score":..,"faces":N,"cover_face":..,"cover_path":..,
   *   "cover_ms":..,"cover_box":[..]}],"faces":[{"face":..,..,"score":..}]} [worker-thread] */
  mv_status(MV_CALL* person_suggest_json)(void* ctx, uint64_t person_id, uint32_t limit, char* out, uint32_t cap,
                                          uint32_t* needed);

  /* ---- Refine / Merge duplicates in detail (2026-11-02, docs/design/17) ------------ */
  /* person_refine, saying which faces left and where. MV_AI_DRY_RUN looks
   * first: nothing changes, and a face that would start a new person names
   * its "group" (1..). For real, "to" is the person each face went to (0:
   * nobody); an Undo puts each back with faces_assign(MV_AI_ASSIGN_UNDO).
   * {"dry":false,"removed":N,"faces":[{"face":..,"path":..,"pts_ms":..,"box":[..],
   *   "why":"move|evict|regroup","to":7,"group":0,"to_name":"Ben"}]}
   * A real run's answer is kept for the buffer retry (it is not run twice).
   * Appended: check struct_size. [worker-thread] */
  mv_status(MV_CALL* person_refine_json)(void* ctx, uint64_t person_id, uint32_t flags, char* out, uint32_t cap,
                                         uint32_t* needed);
  /* people_dedupe, saying who merges into whom. MV_AI_DRY_RUN looks first
   * (nothing changes; the faces the check would move are counted, not
   * moved). For real, each merged person carries an "undo" token for
   * person_merge_undo.
   * {"dry":true,"merged":N,"moved":N,"merges":[{"into":3,"into_name":"Anna","into_faces":40,
   *   "cover_face":..,"cover_path":..,"cover_ms":..,"cover_box":[..],
   *   "from":[{"id":9,"name":"","faces":4,"cover_face":..,..,"undo":0}]}]}
   * Appended: check struct_size. [worker-thread] */
  mv_status(MV_CALL* people_dedupe_json)(void* ctx, uint32_t flags, char* out, uint32_t cap, uint32_t* needed);

  /* ---- faces of a picture (docs/plans/edit-refresh.md S10, Restore faces) --------- */
  /* The faces the People model finds in `rgb` (width x height, 8-bit RGB,
   * `stride` bytes a row) and, when `other_rgb` is given (the same size and
   * stride: that picture changed, Enhance's restored faces), for each face
   * the cosine of its embedding to the face of `other_rgb` whose centre is in
   * its box ("sim", -1 when there is none). JSON:
   *   {"faces":[{"x":,"y":,"w":,"h":,"score":,"lm":[10 numbers],"sim":}, …]}
   * Boxes and landmarks as eyes_json's, 0..1 of the picture; "sim" only with
   * `other_rgb`. Reads no file and keeps nothing (owner call 2026-11-02: face
   * data may serve an edit). At most 16384 a side and 100 megapixels.
   * MV_ERR_INVALID_ARG while People is off or its piece is not loaded, or
   * when `cap` is short (`*needed` says how much). Appended: read it only
   * when `struct_size` covers it and the pointer is non-NULL. [worker-thread] */
  mv_status(MV_CALL* faces_json)(void* ctx, const uint8_t* rgb, uint32_t width, uint32_t height, uint32_t stride,
                                 const uint8_t* other_rgb, char* out, uint32_t cap, uint32_t* needed);
  /* ---- phone access (docs/plans/mobile.md §5, §6) --------------------------------- */
  /* Builds a catalogue generation beside the index and delivers it to
   * `destination_utf8`/.mediaviewer, on the pack's own thread while indexing goes
   * on. MV_ERR_BUSY while one runs. Appended: read each only when `struct_size`
   * covers it and the pointer is non-NULL. [no-block] */
  mv_status(MV_CALL* phone_publish)(void* ctx, const char* destination_utf8);
  mv_status(MV_CALL* phone_cancel)(void* ctx);
  /* {"running","phase","fraction","error","destination","generation","published","assets"} */
  mv_status(MV_CALL* phone_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);
  /* Setting a phone up: one JSON request {"do":...}, run on the pack's own
   * thread, watched through phone_link_json (docs/plans/mobile.md §7.2, §7.4).
   * Appended: read each only when `struct_size` covers it and it is non-NULL.
   * [no-block] */
  mv_status(MV_CALL* phone_link)(void* ctx, const char* request_json);
  mv_status(MV_CALL* phone_link_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);

  /* ---- timeline, on this day, trips (#814, #815; docs/design/17 "Timeline") ------- */
  /* Appended after phone_link_json: read each only when `struct_size` covers it and the
   * pointer is non-NULL. Photos and clips only (`kinds` MV_AI_KIND_PHOTOS / _VIDEOS; 0: both),
   * scoped as search_text's. A day is the capture time's own calendar day (the camera's wall
   * clock; no time-zone conversion), `yyyymmdd`; an item with no trustworthy capture time is in
   * "undated", never on the day it was indexed.
   * timeline_json: {"total":N,"undated":{"count":N,"cover":id},
   *                 "days":[[20240614,12,1234],...]}  newest first, [day, count, cover id];
   *                 months and years are the caller's sums. [worker-thread] */
  mv_status(MV_CALL* timeline_json)(void* ctx, const char* scope_dir_utf8, uint32_t scope, uint32_t kinds,
                                    char* out, uint32_t cap, uint32_t* needed);
  /* The items of some days, newest first (undated ones last), every one of them:
   * {"paths":["..."],"ids":[..],"days":[yyyymmdd or 0 for No date, ..]}, to open as a list. `ranges_utf8`: "20240601-20240630,20230614"
   * (inclusive; a lone day stands for itself), "none" for the undated. MV_ERR_INVALID_ARG for
   * ranges that do not parse. [worker-thread] */
  mv_status(MV_CALL* timeline_items_json)(void* ctx, const char* ranges_utf8, const char* scope_dir_utf8,
                                          uint32_t scope, uint32_t kinds, char* out, uint32_t cap,
                                          uint32_t* needed);
  /* On this day and trips, computed here from the index (nothing is sent anywhere):
   * {"today":20261214,"places":true,
   *  "on_this_day":[{"day":20251214,"count":3,"cover":id}],          newest year first
   *  "trips":[{"first":20240601,"last":20240607,"days":7,"count":80,"cover":id,
   *            "name":"Lisbon"}]}                                    newest first
   * `today` is the caller's local calendar day. A trip's name comes from the Places add-on's
   * labels; "" when it has none or Places is not installed ("places" false), and the chrome
   * names the trip by its dates. MV_ERR_INVALID_ARG for a `today` that is not a day.
   * [worker-thread] */
  mv_status(MV_CALL* moments_json)(void* ctx, int32_t today, const char* scope_dir_utf8, uint32_t scope,
                                   uint32_t kinds, char* out, uint32_t cap, uint32_t* needed);
  /* An item's tile by asset id (timeline_json's covers), as result_thumb's: the JPEG in the
   * viewer's cache, made on a miss. MV_ERR_NOT_FOUND for an id no longer indexed. [worker-thread] */
  mv_status(MV_CALL* asset_thumb)(void* ctx, int64_t asset_id, char* out_utf8, uint32_t cap);
  /* ---- albums (docs/plans/albums.md §1) --------------------------------------------- */
  /* Appended: read only when `struct_size` covers it and it is non-NULL. The indexed files of
   * exactly `size` bytes, so an album finds a file again after a rename or a move:
   * {"files":[{"path":"...","taken":wall_seconds or 0}]}, at most 4096. [worker-thread] */
  mv_status(MV_CALL* assets_of_size_json)(void* ctx, uint64_t size, char* out, uint32_t cap, uint32_t* needed);
  /* Appended, as above. Suggested albums (docs/plans/albums.md §8): the people, places, events and
   * recent highlights the index suggests, computed in the background (never on the caller's
   * thread; the first call starts it and answers "computing"). Every one is offered, answered or
   * not; mv_albums_call filters out the answered ones.
   * {"state":"ready|computing","suggestions":[{"kind","first","last","place","people":[..],
   *  "name","reason","items":[openable paths],"cover":index}]}. [worker-thread][no-block] */
  mv_status(MV_CALL* album_suggestions_json)(void* ctx, char* out, uint32_t cap, uint32_t* needed);


  /* ---- sensitive content (#833) ----------------------------------------------------- */
  /* The pictures to blur now (Settings "sensitive" on; the answering tower's
   * scores under "sensitive_level"; a person's marks over both): each index
   * path once, sorted, then MV_OK. Nothing while the setting is off. Copies
   * a set the pack keeps in memory: no file, no SQL, no lock held while
   * `visit` runs. `visit` returning 0 stops it: MV_ERR_CANCELLED.
   * `*out_generation` (optional) is the set's generation, which
   * sensitive_generation also gives: it moves whenever the set may have
   * changed, and the pack posts MV_ADDON_EVENT_AI_SENSITIVE then. It is 0
   * while the setting is off (the app offers no sensitive commands then). The set
   * never leaves the machine and is never counted on screen. Marks go
   * through set_setting: "sensitive_mark" {"path", "state": 1 blur, 0 not
   * sensitive, -1 forget} and "sensitive_forget" (every mark). Appended after album_suggestions_json:
   * read each only when `struct_size` covers it and it is non-NULL.
   * [any-thread][no-block] */
  mv_status(MV_CALL* each_sensitive)(void* ctx, mv_addon_path_fn visit, void* user, uint64_t* out_generation);
  uint64_t(MV_CALL* sensitive_generation)(void* ctx);

  /* ---- Clear-out (#832, docs/design/17 "Clear-out") -------------------------------- */
  /* Likely junk in named piles, and the person's yes / no. One JSON request,
   * one JSON answer; nothing here moves, bins or writes a file (the bin is
   * the final summary's, S3). Requests ("session" is the chrome's id for one
   * review; "dir" / "scope" as search_text's, none = every indexed folder):
   *   {"do":"summary","dir":"","scope":2,"session":"s"} ->
   *     {"piles":[{"id":"likely_junk","count":N,"bytes":N,"sample":[key x6]}],
   *      "protected":N,"protected_by":{"favourite":N,...},"staged":N,"staged_bytes":N,
   *      "looks":bool (the picture tower answered the looks prompts)}
   *   {"do":"pile","pile":"old_screenshots","offset":0,"limit":100,...} ->
   *     {"pile":"..","total":N,"items":[{"id","key","kind":"photo"|"video","bytes","w","h",
   *      "ms","when","score":0..1,"screen":"iPhone 15","reasons":[..],"piles":[..]}]}
   *     (best first; decided items and this session's skips left out)
   *   {"do":"decide","key":"..","decision":"keep"|"bin"|"skip","pile":"..","session":"s"}
   *   {"do":"undo","session":"s"} -> {"key":".."|null}  (any number of times)
   *   {"do":"keep_pile","key":"..","pile":"..","keep":true}  (this pile in the item's place)
   *   {"do":"keep_like","key":"..","keep":true}  (ones that look like it)
   *   {"do":"rules"} -> {"piles":[{"place","pile"}],"like":[key]}
   *   {"do":"staged"} -> {"items":[{"key","pile","place","bytes","gone","changed"}],"bytes":N}
   *   {"do":"forget","keys":[..]}
   * A request it does not understand answers {"error":".."} with MV_OK. A
   * call answered MV_ERR_INVALID_ARG for a short buffer, asked again at once
   * with the same request, gets the answer made for it (a decision is never
   * made twice). The read-only door answers reads only. Appended after
   * sensitive_generation (#833): read it only when `struct_size` covers it and it is non-NULL. [worker-thread] */
  mv_status(MV_CALL* clearout_json)(void* ctx, const char* request_json, char* out, uint32_t cap,
                                    uint32_t* needed);
} mv_ai_api;

#ifdef __cplusplus
}
#endif

#endif /* MEDIAVIEWER_AI_H */
