// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// index.db (docs/design/17 "Index store"): remembered roots, the assets under them,
// per-model progress (resumable per asset), and the sampled frames with their
// embeddings. A separate SQLite file in the add-on's data folder, so clearing
// the index can never touch the thumbnail cache, and vice versa.
//
//   roots(id, path, recursive, enabled, last_scan_at)
//   assets(id, path, root_id, mtime, size, kind, duration_ms, seen, cloud)   key: path;
//        a changed (mtime, size) drops the asset's frames and re-queues it
//   progress(asset_id, spec, state, resume_ms, tries, indexed_at)     key: (asset, spec)
//   frames(id, asset_id, spec, pts_ms, pts_tb, tb_num, tb_den, flags, generic, scale, emb)
//   speech(id, asset_id, spec, start_ms, end_ms, text)                  -- schema 2 (audio)
//   meta(key, value)
//
// Photos library (issue #72, macOS): a root whose path is "photos:" holds the
// system library's assets, each keyed "photos:<localIdentifier>"
// (photos_source.h). No schema change: the key scheme is the source. Its
// progress may be `unavailable` (4): only iCloud has the asset, so there was
// nothing local to embed; it is neither done nor failed, and it re-queues once
// the engine finds the original on this Mac (unavailable_assets, then
// requeue_unavailable for those).
//
// Schema 2 (2026-09-27, audio): roots.media says what a folder's videos are
// indexed for (MV_AI_MEDIA_PICTURES / _SOUND; 0 follows the default), sound
// embeddings are frames rows under the CLAP spec, and transcripts live in
// `speech`. A schema-1 index is upgraded in place.
//
// Schema 4 (#291, docs/design/17 "Schema 4"): assets gain tags (0 until read),
// taken_at, lat, lon, camera, lens, made_with, ai, and place / country /
// region (NULL: place names come from the Places add-on at query time), and
// an FTS5 asset_text(rowid = asset id, text = the folded search fields). One
// transaction, as every step: a kill in it leaves schema 3.
//
// Schema 5 (#405): assets gain rating, label, iso, aperture_x100, focal_mm,
// shutter_den and shutter_us (NULL until read). `tags` becomes a level: 1 =
// schema 4's facts read, 2 = these too (kTagsLevel), so the backfill reads a
// schema-4 row once more for them and never a row that has them.
//
// Schema 6 (#406): cues(id, asset_id, start_ms, end_ms, kind, text), a clip's
// own chapter titles and text subtitle lines. No spec: the text is the
// file's, not a model's; a changed (mtime, size) drops the asset's rows. Its
// progress is a progress row under kCueSpec, so a kill resumes it.
//
// Schema 7 (#407): assets gain motion, motion_mtime, motion_size and
// motion_cloud: a Live Photo still's paired movie, whose frames are stored on
// the still's id with their pts_ms. A changed partner (added, gone, edited,
// brought down from the cloud) drops those frames and re-queues the motion
// alone (progress back to partial); the still keeps its row.
//
// Schema 8 (#355): no table change; assets.kind 4 is an audio file (MP3, M4A,
// M4P), indexed only while the pack's "audio_files" setting is on. Its cover
// art is a frame at pts_ms -1 like a photo's; its tags go through the same
// backfill. Turning the setting off deletes every kind-4 asset (remove_kind).
//
// Schema 9 (#354): assets.kind 3 is a document (PDF, DOCX), walked only while
// the pack's "document_files" setting is on and its root's Documents choice
// (roots.docs, MV_AI_DOCS_*; 0 follows "doc_index") is not Off. Its text is
// `passages(id, asset_id, spec, page, ord, text)`, a few sentences each with
// the page that shows them, and `passage_text(rowid = passage id, words)`, the
// folded words the keyword search matches (FTS5, else a plain table). Its
// progress is under kDocTextSpec; a password-protected file is `locked` (5):
// neither done nor failed, never retried, counted apart.
//
// D2 (#354, no schema change): a document's page pictures are frames rows
// under the picture model's spec with pts_ms the 0-based page and kFramePage
// in flags, and their progress is under doc_page_spec(that spec). They exist
// only for documents whose level is Words and pages (2).
//
// Schema 10 (#354 D3): `passage_vecs(passage_id, spec, generic, scale, emb)`,
// a passage's vector under the Documents piece's text model, int8 with a
// per-vector scale like frames, and its best cosine against the model's
// generic prompts. Progress is under that model's spec, after kDocTextSpec;
// a passage that goes (a changed file, a resumed read) takes its vectors
// with it (ON DELETE CASCADE).
//
// Schema 11 (#606): `tracks(asset_id, points)`, a GoPro or DJI clip's GPS
// route from its telemetry, at most kTrackPoints points evenly spaced along
// it, as int32 microdegree pairs (lat, lon) little-endian in one BLOB. The
// asset's own lat / lon stay its first fix. Filled by the tag backfill at
// level 3 (kTagsLevel) from the host's route_of, only for files whose tag
// facts say they have a route; the step leaves every non-clip row at level 3
// so only clips are read again. An asset that goes takes its track.
//
// Schema 12: tags level 4 puts a clip's (and an audio file's) header length
// in assets.duration_ms, so the phone's catalogue knows it before the content
// pass reaches the clip. No new column; the step moves every level-3 row that
// has nothing to add (not a clip or audio, or a length already known) to 4,
// so only clips without a length are read again.
//
// docs/design/17 sketches one assets row per (path, mtime, size, spec); progress is
// that row's per-model half, so two models' vectors live side by side while
// a quality change migrates (PR 23: "old index kept until the new one
// completes"). `emb` is int8 with a per-vector scale (0.5 KB a frame at 512
// dims; the PR 20 spike measured <= 0.5 recall points lost). Paths stay in
// this file on this machine and never reach a log (rule 6). One connection,
// serialised; every call is a worker-thread call.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "core/result.h"

struct sqlite3;

namespace mv::ai {

// An sqlite3_open_v2 URI (SQLITE_OPEN_URI) for a database nothing can ever
// change, in a generation the publisher signed (docs/plans/mobile.md §5):
// immutable=1 takes no locks and looks for no journal.
[[nodiscard]] inline std::string immutable_uri(const std::string& path_utf8) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out = "file:";
  for (const char ch : path_utf8) {
    const auto c = static_cast<unsigned char>(ch);
    if (c == '?' || c == '#' || c == '%' || c == ' ' || c < 0x20) {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0xF];
    } else {
      out += ch;
    }
  }
  return out + "?immutable=1";
}

// 3: a document (#354, schema 9); 4: an audio file (#355, schema 8).
enum class asset_kind : std::uint8_t { photo = 1, video = 2, document = 3, audio = 4 };
// `locked` (#354): a password-protected document. Not retried, not failed.
enum class work_state : std::uint8_t { pending = 0, partial = 1, done = 2, failed = 3, unavailable = 4, locked = 5 };

struct root_row {
  std::int64_t id = 0;
  std::string path;
  bool recursive = false;
  bool enabled = true;
  std::int64_t last_scan_at = 0;
  std::uint32_t media = 0;  // MV_AI_MEDIA_* for its videos; 0 = the default
  std::uint32_t docs = 0;   // #354: MV_AI_DOCS_* for its documents; 0 = the default
};

// Which assets a work track covers: photos (the picture track only), and
// videos whose root's media (or the default, for 0) includes `media_bit`.
struct track_filter {
  bool photos = true;
  std::uint32_t media_bit = 1;
  std::uint32_t default_media = 1;
  std::int64_t skip_root = 0;  // a root to leave out (the Photos library while access is off)
  // Roots held until the user resumes them (issue #299, engine_options::
  // hold_unfinished): left out of the work and of the counts.
  std::vector<std::int64_t> held;
  // #354: documents whose root's level (MV_AI_DOCS_* - 1, or `default_docs`,
  // the "doc_index" setting, for a root that follows it) is at least this:
  // 1 words, 2 words and pages. 0: no document is on the track.
  std::uint32_t docs_min = 0;
  std::uint32_t default_docs = 1;
};

// #354: the progress spec of a document's text pass (no model: the text is
// the file's). Bumped when the passage rule changes, so every document is
// read again.
inline constexpr const char* kDocTextSpec = "doctext/1";

// #354 D2: a frames row that is a document's page picture (pts_ms the 0-based
// page). Beside the MV_ADDON_FRAME_* bits a sampler sets, never one of them.
inline constexpr std::uint32_t kFramePage = 0x100;
// #354 D2: the progress spec of a document's page pictures under the picture
// model `clip_spec`: a model change queues every document's pages again.
inline std::string doc_page_spec(const std::string& clip_spec) { return "docpage/" + clip_spec; }

// A passage to store (passages.h makes them).
struct passage_in {
  std::uint32_t page = 0;
  std::string text;   // the snippet
  std::string words;  // the folded words matched
};
// A stored passage as the search reads it.
struct passage_out {
  std::int64_t id = 0;
  std::int64_t asset = 0;
  std::uint32_t page = 0;
  std::string text;
  std::string words;
};

// #354 D3: a passage's vector to store (L2-normalised; the store quantises).
struct passage_vec_in {
  std::int64_t passage = 0;
  float generic = 0;  // best cosine against the text model's generic prompts
  std::span<const float> emb;
};

// #406: the progress spec of the cue pass (not a model: there is no vector).
inline constexpr const char* kCueSpec = "cues/1";
// commit_cues' replace_from: drop every row of the pass's kind first.
inline constexpr std::int64_t kAllCues = INT64_MIN;
// #403: `picture` is text read in a picture by the OS (text_reader.h): one row
// per photo at start_ms -1 under its reader's progress spec, and one per clip
// moment at that moment's pts_ms under the reader's moments spec.
enum class cue_kind : std::uint8_t { chapter = 1, subtitle = 2, picture = 3 };
struct cue_in {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  cue_kind kind = cue_kind::subtitle;
  std::string text;
};

struct speech_in {
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::string text;
};

struct asset_row {
  std::int64_t id = 0;
  std::string path;
  std::int64_t root_id = 0;
  std::int64_t mtime = 0;
  std::uint64_t size = 0;
  asset_kind kind = asset_kind::photo;
  std::int64_t duration_ms = 0;
  bool cloud = false;  // only a cloud provider has it (schema 3): never read until fetched
  // #407 (schema 7): a Live Photo still's paired movie, "" for none.
  std::string motion;
  std::int64_t motion_mtime = 0;
  std::uint64_t motion_size = 0;
  bool motion_cloud = false;
};

// What the tag backfill has read of an asset (assets.tags): 0 nothing, 1 the
// schema 4 facts, 2 (#405, schema 5) rating, label and exposure too, 3 (#606,
// schema 11) a clip's telemetry route too, 4 (schema 12) a clip's or an audio
// file's length from its header too, 5 (#832, Clear-out; no schema step) the
// picture's size as shown, a clip's sound track, the writing software, and a
// Photos asset's own name and flags.
inline constexpr int kTagsLevel = 5;

// #832 (Clear-out): what PhotoKit says of a Photos library asset
// (assets.photos_flags; NULL for a file). Read at each listing, so a
// favourite or an album added in Photos is current by the next walk.
enum photos_flag : std::uint32_t {
  kPhotosScreenshot = 1u << 0,       // PHAssetMediaSubtypePhotoScreenshot
  kPhotosScreenRecording = 1u << 1,  // PHAssetMediaSubtypeVideoScreenRecording
  kPhotosFavorite = 1u << 2,         // isFavorite
  kPhotosEdited = 1u << 3,           // hasAdjustments
  kPhotosBurst = 1u << 4,            // one of a burst (burstIdentifier)
  kPhotosLive = 1u << 5,             // a Live Photo
  kPhotosInAlbum = 1u << 6,          // in an album the person made (not a smart album)
};

// #832 (Clear-out): a still's pixel statistics, measured once on its picture
// fitted to kStatsEdge on the long side (pixel_stats.h). `edge` 0: it could
// not be read here (only in iCloud, a damaged file), and the values are 0.
struct pixel_stats_row {
  std::int64_t asset = 0;
  std::int64_t mtime = 0;  // the stamp it was measured at
  std::uint64_t size = 0;
  std::uint32_t edge = 0;
  float mean = 0;    // luma 0..1
  float spread = 0;  // luma standard deviation 0..1
  float sharp = 0;   // variance of the Laplacian of luma (0..255 scale)
  float dark = 0;    // fraction of pixels with luma <= 16/255
  float bright = 0;  // fraction of pixels with luma >= 250/255
};
// #606: the most route points a track keeps (about one a kilometre on a
// two-hour drive), and the place search reads.
inline constexpr std::size_t kTrackPoints = 128;

// #606: one point of a clip's route, WGS 84 degrees.
struct track_point {
  double lat = 0, lon = 0;
};

// #291 (schema 4): what an asset's tags say, as the host's tag_facts gave
// them. `text` is the search fields folded (core/fold.h) and joined by spaces,
// as asset_text holds it.
struct asset_tags {
  std::int64_t id = 0;
  int level = kTagsLevel;  // what was read (an older host: 1, without the #405 facts)
  std::int64_t mtime = 0;  // the stamp the facts were read at
  std::uint64_t size = 0;
  std::optional<std::int64_t> taken_at;  // date taken read as UTC
  bool has_where = false;
  double lat = 0, lon = 0;
  std::string camera, lens, made_with;
  bool ai = false;
  std::string text;
  // #405 (level 2). Absent: nullopt / empty / 0.
  std::optional<int> rating;  // 1..5, -1 rejected, 0 unrated
  std::string label;          // as written
  std::int32_t iso = 0;
  std::int32_t aperture_x100 = 0;
  std::int32_t focal_mm = 0;
  std::int32_t shutter_den = 0;
  std::int64_t shutter_us = 0;
  // #606 (level 3): the clip's route (at most kTrackPoints); empty for
  // everything else.
  std::vector<track_point> track;
  // Level 4: a clip's or an audio file's length from its container header,
  // so the phone's catalogue has it before the content pass opens the clip.
  // 0 (a still, or a header that does not say) leaves assets.duration_ms be.
  std::int64_t duration_ms = 0;
  // #832 (level 5): the size as shown (0 unknown), a clip's sound track (1
  // yes, 0 none, -1 a still or unknown), the software or encoder that wrote
  // the file. For a Photos asset: PhotoKit's pixel size, its original file
  // name ("IMG_0001.HEIC", which a file has in its path) and photos_flag
  // bits (nullopt for a file).
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  int audio = -1;
  std::string software;
  std::string name;
  std::optional<std::uint32_t> photos_flags;
};

// One embedding to store. `emb` is float and L2-normalised; the store
// quantises it.
struct frame_in {
  std::int64_t pts_ms = -1;  // -1: a photo
  std::int64_t pts_tb = 0;
  std::int32_t tb_num = 0;
  std::int32_t tb_den = 1;
  std::uint32_t flags = 0;
  float generic = 0;         // best cosine against the model's generic prompts
  std::span<const float> emb;
};

// One stored embedding as the search matrix reads it.
struct frame_out {
  std::int64_t id = 0;
  std::int64_t asset_id = 0;
  std::int64_t pts_ms = -1;
  float generic = 0;
  float scale = 0;
  std::span<const std::int8_t> emb;
};

struct work_item {
  asset_row asset;
  work_state state = work_state::pending;
  std::int64_t resume_ms = 0;
  std::int32_t tries = 0;
};

struct counts {
  std::uint64_t assets = 0;   // in enabled roots
  std::uint64_t done = 0;     // done for `spec`
  std::uint64_t failed = 0;
  std::uint64_t frames = 0;   // rows for `spec`
  std::uint64_t pending_video_ms = 0;  // remaining clip time, for the ETA
  std::uint64_t pending_photos = 0;
  std::uint64_t unavailable = 0;  // only in iCloud (the Photos library)
  std::uint64_t cloud_only = 0;   // cloud files not yet indexed (OneDrive, iCloud Drive)
  std::uint64_t locked = 0;       // #354: password-protected documents, skipped
};

// int8 quantisation of an L2-normalised vector: v ~= q * scale.
void quantise(std::span<const float> v, std::vector<std::int8_t>& q, float& scale);

class index_db {
 public:
  ~index_db();
  index_db(const index_db&) = delete;
  index_db& operator=(const index_db&) = delete;

  [[nodiscard]] static result<std::unique_ptr<index_db>> open(const std::string& path_utf8);
  // Another process's view of the app's index (the search agent, docs/design/23):
  // SQLITE_OPEN_READONLY, no schema created or migrated, so every write this
  // connection could try fails (SQLITE_READONLY). WAL gives it a consistent
  // snapshot while the app goes on indexing. A missing file (nothing indexed
  // yet) is status::not_found; an index of another schema is
  // status::unsupported_format.
  [[nodiscard]] static result<std::unique_ptr<index_db>> open_read_only(const std::string& path_utf8, bool immutable = false);
  // PRAGMA data_version: changes when another connection commits. A reader
  // polls it to learn the app has indexed more.
  [[nodiscard]] std::int64_t data_version();
  // What a phone's catalogue would carry, as one string: the rows that matter,
  // never `seen`, so a walk that finds nothing leaves it the same.
  // Only `roots`: a folder a generation does not carry changes nothing in it.
  [[nodiscard]] std::string content_stamp(const std::string& spec, std::span<const std::int64_t> roots);
  [[nodiscard]] std::vector<std::int64_t> asset_ids_in(std::span<const std::int64_t> roots);  // sorted
  // A catalogue's stored place labels (docs/plans/mobile.md §5).
  void each_place(const std::function<void(const std::string& path, const std::string& label)>& visit);
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  // ---- roots ------------------------------------------------------------------
  [[nodiscard]] std::vector<root_row> roots();
  [[nodiscard]] result<std::int64_t> add_root(const std::string& path, bool recursive);
  [[nodiscard]] expected set_root_enabled(std::int64_t id, bool enabled);
  [[nodiscard]] expected set_root_recursive(std::int64_t id, bool recursive);
  [[nodiscard]] expected set_root_media(std::int64_t id, std::uint32_t media);
  [[nodiscard]] expected set_root_docs(std::int64_t id, std::uint32_t docs);  // #354: MV_AI_DOCS_*
  // Deletes the root, its assets, their progress and frames.
  [[nodiscard]] expected remove_root(std::int64_t id);
  // Deletes every asset of `kind` with its progress, frames, speech, cues and
  // text, in one transaction (#355: "Show audio files" turned off). Returns
  // their ids so the search matrix can drop them.
  [[nodiscard]] result<std::vector<std::int64_t>> remove_kind(asset_kind kind);
  // Moves every asset of `from` to `to` and deletes `from` (a new tree root
  // that swallows an older one).
  [[nodiscard]] expected merge_root(std::int64_t from, std::int64_t to);
  [[nodiscard]] expected touch_root(std::int64_t id, std::int64_t when);

  // ---- a scan (the delta) -----------------------------------------------------
  struct upsert {
    std::int64_t id = 0;
    bool added = false;
    bool changed = false;  // (mtime, size) differed: frames and progress dropped
    // #407: the still is the same but its Live Photo movie changed: the
    // motion frames were dropped and its picture progress set back to partial.
    bool motion_changed = false;
  };
  struct seen_file {
    std::string path;
    std::int64_t mtime = 0;
    std::uint64_t size = 0;
    asset_kind kind = asset_kind::photo;
    bool cloud = false;  // its bytes are only in the cloud (host walk_files2)
    // #407: a Live Photo still's paired movie, "" for none.
    std::string motion{};
    std::int64_t motion_mtime = 0;
    std::uint64_t motion_size = 0;
    bool motion_cloud = false;
  };
  // Records a batch of files found under `root` in scan `generation`, in one
  // transaction. The result is in the batch's order.
  [[nodiscard]] result<std::vector<upsert>> see_assets(std::int64_t root,
                                                       std::span<const seen_file> files,
                                                       std::int64_t generation);
  // Deletes `root`'s assets not seen in `generation` (removed files). Returns
  // their ids so the search matrix can drop them.
  // The rows of `root` the walk of `generation` has not seen (with `trees`,
  // only those under these folders), and a way to spare some of them from
  // end_scan (a folder the walk was refused).
  [[nodiscard]] result<std::vector<std::pair<std::int64_t, std::string>>> unseen_assets(
      std::int64_t root, std::int64_t generation, const std::vector<std::string>* trees = nullptr);
  [[nodiscard]] expected mark_seen(const std::vector<std::int64_t>& ids, std::int64_t generation);
  [[nodiscard]] result<std::vector<std::int64_t>> end_scan(std::int64_t root, std::int64_t generation);
  // end_scan for a walk of some folders only (docs/plans/index-watcher.md):
  // deletes `root`'s assets not seen in `generation` that are files of a
  // folder in `dirs`, or anywhere below a folder in `trees`. The rest of the
  // root is left as it is.
  [[nodiscard]] result<std::vector<std::int64_t>> end_scan_dirs(std::int64_t root, std::int64_t generation,
                                                                const std::vector<std::string>& dirs,
                                                                const std::vector<std::string>& trees);
  [[nodiscard]] std::int64_t next_generation();

  // ---- work ---------------------------------------------------------------------
  // Assets of enabled roots with no done / failed progress for `spec` (and
  // failed ones with tries < max_tries): partial clips first, then photos,
  // then clips. The indexer puts the folder on screen first. `after`, when
  // set, is a spec that must be done first: only assets whose progress for it
  // is done (the text on a clip's moments waits for the picture pass that
  // chose them); count() takes it too.
  [[nodiscard]] std::vector<work_item> pending(const std::string& spec, std::size_t limit,
                                               std::int32_t max_tries, const track_filter& filter = {},
                                               const std::string& after = {});
  // pending(), limited to `ids`: the clips the iCloud fetch has downloaded,
  // which go to the front of the queue (2026-10-05).
  [[nodiscard]] std::vector<work_item> pending_among(const std::string& spec, std::span<const std::int64_t> ids,
                                                     std::int32_t max_tries, const track_filter& filter = {},
                                                     const std::string& after = {});
  [[nodiscard]] expected set_duration(std::int64_t asset, std::int64_t duration_ms);
  // Stores frames and moves progress in one transaction (a kill between two
  // commits resumes at `resume_ms`; nothing committed is redone).
  [[nodiscard]] expected commit_frames(std::int64_t asset, const std::string& spec,
                                       std::span<const frame_in> frames, work_state state,
                                       std::int64_t resume_ms, std::uint32_t dim);
  [[nodiscard]] expected fail(std::int64_t asset, const std::string& spec);
  // Nothing local to read in full (an iCloud-only Photos asset): not a failure,
  // not retried until requeue_unavailable. `frames` may hold what was local (an
  // iCloud-only clip's poster), searchable meanwhile.
  [[nodiscard]] expected mark_unavailable(std::int64_t asset, const std::string& spec,
                                          std::span<const frame_in> frames = {}, std::uint32_t dim = 0);
  // The assets of `root` that some track found unavailable, for the engine to
  // ask whether they are on this Mac now.
  [[nodiscard]] std::vector<asset_row> unavailable_assets(std::int64_t root);
  // The clips of `root` only iCloud has, newest first, and how many: what the
  // opt-in iCloud fetch downloads (2026-10-05).
  [[nodiscard]] std::vector<asset_row> unavailable_videos(std::int64_t root, std::size_t limit);
  [[nodiscard]] std::uint64_t unavailable_video_count(std::int64_t root);
  // These go back to pending, their stand-in rows (an iCloud-only clip's
  // poster) dropped: their originals have been downloaded since. The caller
  // drops them from the search matrix too (engine::forget_vectors).
  [[nodiscard]] expected requeue_unavailable(std::span<const std::int64_t> ids);
  // Cloud files (schema 3, 2026-10-05): assets of enabled roots only a cloud
  // provider has and not yet indexed, newest first, leaving out `skip`; their
  // count, overall and in a root. pending() never returns one: the opt-in
  // fetch brings it down and clears the mark (set_cloud) first.
  [[nodiscard]] std::vector<asset_row> cloud_assets(std::size_t limit, std::span<const std::int64_t> skip = {});
  [[nodiscard]] std::uint64_t cloud_count();
  [[nodiscard]] std::uint64_t cloud_in_root(std::int64_t root);
  [[nodiscard]] expected set_cloud(std::int64_t asset, bool cloud);
  // A clip's transcript segments, with progress, in one transaction.
  [[nodiscard]] expected commit_speech(std::int64_t asset, const std::string& spec,
                                       std::span<const speech_in> segments, work_state state,
                                       std::int64_t resume_ms);
  // Each clip's transcript, one Whisper's per clip: `preferred`'s where it
  // wrote one, else the Whisper that wrote the most lines in the index (by
  // name on a tie), so `said:` reads what was transcribed whichever model
  // is chosen now. `visit` learns whether the line is `preferred`'s.
  // `only_asset` > 0: that clip alone, by the same rule.
  [[nodiscard]] expected each_speech(
      const std::string& preferred,
      const std::function<void(std::int64_t asset, std::int64_t start_ms, std::int64_t end_ms, const std::string& text,
                               bool preferred_spec)>& visit,
      std::int64_t only_asset = 0);
  // #406: a clip's cues, with progress under kCueSpec, in one transaction.
  // `replace_from` other than -1 first drops the asset's cues starting at or
  // after it (a resumed pass sends them again; kAllCues drops every one).
  // Only the pass's own kind goes: kCueSpec owns chapters and subtitles, a
  // text reader's specs own `picture` rows.
  [[nodiscard]] expected commit_cues(std::int64_t asset, std::span<const cue_in> cues, work_state state,
                                     std::int64_t resume_ms, std::int64_t replace_from = -1,
                                     const std::string& spec = kCueSpec);
  [[nodiscard]] expected each_cue(
      const std::function<void(std::int64_t asset, const cue_in& cue)>& visit);
  // #354: a document's passages, with progress under `spec`, in one
  // transaction. `replace_from` other than -1 first drops the asset's
  // passages from that page on (a resumed read sends that page again);
  // `resume` is the next page to read (state partial) or the page count.
  [[nodiscard]] expected commit_passages(std::int64_t asset, const std::string& spec,
                                         std::span<const passage_in> passages, work_state state, std::int64_t resume,
                                         std::int64_t replace_from = -1);
  // #354 D2: a document's page pictures (kFramePage set on each) as frames
  // under `frame_spec`, in one transaction that first drops the pages stored
  // there before, and its progress under `progress_spec` (doc_page_spec) done.
  [[nodiscard]] expected commit_pages(std::int64_t asset, const std::string& frame_spec,
                                      const std::string& progress_spec, std::span<const frame_in> pages,
                                      std::uint32_t dim);
  // #354 D2: the page pictures and their progress of every document whose
  // level (its root's Documents choice, or `default_docs` for one that
  // follows the setting) is below Words and pages. Returns those documents.
  [[nodiscard]] result<std::vector<std::int64_t>> drop_pages(std::uint32_t default_docs);
  // Every asset in `state` for `spec` back to pending (its progress row goes).
  [[nodiscard]] expected reset_state(const std::string& spec, work_state state);
  // A password-protected document: `locked`, never retried.
  [[nodiscard]] expected mark_locked(std::int64_t asset, const std::string& spec);
  // Passages whose words match an FTS5 query (the engine builds it from
  // match_words' output), best first, at most `limit`; every passage, without
  // a limit, when the index has no FTS5 (has_passage_index false) or the
  // query is empty: the caller's own rule decides each either way.
  // `visit` false stops. The lock is held throughout: the visitor only copies.
  [[nodiscard]] expected find_passages(const std::string& fts_query, std::size_t limit,
                                       const std::function<bool(const passage_out&)>& visit);
  [[nodiscard]] bool has_passage_index();
  // #354 D3: a document's passages in reading order (id, page, text; no
  // words): what the text model embeds.
  [[nodiscard]] std::vector<passage_out> passages_of(std::int64_t asset);
  // One passage by id (page, text, asset; no words). not_found once gone.
  [[nodiscard]] result<passage_out> passage_by_id(std::int64_t id);
  // #354 D3: a document's passage vectors under `spec`, replacing those it
  // had there, and its progress under `spec` done, in one transaction. A
  // vector whose passage has gone meanwhile is skipped.
  [[nodiscard]] expected commit_passage_vecs(std::int64_t asset, const std::string& spec,
                                             std::span<const passage_vec_in> vecs, std::uint32_t dim);
  // Every passage vector of `spec` whose passage id is above `after_id`, in
  // passage id order: frame_out's id and pts_ms are the passage id.
  [[nodiscard]] expected each_passage_vec(const std::string& spec,
                                          const std::function<void(const frame_out&)>& visit,
                                          std::int64_t after_id = 0);
  [[nodiscard]] std::uint64_t passage_vec_count(const std::string& spec);
  // Passages stored for `asset` (0: all).
  [[nodiscard]] std::uint64_t passage_count(std::int64_t asset = 0);
  // Resets `spec`'s progress for every asset (a spec change, a clear).
  [[nodiscard]] expected drop_spec(const std::string& spec);

  // ---- reads --------------------------------------------------------------------
  [[nodiscard]] counts count(const std::string& spec, const track_filter& filter = {},
                             const std::string& after = {});
  [[nodiscard]] std::uint64_t frames_in_root(std::int64_t root, const std::string& spec);
  [[nodiscard]] std::uint64_t assets_in_root(std::int64_t root);
  // #355: how many of them are of `kind` (Settings' "N audio files").
  [[nodiscard]] std::uint64_t kind_in_root(std::int64_t root, asset_kind kind);
  [[nodiscard]] std::uint64_t done_in_root(std::int64_t root, const std::string& spec);
  // How many assets of `root` pending() would still return for `spec` (the
  // filter's held roots aside; `after` as pending's): 0 when that pass of the
  // root is finished.
  [[nodiscard]] std::uint64_t pending_in_root(std::int64_t root, const std::string& spec, std::int32_t max_tries,
                                              const track_filter& filter = {}, const std::string& after = {});
  [[nodiscard]] std::uint64_t unavailable_in_root(std::int64_t root, const std::string& spec);
  // Every stored frame of `spec` with an id above `after_id`, streamed in id
  // order (a reader catching up takes only what was committed since).
  [[nodiscard]] expected each_frame(const std::string& spec,
                                    const std::function<void(const frame_out&)>& visit,
                                    std::int64_t after_id = 0);
  [[nodiscard]] expected each_frame_of(std::int64_t asset, const std::string& spec,
                                       const std::function<void(const frame_out&)>& visit);
  // #407: the moments stored for an asset under `spec` (pts_ms >= 0), in
  // order, without their vectors: what the People pass decodes again.
  [[nodiscard]] std::vector<std::int64_t> moment_times(std::int64_t asset, const std::string& spec);
  [[nodiscard]] std::vector<asset_row> all_assets();
  [[nodiscard]] result<asset_row> asset_by_path(const std::string& path);
  [[nodiscard]] result<asset_row> asset_by_id(std::int64_t id);
  // ---- tags (#291, schema 4) -----------------------------------------------------
  // Assets of enabled roots whose tags are read below `level` (tags < level;
  // cloud-only ones wait for their bytes), oldest first: the backfill's next
  // batch.
  // Roots in `skip` are left out (#832 review): a held root, the Photos library
  // while it cannot be read, a root whose walk failed (a drive unplugged), whose
  // rows a read now would overwrite with nothing.
  [[nodiscard]] std::vector<asset_row> assets_needing_tags(std::size_t limit, int level = kTagsLevel,
                                                           std::span<const std::int64_t> skip = {});
  [[nodiscard]] std::uint64_t tags_pending(int level = kTagsLevel, std::span<const std::int64_t> skip = {});
  // Stores a batch in one transaction; a row whose asset's stamp moved since
  // the read is dropped (its tags are read again).
  [[nodiscard]] expected commit_tags(std::span<const asset_tags> rows);
  // #832: a Photos listing's flags, written where they changed, for assets
  // whose level-5 tags are read (the backfill writes the rest). Returns how
  // many rows changed.
  [[nodiscard]] result<std::uint64_t> update_photos_flags(
      std::span<const std::pair<std::string, std::uint32_t>> key_flags);
  // #832: what the tags wrote for Clear-out, by asset (tests and S1's piles).
  struct clearout_facts {
    std::uint32_t width = 0, height = 0;
    int audio = -1;
    std::string software, name;
    std::optional<std::uint32_t> photos_flags;
  };
  [[nodiscard]] result<clearout_facts> clearout_facts_of(std::int64_t asset);
  // ---- pixel statistics (#832, Clear-out) ----------------------------------------
  // Photos (stills) of enabled roots with no statistics for their current
  // stamp, local ones only, in id order: the backfill's next batch. Roots in
  // `skip` are left out: the Photos library while it cannot be read, roots the
  // person held until they resume them.
  [[nodiscard]] std::vector<asset_row> assets_needing_pixel_stats(std::size_t limit,
                                                                  std::span<const std::int64_t> skip = {});
  [[nodiscard]] std::uint64_t pixel_stats_pending(std::span<const std::int64_t> skip = {});
  // Stores a batch in one transaction; a row whose asset's stamp moved since
  // the measurement is dropped.
  [[nodiscard]] expected commit_pixel_stats(std::span<const pixel_stats_row> rows);
  [[nodiscard]] result<pixel_stats_row> pixel_stats_of(std::int64_t asset);
  // #832 S6: the clips whose frames `spec` read to the end (progress done).
  [[nodiscard]] std::unordered_set<std::int64_t> clips_read(const std::string& spec);
  // #832 S6: a clip's loudness (dBFS, -120 for digital silence), read whole by the sound pass.
  [[nodiscard]] expected commit_clip_sound(std::int64_t asset, std::int64_t mtime, std::int64_t size, float peak_db,
                                           float rms_db);

  // #832 Clear-out (S1): what the pile rules read of every photo and clip in
  // an enabled root, in id order, in one statement (no decode, no file read).
  struct clearout_source {
    std::int64_t id = 0;
    std::string path;       // the key: a file path or "photos:<id>"
    std::int64_t root = 0;
    std::string root_path;  // "photos:" for the library
    asset_kind kind = asset_kind::photo;
    std::int64_t size = 0, mtime = 0, duration_ms = 0;
    std::optional<std::int64_t> taken_at;
    int tags = 0;           // the tags level read (0: none yet)
    bool camera = false;    // a camera make, model or lens in the file
    int rating = 0;
    bool labelled = false;
    std::uint32_t width = 0, height = 0;
    int audio = -1;
    std::string software, name;
    std::optional<std::uint32_t> photos_flags;
    bool live = false;      // a Live Photo still (its paired movie)
    bool cloud = false;     // only in iCloud / online-only
    std::optional<pixel_stats_row> pixels;  // for its current stamp
    std::string text;       // the words read off it (at most 16 KB)
    std::optional<float> peak_db;  // #832 S6: a clip's loudest sample, dBFS, for its stamp
  };
  [[nodiscard]] std::vector<clearout_source> clearout_sources();
  // Every asset with tags read (any level), for the engine's memory at start.
  [[nodiscard]] expected each_tags(const std::function<void(const asset_tags&)>& visit);
  // #398: the assets with coordinates (lat and lon both set), id above
  // `after_id`, in id order, at most `limit`: one batch of what the host
  // table's locations_of_index streams. The lock is held for this SELECT
  // only; the caller visits the batch after it returns and asks again from
  // the last id.
  struct located {
    std::int64_t id = 0;
    std::string path;
    double lat = 0, lon = 0;
    std::vector<track_point> track;  // #606: its route, from tracks; empty for most
  };
  [[nodiscard]] result<std::vector<located>> located_assets(std::int64_t after_id, std::size_t limit);
  // #814, #815: every photo and clip's capture-time facts for the Timeline, On this day and
  // trips (docs/design/17 "Timeline"), in one SELECT that walks the `assets_taken` index newest
  // first (undated rows last). `taken_at` as stored: timeline::capture_day decides what counts.
  struct dated {
    std::int64_t id = 0;
    std::optional<std::int64_t> taken_at;
    std::uint8_t kind = 0;
    std::int32_t rating = 0;
    std::optional<double> lat, lon;
  };
  [[nodiscard]] result<std::vector<dated>> dated_assets();
  // Albums (docs/plans/albums.md §1): the files of exactly `size` bytes, with their capture time
  // (0 when unknown), so an album can find a file again after a rename or a move. At most `limit`.
  struct sized {
    std::string path;
    std::int64_t taken_at = 0;
  };
  [[nodiscard]] result<std::vector<sized>> assets_of_size(std::uint64_t size, std::size_t limit);
  // Suggested albums (docs/plans/albums.md §8): every photo and clip with what grouping reads.
  struct album_row {
    std::int64_t id = 0;
    std::string path;
    asset_kind kind = asset_kind::photo;
    std::int64_t when = 0;  // taken_at, else mtime
    std::optional<double> lat, lon;
    std::string place;
    int rating = 0;
  };
  [[nodiscard]] result<std::vector<album_row>> album_rows();
  // An FTS5 MATCH over asset_text (empty when the index has no FTS5). For a
  // reader that does not keep the text in memory. `words` is what was typed:
  // each word is matched as a quoted string (fts_phrases), never parsed as
  // FTS5 query syntax.
  [[nodiscard]] std::vector<std::int64_t> match_text(const std::string& words, std::size_t limit);
  // `typed` as an FTS5 query of quoted strings, one per word, ANDed.
  [[nodiscard]] static std::string fts_phrases(std::string_view typed);

  // Specs that have rows (a half-migrated index has two).
  [[nodiscard]] std::vector<std::string> specs();

  // ---- sensitive content (#833) --------------------------------------------------
  // Tables made by open() when missing, never a schema step: schema 12 stays
  // 12, so a phone or reader that predates them opens the index as before.
  //   sensitive(asset_id, spec, score, pts_ms, frames)   the model's, per spec
  //   sensitive_mark(name, mtime, size, state)            a person's: 1 blur, 0 not sensitive
  // A mark is kept by file name, mtime and size, so it holds when the
  // picture is moved or indexed again; it is never written to the file.
  struct sensitive_todo {
    std::int64_t asset = 0;
    std::int64_t frames = 0;  // the picture rows it has now under the spec
  };
  // Photos and clips whose picture rows under `spec` changed since they were
  // scored (or never were); documents and audio are never scored.
  [[nodiscard]] std::vector<sensitive_todo> sensitive_pending(const std::string& spec, std::size_t limit);
  struct sensitive_score_in {
    std::int64_t asset = 0;
    float score = 0;
    std::int64_t pts_ms = -1;
    std::int64_t frames = 0;
  };
  [[nodiscard]] expected put_sensitive(const std::string& spec, std::span<const sensitive_score_in> rows);
  struct sensitive_row {
    std::int64_t asset = 0;
    std::string path;
    float score = -1;          // -1: not scored under the spec
    std::int64_t pts_ms = -1;
    std::int32_t mark = -1;    // -1 none, 0 not sensitive, 1 blur
  };
  // Every asset with a score under `spec` or a mark, with both.
  [[nodiscard]] std::vector<sensitive_row> sensitive_rows(const std::string& spec);
  // `state` -1 forgets the mark. not_found: no such asset.
  [[nodiscard]] expected set_sensitive_mark(const std::string& path, std::int32_t state);
  [[nodiscard]] expected clear_sensitive_marks();
  [[nodiscard]] expected clear_sensitive_scores();
  // The scored count and the marks, for content_stamp and status.
  [[nodiscard]] std::uint64_t sensitive_scored(const std::string& spec);
  // Moves on every commit_frames on this connection: the scoring pass asks
  // for pending work only when it has (a GROUP BY over every frame).
  [[nodiscard]] std::uint64_t frames_version() const noexcept { return frames_version_.load(); }
  // A file name as marks key it: after the last slash or backslash.
  [[nodiscard]] static std::string mark_name(std::string_view path);

  // ---- housekeeping ---------------------------------------------------------------
  [[nodiscard]] std::string meta(const std::string& key);
  [[nodiscard]] expected set_meta(const std::string& key, const std::string& value);
  [[nodiscard]] expected clear();       // every row, then VACUUM: frees the disk
  [[nodiscard]] std::uint64_t bytes();  // the file plus its WAL
  // Sharing an index (transfer.h): `fn` runs on this file's connection with
  // its lock held, so no other call interleaves with an import.
  [[nodiscard]] expected with_connection(const std::function<expected(sqlite3*)>& fn);

 private:
  index_db() = default;
  bool exec(const char* sql);
  std::vector<work_item> pending_where(const std::string& spec, std::size_t limit, std::int32_t max_tries,
                                       const track_filter& filter, const std::string& extra,
                                       const std::string& after);
  std::mutex m_;
  sqlite3* db_ = nullptr;
  // Lines per Whisper over the whole speech table, for each_speech's
  // fallback on one clip (under m_): counted once, kept up to date by
  // commit_speech, marked stale by every method that can remove lines.
  std::map<std::string, std::int64_t> speech_totals_;
  bool speech_totals_valid_ = false;
  std::int64_t speech_totals_version_ = -1;
  [[nodiscard]] const std::map<std::string, std::int64_t>& speech_totals_locked();
  std::string path_;
  std::atomic<std::uint64_t> frames_version_{1};
};

}  // namespace mv::ai
