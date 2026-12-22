// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The AI pack's engine (docs/design/17, PRs 21-24): remembered roots and their delta
// scans, the background indexer and its yield policy, the search matrix, find
// similar, model-upgrade migration, and people. The models arrive through
// `engine_deps`, so the engine runs the same with the pack's ONNX Runtime
// towers (pack.cpp) and with the tests' deterministic fakes.
//
// Threads (docs/design/17 "Not hurting the viewer"):
//   control   loads models, scans roots, refreshes the status, merges people
//   workers   min(2, cores / 4), at least 1, OS background priority: embed
//   search    one, normal priority: queries answer while indexing runs
// None of them is the viewer's pool, and each waits between assets and
// between frames while the viewer is busy (should_yield), on battery below
// the threshold, or while the user has paused. Every public call returns
// without waiting on any of them ([no-block]) unless marked [worker-thread].
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <mediaviewer/mediaviewer_ai.h>

#include "addons/ai/catalog.h"
#include "addons/ai/suggest.h"
#include "addons/ai/timeline.h"
#include "addons/ai/faces.h"
#include "addons/ai/fetch.h"
#include "addons/ai/host.h"
#include "addons/ai/index_db.h"
#include "addons/ai/pixel_stats.h"
#include "addons/ai/cloud_files.h"
#include "addons/ai/clearout.h"
#include "addons/ai/clearout_db.h"
#include "wire/secrets.h"
#include "addons/ai/pdf_reader.h"
#include "addons/ai/photos_source.h"
#include "addons/ai/platform.h"
#include "addons/ai/query.h"
#include "addons/ai/sensitive.h"
#include "addons/ai/text_reader.h"
#include "addons/ai/transfer.h"
#include "addons/ai/vectors.h"
#include "core/json.h"
#include "core/result.h"
#include "infer/audio_models.h"
#include "infer/models.h"

namespace mv::ai {

// What a CLIP tower brings besides its embeddings.
struct clip_meta {
  std::string name;          // "CLIP ViT-L/14"
  std::string spec_key;      // index key: model / precision / preprocessing
  std::uint32_t quality = 1; // mv_ai_quality
  std::uint32_t dim = 512;
  std::uint32_t input_edge = 224;
  float dedupe = 0.97f;
  float query_margin = 0.04f;
  float query_z = 0;  // 0: the margin alone decides "nothing found"
  float result_z = 2.0f;
  float result_margin = 0.015f;
  float similar_min = 0.62f;
  std::vector<std::string> generic_prompts;
  std::string sensitive_file;  // #833: this tower's head file, or ""
  std::array<float, 3> sensitive_levels{0.9986f, 0.9925f, 0.985f};  // L/14's, docs/perf/sensitive-eval.md
};

struct loaded_clip {
  std::shared_ptr<infer::embedder> model;
  clip_meta meta;
  std::vector<std::vector<float>> generic;  // the generic prompts, embedded once
  infer::backend on = infer::backend::cpu;
  infer::provider_fault fault = infer::provider_fault::none;
  std::string fault_detail;  // the provider's message for `fault` (paths replaced)
};

// Faces: detect + embed one image. Boxes come back as fractions (face_in).
class face_analyzer {
 public:
  virtual ~face_analyzer() = default;
  [[nodiscard]] virtual result<std::vector<face_in>> analyze(const rgb_frame& img) = 0;
  [[nodiscard]] virtual const std::string& spec_key() const noexcept = 0;
  [[nodiscard]] virtual float same_person() const noexcept = 0;
  [[nodiscard]] virtual std::uint32_t dim() const noexcept = 0;
  // The embedder's thresholds (model.json; docs/design/17 "People model"). The
  // default is SFace's with this model's same_person.
  [[nodiscard]] virtual face_tuning tuning() const noexcept {
    face_tuning t;
    t.same_person = same_person();
    return t;
  }
  // "AdaFace IR-50": for the status line and Settings.
  [[nodiscard]] virtual std::string name() const { return spec_key(); }
};

// Audio (docs/design/17 "Audio", 2026-09-27): what a clip sounds like, in the same
// vector space as a description of a sound (CLAP)...
class sound_model {
 public:
  virtual ~sound_model() = default;
  // One L2-normalised vector per window of 48 kHz mono PCM.
  [[nodiscard]] virtual expected embed_audio(std::span<const std::span<const float>> windows,
                                             std::vector<float>& out) = 0;
  [[nodiscard]] virtual result<std::vector<float>> embed_text(std::string_view utf8) = 0;
};

struct loaded_sound {
  std::shared_ptr<sound_model> model;
  std::string name;       // "LAION CLAP (general)"
  std::string spec_key;
  std::uint32_t dim = 512;
  std::uint32_t window_ms = 10000;
  std::uint32_t hop_ms = 5000;
  float dedupe = 0.97f;
  float query_margin = 0.04f;
  float result_margin = 0.015f;
  float stand_out = 1.06f;    // text_thresholds::stand_out
  float result_z = 3.0f;
  float rank_per_sd = 0.2f;   // a row's rank among the pictures' per SD of z
  std::vector<std::string> generic_prompts;
  std::vector<std::vector<float>> generic;
};

// ...and what is said in it (Whisper): up to 30 s of 16 kHz PCM in, segments out.
class speech_model {
 public:
  virtual ~speech_model() = default;
  [[nodiscard]] virtual result<infer::speech_window> transcribe(std::span<const float> pcm,
                                                                std::int64_t start_ms) = 0;
};

struct loaded_speech {
  std::shared_ptr<speech_model> model;
  std::string name;
  std::string spec_key;
};

// #354 D3: what a document's passages are about (the ai-docs piece's text
// model): passages and a typed query in one vector space.
class passage_model {
 public:
  virtual ~passage_model() = default;
  // One L2-normalised vector per passage; `out` texts.size() * dim.
  [[nodiscard]] virtual expected embed_passages(std::span<const std::string> texts, std::vector<float>& out) = 0;
  [[nodiscard]] virtual result<std::vector<float>> embed_query(std::string_view utf8) = 0;
};

struct loaded_docs {
  std::shared_ptr<passage_model> model;
  std::string name;       // "BGE small (English)"
  std::string spec_key;
  std::uint32_t dim = 384;
  float query_margin = 0.05f;   // "nothing found" below this (the D3 spike's calibration)
  float result_margin = 0.02f;  // a passage must beat the generic prompts by this
  float rank_offset = 0.0f;     // a row ranks by its cosine less this (model.json)
  std::vector<std::string> generic_prompts;
  std::vector<std::vector<float>> generic;
};

struct engine_deps {
  // Loads the runtime and reads the pack (seconds: ONNX Runtime and, with the
  // vendor piece, the CUDA libraries). The control thread calls it, after the
  // viewer is quiet. The informational calls below never load anything: they
  // answer empty until it has run, since Settings asks from the UI thread.
  std::function<void()> prepare;
  // The towers the pack carries (mv_ai_quality 1 and / or 2).
  std::function<std::vector<std::uint32_t>()> qualities;
  // Which accelerated backends exist in the loaded runtime.
  std::function<bool(infer::backend)> backend_available;
  // Opens a tower on a compute choice (mv_ai_compute). Auto self-tests the
  // provider against CPU and falls back (docs/design/17 "Runtime").
  std::function<result<loaded_clip>(std::uint32_t quality, std::uint32_t compute)> open_clip;
  // Null when the ai-faces piece is not installed.
  // The embedder on a compute choice (mv_ai_compute), self-tested against CPU.
  std::function<result<std::unique_ptr<face_analyzer>>(std::uint32_t compute)> open_faces;
  // Where the catalogue's signing key is kept. Unset: this OS's secret store.
  std::function<std::unique_ptr<driftwire::secrets::store>()> key_store;
  // Audio: an error when the ai-audio piece is not installed.
  std::function<result<loaded_sound>(std::uint32_t compute)> open_sound;
  std::function<result<loaded_speech>(std::uint32_t quality, std::uint32_t compute)> open_speech;
  // #354 D3: the ai-docs piece's text model; an error when it is not installed.
  std::function<result<loaded_docs>()> open_docs;
  // "CLIP ViT-B/32" for a quality, without opening it (Settings).
  std::function<std::string(std::uint32_t quality)> model_name;
  // The index key of a quality's tower, without opening it (sharing an
  // index: which Quality a file's vectors belong to). "" when not carried.
  std::function<std::string(std::uint32_t quality)> clip_spec;
  // #833: a tower's meta by its index key, read from its model.json without
  // opening it (nullopt: no installed tower has that key). Lets the flagged
  // set be read at start, before any model loads.
  std::function<std::optional<clip_meta>(const std::string& spec_key)> clip_meta_of;
  std::function<std::string()> runtime_version;
  // A vendor piece installed or removed since the runtime loaded: the
  // change needs the app to start again (the runtime cannot be swapped live).
  std::function<bool()> restart_needed;
  // The power source (docs/design/17 "Yield policy"); null reads the OS
  // (platform::power_state). The tests fake it.
  std::function<platform::power()> power;
  // Opening this tower on this compute choice compiles it for this machine
  // with nothing cached yet (Core ML's first compile: minutes). Cheap: a look
  // at the cache folder, after `prepare`. Null or false: an ordinary load.
  std::function<bool(std::uint32_t quality, std::uint32_t compute)> first_compile;
  // Auto's accelerated provider (Core ML, CUDA) failed this tower on this
  // machine with this runtime: its recorded message (may be ""), else nullopt
  // (it passed, or was never tried). Auto then runs the small tower rather
  // than the large one on CPU (2026-10-05). Null: never failed.
  std::function<std::optional<std::string>(std::uint32_t quality)> accelerated_failure;
  // Forgets that verdict: Settings' "Try the larger model again".
  std::function<void(std::uint32_t quality)> forget_accelerated_failure;

  // ---- a reader (engine_options::read_only; the search agent, docs/design/23) ----
  // A tower's index key ("clip-vit-b32/fp16/pre1") without opening it.
  std::function<std::string(std::uint32_t quality)> clip_spec_key;
  // The text tower and tokenizer alone, on CPU: queries against stored
  // vectors, never a picture embedded.
  std::function<result<loaded_clip>(std::uint32_t quality)> open_clip_text;
  // CLAP's text tower alone; an error when the ai-audio piece is not installed.
  std::function<result<loaded_sound>()> open_sound_text;
  // The transcript spec Whisper would write at this quality, without opening
  // it; "" when the ai-audio piece is not installed.
  std::function<std::string(std::uint32_t quality)> speech_spec_key;
  // The system Photos library (issue #72): null uses make_photos_source()
  // (PhotoKit on macOS, none elsewhere). The tests pass a fake.
  std::function<std::unique_ptr<photos_source>()> photos;
  // Online-only files in indexed folders (cloud_files.h): null uses
  // make_cloud_files() (OneDrive / iCloud Drive). The tests pass a fake.
  std::function<std::unique_ptr<cloud_files>()> cloud;
  // Text in pictures (#403, text_reader.h): null uses make_text_reader()
  // (Vision / Windows.Media.Ocr). The tests pass a fake, or one returning null.
  std::function<std::unique_ptr<text_reader>()> text;
  // #354: a PDF's text (pdf_reader.h): null uses make_pdf_reader() (PDFium
  // beside the pack). The tests pass a fake, or one returning null.
  std::function<std::unique_ptr<pdf_reader>()> pdf;
  // ---- model tiers and downloads (#482, docs/plans/model-tiers.md) ----
  // Switches the pack to a tier ("" = its default): which folders fill each
  // role. Cheap and any thread: the pack re-reads on the next open.
  std::function<void(const std::string& tier)> set_tier;
  // Reads the pack's tiers (models/tiers.json; blocks: I/O). The control
  // thread calls it first, before the models wait for a quiet viewer (#509).
  std::function<void()> read_tiers;
  // The pack's tiers for the picker; "{}" before `read_tiers`. Never blocks.
  std::function<std::string()> tiers_json;
  // Blocks: fetches what the tier in force needs for the installed pieces,
  // the picture towers first (`pictures` is called once they are verified).
  // ok when everything is here; status::cancelled on `stop`; not_found when a
  // pinned file is gone; corrupt when one never matched its hash.
  std::function<expected(const std::atomic<bool>& stop, const std::function<void(const fetch_progress&)>& progress,
                         const std::function<void()>& pictures)>
      fetch_models;
  // Nothing of the tier in force is still to fetch (cheap: stats).
  std::function<bool()> models_present;
  // Deletes fetched files the tier in force does not need (the old tier's,
  // once the new one covers the folders).
  std::function<void()> prune_models;
  // A tower of any tier by its index key, on CPU: after a change of tier the
  // old tier's vectors answer until the new tower covers the folders.
  std::function<result<loaded_clip>(const std::string& spec_key)> open_clip_spec;
  // The tier's clip sampling gaps (min, max) in ms; 0 = the engine's own.
  std::function<std::pair<std::uint32_t, std::uint32_t>()> clip_gaps;
  // The tier installs sound search but leaves it off until asked (Intel).
  std::function<bool()> sounds_off_by_default;
  // The local check (machine.h) as JSON, with the tier it recommends; null
  // uses machine_json() of this machine. The tests fake it.
  std::function<std::string()> machine;
  // At most one change-driven Photos library rescan per this many seconds
  // (PhotoKit reports an iCloud sync as a burst of changes).
  double photos_rescan_gap_s = 10;
  // docs/plans/index-watcher.md: the folders a watched root's host said
  // changed are walked once the changes have been quiet this long, or this
  // long after the first at most (a long copy).
  double tree_quiet_s = 2;
  // Phone access (docs/plans/mobile.md §6): a scan quiet this long publishes,
  // at most this often; a generation waiting for its share is offered this
  // often; thumbnails work this long before the catalogue goes out anyway.
  double phone_quiet_s = 120;
  double phone_min_interval_s = 3600;
  double phone_share_poll_s = 30;
  double phone_retry_base_s = 30;
  // Tests: runs as the phone state is about to be written.
  std::function<void()> phone_save_hook;
  // Tests: the publisher thread's very last step, after its run has ended.
  std::function<void()> phone_thread_exit_hook;
  // Tests: a starter's step right after its thread exists.
  std::function<void()> phone_start_hook;  // a failed delivery waits this, doubling, to an hour
  double phone_thumb_budget_s = 1800;
  // Tests only: after a worker commits a transcript window, before memory
  // follows it; after load_audio installs a Whisper and its lines.
  std::function<void()> after_speech_commit;
  std::function<void()> after_speech_install;
  // Tests only: a full install has read the index, and holds no lock yet;
  // a worker has settled the window it committed.
  std::function<void()> after_speech_read;
  std::function<void()> after_speech_settle;
  // The answering text tower's files, for a phone (a tower of this spec), or none.
  std::function<std::vector<std::string>(const std::string& spec)> text_tower_files;
  double tree_max_wait_s = 10;
};

// How an engine runs. The app's engine indexes and owns the index; a reader
// is a second process's view of the same files (the search agent, docs/design/23):
// index.db and faces.db opened read-only, the text towers only, no scans, no
// workers, no settings written. It answers search_text, search_similar on an
// indexed still or moment (its stored vector: nothing is decoded or
// embedded), search_person, and the result calls; every call that would
// change the index or the settings returns status::unsupported_format. It
// catches up with what the app commits (index_db::data_version) at most
// every kReaderCatchUpSeconds, appending new frames rather than reloading.
struct engine_options {
  bool read_only = false;
  // A reader over files that can never change (a phone's installed catalogue,
  // docs/plans/mobile.md §5 rule 2): opened with SQLite's immutable=1 and
  // defensive mode, and never polled for what the app committed.
  bool immutable = false;
  // Issue #299: a root whose picture indexing was unfinished when the engine
  // started (a quit or a kill part-way) is held, neither walked nor indexed,
  // until resume_root (set_setting "resume_root") or an explicit Rescan /
  // re-enable / Index this folder. Search answers from what it committed.
  // On in the shipped pack (addon_entry.cpp), whose hosts ask first: the
  // launch notice reads resume.json, and Settings' folder rows offer Resume.
  // Off (the default) for tests and tools; resume.json is written only with it.
  bool hold_unfinished = false;
  // Workers and the iCloud fetch run at the OS's background priority
  // (platform::enter_background). The engine's tests turn it off: on a
  // loaded machine a background thread can wait a minute for a core, and a
  // test asserts what the engine does, not how the OS ranks it (issue #154).
  bool background_threads = true;
  // A description no pass answers (the "nothing found" gate held every row
  // back) is answered with every picture ranked by how much closer it is to
  // the words than to the generic prompts ("a photo."), best first, never #412's newest-first list. The phone's search
  // turns it on (owner, 2026-11-14): the gate holds back one-word subjects
  // ("dog") that rank correctly, and there "dog" must show the dogs. Filters
  // alone ("is:video in:2024") still list newest first.
  bool rank_when_unanswered = false;
  // Settings → Local search attaches the pack so folders and settings can
  // be managed without opening ONNX sessions, downloading weights, or
  // starting indexing threads. First search or set_setting "start" loads
  // them (issue #292, amended 2026-11-14). Off (the default) for tests,
  // install, search, Resume, and Faces: those still full-start.
  bool defer_models = false;
};
inline constexpr double kReaderCatchUpSeconds = 5.0;

struct settings {
  std::uint32_t compute = MV_AI_COMPUTE_AUTO;
  std::uint32_t quality = MV_AI_QUALITY_AUTO;
  int battery_percent = 30;                  // pause on battery below this
  std::uint64_t index_cap = 8'000'000'000;   // bytes; 0 = no cap
  bool faces = false;                        // the separate People opt-in
  std::uint32_t video_index = MV_AI_MEDIA_DEFAULT;  // 0: Pictures, plus Sound once ai-audio is in
  std::uint32_t precision = kPrecisionDefault;      // 0 broader .. 2 calibrated .. 4 stricter
  bool icloud_videos = false;  // download iCloud-only clips to index them (2026-10-05, opt-in)
  bool cloud_files = false;    // fetch online-only OneDrive / iCloud Drive files to index them (2026-10-05, opt-in)
  bool read_text = true;       // #403: read the text in photos (OS OCR), on by default
  // #355: index MP3 / M4A / M4P. The base app's File types "Show audio files",
  // which the chrome forwards; off by default, as that setting is.
  bool audio_files = false;
  // #354: index PDF / DOCX. The base app's File types "Show documents", which
  // the chrome forwards; off by default, as that setting is.
  bool document_files = false;
  // #354: what folders that follow the setting index documents for: 0 Off,
  // 1 Words (the default: cheap, no model), 2 Words and pages (slice D2).
  std::uint32_t doc_index = 1;
  // #482: the model tier ("default", "potato", ...); "" = none chosen yet, so
  // the add-on's picker opens and nothing is fetched (the pack's default runs
  // whatever the pack already carries).
  std::string tier;
  // #833: blur pictures likely to be sensitive. Off by default (owner call
  // 2026-12-14): nothing is scored until it is turned on. `sensitive_level`
  // is the Sensitivity: 0 Low (blurs least), 1 Standard, 2 High.
  bool sensitive = false;
  std::uint32_t sensitive_level = 1;
};

// A spoken-phrase search's share of the query's words a transcript line must
// hold, at a Precision level: 2 as calibrated (a phrase of one or two words
// needs all of them, a longer one 60 %), 3-4 every word, 1 half of a phrase of
// three words or more, 0 half of any phrase of two or more.
[[nodiscard]] constexpr double speech_coverage_needed(std::size_t words, std::uint32_t precision) noexcept {
  if (precision >= 3) return 1.0;
  if (precision == 2) return words <= 2 ? 1.0 : 0.6;
  if (precision == 1) return words <= 2 ? 1.0 : 0.5;
  return words <= 1 ? 1.0 : 0.5;
}

class engine {
 public:
  engine(const mv_host_api* api, engine_deps deps, engine_options options = {});
  ~engine();
  engine(const engine&) = delete;
  engine& operator=(const engine&) = delete;

  [[nodiscard]] expected start();
  void stop() noexcept;
  [[nodiscard]] bool read_only() const noexcept { return options_.read_only; }

  // ---- state and settings ------------------------------------------------------
  void status(mv_ai_status& out) const;
  [[nodiscard]] std::string settings_json() const;
  [[nodiscard]] expected set_setting(const std::string& key, const std::string& value_json);
  void pause(bool paused);

  // ---- sensitive content (#833) ------------------------------------------------
  // The pictures to blur now: under the answering tower's scores, the
  // Sensitivity setting and the marks; empty while the setting is off. Index
  // paths (photos: keys included), sorted. `generation` moves whenever the
  // set may have changed (MV_ADDON_EVENT_AI_SENSITIVE says so).
  [[nodiscard]] std::vector<std::string> sensitive_paths(std::uint64_t* generation = nullptr) const;
  // 0 while the setting is off (the app then offers no sensitive commands).
  [[nodiscard]] std::uint64_t sensitive_generation() const noexcept {
    return sensitive_on_.load() ? sensitive_gen_.load() : 0;
  }

  // ---- roots -------------------------------------------------------------------
  [[nodiscard]] std::string roots_json();                                  // [worker-thread]
  [[nodiscard]] result<std::int64_t> index_folder(const std::string& dir, bool recursive);
  [[nodiscard]] expected root_set_enabled(std::int64_t id, bool enabled);
  [[nodiscard]] expected root_rescan(std::int64_t id);
  [[nodiscard]] expected root_remove(std::int64_t id);
  [[nodiscard]] std::uint32_t folder_coverage(const std::string& dir) const;
  void note_folder_opened(const std::string& dir);
  [[nodiscard]] expected clear_index();
  [[nodiscard]] expected root_set_media(std::int64_t id, std::uint32_t media);
  [[nodiscard]] expected root_set_documents(std::int64_t id, std::uint32_t docs);  // #354: MV_AI_DOCS_*
  // docs/plans/edit-adjust.md slice 6 (mv_ai_api eyes_json): the faces in the
  // still and, for each, the same person's faces in `candidates`.
  [[nodiscard]] result<std::string> eyes_json(const std::string& path, const std::vector<std::string>& candidates);
  // docs/plans/edit-refresh.md S10 (mv_ai_api faces_json): the faces in a
  // picture handed over as pixels, and with `other` (the same size: that
  // picture changed, Enhance's restored faces) each face's cosine to the face
  // of `other` at the same place (-1: none there). Reads no file, keeps nothing.
  [[nodiscard]] result<std::string> faces_json(const rgb_frame& img, const rgb_frame* other);

  // ---- the Photos library (issue #72; macOS) --------------------------------
  // Remembers the library as a root ("photos:") and scans it. unsupported_format
  // where there is no Photos library source; permission_denied until the
  // chrome's own prompt has granted access (this never asks). [no-block]
  [[nodiscard]] result<std::int64_t> index_photos_library();
  [[nodiscard]] photos_access photos_library_access() const;

  // ---- search ------------------------------------------------------------------
  [[nodiscard]] std::uint64_t search_text(const std::string& query, const std::string& scope_dir,
                                          std::uint32_t scope, std::uint32_t kinds);
  // Transcript lines `said:` reads from now (tests: no line twice). [no-block]
  [[nodiscard]] std::size_t speech_lines() const {
    std::lock_guard lock(speech_m_);
    return speech_rows_.size();
  }
  // Clips remembered for full installs still reading (tests: none kept once idle). [no-block]
  [[nodiscard]] std::size_t speech_commits_kept() const {
    std::lock_guard lock(speech_m_);
    return speech_committed_.size() + speech_dropped_.size();
  }
  // A reader: whether search_text can answer this query now, before (or
  // without) its tower: names, dates, places, words said, files. [no-block]
  [[nodiscard]] bool answerable_now(const std::string& query);
  [[nodiscard]] std::uint64_t search_similar(const std::string& path, std::int64_t pts_ms,
                                             const std::string& scope_dir, std::uint32_t scope,
                                             std::uint32_t kinds);
  [[nodiscard]] std::uint64_t search_person(std::int64_t person, const std::string& scope_dir,
                                            std::uint32_t scope);
  [[nodiscard]] std::uint64_t search_this_person(const std::string& path, std::int64_t pts_ms);
  [[nodiscard]] result<std::uint32_t> result_count(std::uint64_t id) const;
  [[nodiscard]] result<mv_ai_result> result_at(std::uint64_t id, std::uint32_t index) const;
  [[nodiscard]] result<std::string> result_path(std::uint64_t id, std::uint32_t index) const;
  [[nodiscard]] result<std::string> result_thumb(std::uint64_t id, std::uint32_t index) const;  // [worker-thread]
  [[nodiscard]] result<std::vector<std::pair<std::int64_t, float>>> clip_matches(
      std::uint64_t id, const std::string& path) const;
  void search_release(std::uint64_t id);
  [[nodiscard]] result<std::string> result_snippet(std::uint64_t id, std::uint32_t index) const;
  // The clip's length as the index recorded it (0: a still, or not known). [worker-thread]
  [[nodiscard]] result<std::int64_t> result_duration(std::uint64_t id, std::uint32_t index) const;
  // Named people for the word being typed (query.h suggest):
  // [{"id":1,"name":"Tristan","completion":"Tristan "}]  [worker-thread]
  [[nodiscard]] std::string suggest_json(const std::string& query);

  // ---- timeline, on this day, trips (#814, #815; docs/design/17 "Timeline") -------
  // Photos and clips in scope (as a search's; `kinds` 0: both) by the day they were taken:
  // {"total":N,"undated":{"count":N,"cover":id},"days":[[20240614,12,1234],...]} newest first,
  // each [day, count, cover asset]. Months and years are the chrome's sums. [worker-thread]
  [[nodiscard]] result<std::string> timeline_json(const std::string& scope_dir, std::uint32_t scope,
                                                  std::uint32_t kinds);
  // The items of `ranges` (timeline::parse_ranges: "20240601-20240630,20230614", "none"), newest
  // first, undated ones last by id: {"paths":[...],"ids":[...]}, every one (no result-list cap).
  // invalid_arg for ranges that do not parse. [worker-thread]
  [[nodiscard]] result<std::string> timeline_items_json(const std::string& ranges, const std::string& scope_dir,
                                                        std::uint32_t scope, std::uint32_t kinds);
  // On this day for `today` (yyyymmdd, the caller's local calendar) and trips:
  // {"today":..,"places":true,"on_this_day":[{"day":..,"count":..,"cover":..}],
  //  "trips":[{"first":..,"last":..,"days":..,"count":..,"cover":..,"name":"Lisbon"}]}
  // "places" false: no add-on names places (trips are then named by their dates alone).
  // Nothing leaves the machine: labels come from the Places add-on's own database. [worker-thread]
  [[nodiscard]] result<std::string> moments_json(std::int32_t today, const std::string& scope_dir,
                                                 std::uint32_t scope, std::uint32_t kinds);
  // An asset's tile by id, as result_thumb's (a still's JPEG-512, a clip's poster). [worker-thread]
  [[nodiscard]] result<std::string> asset_thumb(std::int64_t asset) const;

  // ---- people ------------------------------------------------------------------
  [[nodiscard]] expected faces_enable(bool enable);
  // People, or with `scope` (mv_ai_scope over scope_dir, as a search) the
  // people with a face there: docs/design/17 "People in the open folder". [worker-thread]
  // #832 Clear-out (S1): one request, one answer (docs/design/17 "Clear-out").
  // {"do":"summary"|"pile"|"decide"|"undo"|"keep_pile"|"keep_like"|"staged"|"rules"|"forget", ...}
  // MV_ERR_INVALID_ARG as {"error":"..."} for a request it does not understand;
  // the read-only door answers reads only. [worker-thread]
  [[nodiscard]] std::string clearout_json(const std::string& request);
  [[nodiscard]] std::string people_json(const std::string& scope_dir = std::string(),
                                        std::uint32_t scope = MV_AI_SCOPE_ALL);
  [[nodiscard]] std::string person_faces_json(std::int64_t person); // [worker-thread]
  // Albums: the indexed files of exactly `size` bytes, {"files":[{"path","taken"}]}. [worker-thread]
  [[nodiscard]] result<std::string> assets_of_size_json(std::uint64_t size);
  // Suggested albums (docs/plans/albums.md §8): the last pass's suggestions, starting a pass in
  // the background when there is none or it is over 15 minutes old ("computing" until the first
  // is done). Never computes on the caller's thread. [no-block]
  [[nodiscard]] result<std::string> album_suggestions_json();
  [[nodiscard]] expected person_rename(std::int64_t person, const std::string& name, std::int64_t cover = 0);
  [[nodiscard]] expected person_merge(std::int64_t into, std::int64_t from);
  [[nodiscard]] expected face_reject(std::int64_t face);
  // Correcting people (docs/design/17 "Correcting people"). [worker-thread]
  // The user's merge, with the covers they saw; returns an undo token.
  [[nodiscard]] result<std::int64_t> person_merge(std::int64_t into, std::int64_t from, std::int64_t cover_into,
                                                  std::int64_t cover_from);
  [[nodiscard]] expected person_merge_undo(std::int64_t token);
  [[nodiscard]] expected faces_assign(const std::vector<std::int64_t>& faces, std::int64_t person, bool pin,
                                      bool undo = false);
  [[nodiscard]] expected faces_pin(const std::vector<std::int64_t>& faces, bool pinned);
  // {"unassigned":N,"spread":N,"to":[{"id":7,"name":"Ben","faces":2}]}
  [[nodiscard]] result<std::string> faces_reject_json(const std::vector<std::int64_t>& faces);
  // A person's faces, doubtful first, with how well the person and its rival vouch for each.
  [[nodiscard]] std::string person_review_json(std::int64_t person);
  // {"total":N,"faces":[...]}: unassigned usable faces, clearest first, with a suggestion.
  [[nodiscard]] std::string unknown_faces_json(std::uint32_t offset, std::uint32_t limit);
  // {"people":[...],"faces":[...]}: "Might also be X".
  [[nodiscard]] std::string person_suggest_json(std::int64_t person, std::uint32_t limit);
  [[nodiscard]] result<std::int64_t> face_split(const std::vector<std::int64_t>& faces);
  // "Refine": files this person's misplaced faces out (docs/design/17 "People
  // refinement"); how many left them. Only ever on request. [worker-thread]
  [[nodiscard]] result<std::uint32_t> person_refine(std::int64_t person);
  // "Merge duplicates" (docs/design/17 "Merge duplicates"): person_refine's check
  // over every face at once, then people whose faces vouch for each other
  // become one. Only ever on request. [worker-thread]
  struct dedupe_result {
    std::uint32_t merged = 0;  // people merged away
    std::uint32_t moved = 0;   // faces that moved, left, joined or regrouped
  };
  [[nodiscard]] result<dedupe_result> people_dedupe();
  // Refine / Merge duplicates in detail (docs/design/17 "Refine and Merge
  // duplicates in detail"): `dry` looks first and changes nothing. [worker-thread]
  // {"dry":b,"removed":N,"faces":[{face,path,pts_ms,box,"why","to","group","to_name"}]}
  [[nodiscard]] result<std::string> person_refine_json(std::int64_t person, bool dry);
  // {"dry":b,"merged":N,"moved":N,"merges":[{"into",.."into_name","into_faces",cover..,
  //   "from":[{"id","name","faces",cover..,"undo"}]}]}
  [[nodiscard]] result<std::string> people_dedupe_json(bool dry);

  // "Re-analyse faces" (docs/design/17 "People model"): every asset through the
  // People pass again, then one settle. [no-block]
  [[nodiscard]] expected people_reanalyse();
  [[nodiscard]] result<std::string> face_thumb(std::int64_t face) const;  // [worker-thread]

  // #398 (mv.ai.1 each_location): every indexed asset with coordinates, from
  // index.db alone, in batches (the index is locked per batch's SELECT, never
  // while `visit` runs). `visit` returning false stops: status::cancelled.
  // [worker-thread]
  static constexpr std::size_t kLocationBatch = 512;
  [[nodiscard]] expected each_location(const std::function<bool(const index_db::located&)>& visit);

  // ---- sharing an index (docs/design/17 "Sharing an index") ---------------------------
  // An export / import runs on the control thread, one at a time (status::busy
  // while one is queued or running); transfer_json reports it. [no-block]
  [[nodiscard]] result<std::uint64_t> export_index(const std::string& dest, std::vector<std::int64_t> roots,
                                                   std::uint32_t flags);
  // `map_json`: [{"id": file root, "path": folder here}]; roots left out stay out.
  [[nodiscard]] result<std::uint64_t> import_index(const std::string& file, const std::string& map_json,
                                                   std::uint32_t flags);
  // What a file holds and whether its vectors can answer here. [worker-thread]
  [[nodiscard]] result<std::string> inspect_export(const std::string& file);
  [[nodiscard]] std::string transfer_json() const;
  // docs/plans/mobile.md §5, §6: builds a catalogue generation here and delivers
  // it to `destination`'s .mediaviewer folder, on its own thread while indexing
  // goes on. status::busy while one is running. phone_json reports it. [no-block]
  [[nodiscard]] expected phone_publish(const std::string& destination);
  void phone_cancel() noexcept;
  [[nodiscard]] std::string phone_json() const;
  void transfer_cancel() noexcept;

  // ---- for tests -----------------------------------------------------------------
  // Blocks until the queue is empty and every worker idle (or `ms` elapses).
  bool wait_idle(int ms);
  bool wait_search(std::uint64_t id, int ms);
  [[nodiscard]] std::string active_spec() const;
  // Model reloads the control thread has finished (a no-op one included).
  [[nodiscard]] std::uint64_t reloads_done() const noexcept { return reloads_done_.load(); }

 private:
  struct asset_meta {
    std::string path;
    std::string key;      // path_key(path)
    std::string dir_key;  // its folder's key
    asset_kind kind = asset_kind::photo;
    std::int64_t root = 0;
    std::int64_t mtime = 0;  // unix seconds: the file's modification time
    // #404: the date taken (schema 4's taken_at: the camera's wall clock read
    // as UTC, or a Photos item's creationDate) once the backfill has read it.
    std::optional<std::int64_t> taken_at;
    bool cloud = false;      // online-only: no track reads it until fetched
    // #407: a Live Photo still's paired movie ("" none): its frames are this
    // asset's moments, and a moment opens the movie.
    std::string motion;
    std::string motion_key;  // path_key(motion)
    bool motion_cloud = false;
    // #291 (schema 4): its tags, once the backfill has read them.
    bool tags = false;
    std::string camera, lens, made_with;  // folded
    bool ai = false;
    bool has_where = false;
    std::vector<std::string> fields;      // the search fields as shown (the why)
    std::string folded;                   // search.h's folded_text rule
    // #405: rating, label and exposure (`rated` once level 2 was read).
    query::exposure_facts exposure;
    // What in: / before: / after: / since: / until: and the filter-only
    // order go by (#404): the date taken, else the file's modification time.
    [[nodiscard]] std::int64_t when() const noexcept { return taken_at ? *taken_at : mtime; }
  };
  struct result_row {
    std::int64_t asset = 0;
    std::int64_t pts_ms = -1;
    float score = 0;
    std::uint32_t kind = MV_AI_KIND_PHOTOS;
    std::uint32_t more = 0;
    std::uint32_t match = 0;  // MV_AI_MATCH_*
    float rank = 0;           // across models: margin over the generic prompts, or speech coverage
    std::string path;
    std::string snippet;      // speech: the words that matched
  };
  struct search_state {
    bool done = false;
    std::vector<result_row> rows;
    std::unordered_map<std::int64_t, std::vector<std::pair<std::int64_t, float>>> moments;
    std::unordered_map<std::int64_t, std::size_t> row_of;  // asset -> rows index while merging
  };
  struct search_job {
    std::uint64_t id = 0;
    std::function<void(search_state&)> run;
  };

  // threads
  void control_loop();
  // Settings attached with defer_models: open the towers and start workers.
  // Whatever asks for work calls it: a search (and typing one), set_setting
  // "start" and "resume_root", Rescan, an export or import, the Edit tools'
  // face reads. Folders and settings do not. Idempotent, never waits.
  void request_models();
  // defer_models, not yet requested, towers still closed.
  [[nodiscard]] bool models_held() const noexcept;
  // Search thread only, and only when defer_models: request_models then wait
  // until the towers are in, they failed, or stop. The UI thread never waits.
  void wait_for_models();
  void reader_loop();  // a reader's control thread: load, then catch up
  // A reader: the answering tower's text half, its vectors, People's names and
  // the audio index, all read-only. False when there is nothing to answer
  // from (no index yet, or the pack lacks the model that wrote it).
  bool load_reader();
  // A reader: what the app committed since the last look.
  void catch_up_reader();
  void load_assets();
  void worker_loop(unsigned index);
  void search_loop();
  // work
  enum class track : std::uint8_t { picture, faces, sound, speech, cues, text, docs, pages, meaning, scan };
  struct job {
    work_item w;
    track t = track::picture;
  };
  // `models_ok` false: the towers are not ready; only a document's words or
  // scanned pages (#354 D4) are claimed: neither needs a model.
  bool claim(std::vector<work_item>& out, track& t, bool models_ok = true);
  void process_sound(const work_item& item, const loaded_sound& sound);
  void process_speech(const work_item& item, const loaded_speech& speech);
  // #406: a clip's chapter titles and text subtitle lines (host read_cues),
  // committed in batches under kCueSpec so a kill resumes. No model.
  void process_cues(const work_item& item);
  // #403: the text in a batch of photos, read by the OS, one cue row each;
  // a clip goes to process_text_moments.
  void process_text(std::vector<work_item>& items);
  // One photo's text from pixels already decoded (at kTextEdge), committed
  // under `spec`: process_text's read, and the picture pass's when it reads
  // a photo still owed its text (one read of the file for both passes).
  void read_photo_text(const work_item& w, const rgb_frame& img, text_reader& reader, const std::string& spec);
  // The text on the moments a clip's picture pass kept: each decoded again,
  // read, one cue row at its pts_ms (the same text as the moment before is
  // not stored twice). Committed every few moments under `spec`, so a stop
  // resumes after the last; nothing is embedded.
  void process_text_moments(const work_item& item, text_reader& reader, const std::string& spec);
  // #354: a document's words (a PDF through pdf_, a DOCX through the host),
  // cut into passages (passages.h) and committed under kDocTextSpec: a PDF
  // every few pages, so a stop resumes at the next page. No model.
  void process_document(const work_item& item);
  // #354 D2: a document's page pictures through the picture tower: the first
  // kFirstPages pages and any page mostly covered by images (pdf_reader::look),
  // drawn by the host (video_frame with pts_ms the page), stored as frames
  // with kFramePage under the tower's spec, progress under doc_page_spec.
  void process_pages(const work_item& item, const loaded_clip& clip);
  // #354 D3: a document's passages through the ai-docs text model, committed
  // as passage_vecs under its spec once the words are read. A stop leaves it
  // pending: it is embedded again whole.
  void process_meaning(const work_item& item, const loaded_docs& docs);
  // The ai-docs model (or none), its generic prompts embedded, and its stored
  // vectors into meanings_. `replacing`: a piece change while running.
  void load_docs(bool replacing);
  // Meaning rows for a query: the passages that beat the generic prompts by
  // the calibrated margins, each at its page with the passage as snippet.
  void merge_meaning(search_state& st, const std::string& query, const std::function<bool(std::int64_t)>& allow,
                     std::uint32_t precision);
  // #354 D4: a PDF's pages with no text layer (a scan), drawn by the host at
  // the text edge and read by the OS (text_reader.h), stored as passages of
  // their page under scan_spec(), beside the text layer's. At most
  // kScanPagesPerClaim pages a claim, each committed (state partial, resume
  // the next page), so a stop resumes at the next page and a long scan hands
  // the worker back to the other passes between chunks.
  void process_scan(const work_item& item);
  // #354: the level (MV_AI_DOCS_* - 1) a root indexes its documents at: 0
  // Off, 1 Words, 2 Words and pages. The setting for a root that follows it.
  [[nodiscard]] std::uint32_t docs_level(std::uint32_t root_docs) const noexcept;
  // The document track's filter (claim, counts).
  [[nodiscard]] track_filter docs_filter(std::uint32_t media, std::int64_t skip,
                                         const std::vector<std::int64_t>& held) const;
  // #354 D2: the page-picture track's: documents at Words and pages.
  [[nodiscard]] track_filter pages_filter(std::uint32_t media, std::int64_t skip,
                                          const std::vector<std::int64_t>& held) const;
  // Commits' rows into cue_rows_, first dropping the asset's picture rows from
  // `replace_from` (index_db::commit_cues' rule); empties `rows`.
  void store_text(std::int64_t asset, std::int64_t replace_from, std::vector<cue_in>& rows);
  // The OS's lines as one row's text, capped.
  [[nodiscard]] static std::string joined_text(const std::vector<std::string>& lines);
  // The OS text reader's progress spec while reading text is on, else "".
  [[nodiscard]] std::string text_spec() const;
  // Its spec for clip moments (text_spec() + kMomentsSuffix), else "".
  [[nodiscard]] std::string text_moments_spec() const;
  static constexpr const char* kMomentsSuffix = "/moments";
  // #354 D4: the OS reader's spec for a document's scanned pages (its
  // spec_key() + kScanSuffix) while documents are shown, else "". Not
  // behind read_text: that switch is the photos' and clips'.
  [[nodiscard]] std::string scan_spec() const;
  // #354 D3 + D4: what a document's meaning pass waits for: its scanned
  // pages (scan_spec) where the OS reads them, else its words.
  [[nodiscard]] std::string meaning_after() const;
  static constexpr const char* kScanSuffix = "/pages";
  [[nodiscard]] std::uint32_t default_media() const;
  [[nodiscard]] platform::power power_state() const;
  // audio search
  struct speech_row {
    std::int64_t asset = 0;
    std::int64_t start_ms = 0;
    std::string text;
    std::vector<std::string> words;
  };
  // Every clip's transcript, `preferred`'s where there is one, else another
  // Whisper's (index_db::each_speech). "": no Whisper, so none.
  // Lock order wherever both are held: models_m_, then speech_m_.
  void load_speech(const std::string& preferred);
  // The same rows, read without taking a lock; `only_asset` > 0: one clip's.
  [[nodiscard]] std::vector<speech_row> read_speech(const std::string& preferred, std::int64_t only_asset = 0);
  // The one way memory changes for transcripts (models_m_, then speech_m_):
  // a window committed marks its clip dirty; settling installs dirty clips as
  // read_speech reads them now; a full install reads outside the locks, then
  // settles what was committed during the read.
  void note_speech_commit(std::int64_t asset);
  void settle_speech();
  void install_speech(const std::string& preferred, const std::function<void()>& with_locks);
  void forget_speech_locked(const std::set<std::int64_t>* assets);  // speech_m_ held; null: all
  void prune_speech_committed_locked();                              // speech_m_ held
  // #406: a clip's own text in memory, matched like transcript lines but kept
  // apart from them: removing the audio piece clears speech, never these.
  struct cue_row {
    std::int64_t asset = 0;
    std::int64_t start_ms = 0;
    cue_kind kind = cue_kind::subtitle;
    std::string text;
    std::vector<std::string> words;
  };
  void load_cues();
  // "Chapter: …" / "Subtitle: …": the snippet says which.
  [[nodiscard]] static std::string cue_snippet(const cue_row& r);
  // A file's own text as matched words: folded (core/fold.h), then the
  // speech rule's words, so "KÖLN" on a sign and a typed "koln" meet.
  [[nodiscard]] static std::vector<std::string> cue_words(std::string_view utf8);
  void merge_audio(search_state& st, const std::string& query, const std::function<bool(std::int64_t)>& allow,
                   std::uint32_t find, std::uint32_t precision);
  // #354: plain words in documents' passages (the speech rule: most of the
  // words, a word of four letters or more also its longer forms), each
  // matching passage a row at its page.
  void merge_documents(search_state& st, const std::string& query, const std::function<bool(std::int64_t)>& allow,
                       std::uint32_t precision);
  // A passage's text cut to the part around the first of `words` (folded).
  [[nodiscard]] static std::string passage_snippet(const std::string& text, const std::vector<std::string>& words);
  void process_photos(std::vector<work_item>& items, const loaded_clip& clip, bool faces_only);
  void process_video(const work_item& item, const loaded_clip& clip, bool faces_only);
  // An iCloud-only Photos clip: its local poster as one row at 0 ms, marked
  // unavailable so the whole clip is indexed once its original is on this Mac.
  void index_poster(const work_item& item, const loaded_clip& clip, std::uint32_t edge);
  void faces_of(std::int64_t asset, const std::string& path, std::int64_t pts_ms, const rgb_frame& img);
  // docs/design/17 "Faces the camera marked": the faces the camera marked in a
  // still's XMP that `found` (the full-frame pass over `shown`) does not hold,
  // looked for again in a crop of the photo at kHintEdge; added to `found`.
  void faces_from_hints(face_analyzer& model, const std::string& path, const rgb_frame& shown,
                        std::vector<face_in>& found) const;
  // #407: the moments the picture pass stored for an asset (its build
  // tower's, else the answering one's), and the People pass over exactly
  // those frames of `media` (a clip, or a Live Photo's movie). False when
  // stopping part-way.
  [[nodiscard]] std::vector<std::int64_t> stored_moments(std::int64_t asset);
  bool faces_on_moments(std::int64_t asset, const std::string& media, const std::vector<std::int64_t>& moments,
                        std::uint32_t edge);
  // #407: a Live Photo's movie sampled onto its still's id (`seed`: the
  // still's vector, so a first frame like it is not kept twice). Commits the
  // asset done; returns false only when stopping (left partial: resumes).
  bool index_motion(const work_item& item, const std::string& motion, bool motion_cloud, const loaded_clip& clip,
                    bool faces_on, std::vector<float> seed);
  // #407: a still whose movie changed: its motion vectors and faces go (the
  // index dropped the rows); the still's own vector stays.
  void motion_changed(const std::vector<std::int64_t>& ids);
  // #407: what a result row opens: the asset, or for a Live Photo moment its
  // movie (as a clip). [assets_m_ held]
  void row_target_locked(std::int64_t asset, std::int64_t pts_ms, std::string& path, std::uint32_t& kind) const;
  // False: stopping. `needs_models` false (#354, the document pass: words, no
  // model) does not wait for the picture towers to load or move to an
  // accelerator; every other wait (pause, yield, a clear, an import) holds.
  bool wait_turn(bool needs_models = true);
  mv_ai_yield yield_reason() const;
  // scans
  void scan_root(const root_row& root);
  void scan_photos(const root_row& root);
  // One folder of `root` into `batch` as scan_root walks it (`depth` as
  // host::walk), with its pairs; the walk's own result (cancelled: stopping).
  struct walk_kinds {
    bool audio = false;      // #355
    bool documents = false;  // #354
  };
  [[nodiscard]] expected walk_dir(const root_row& root, const std::string& dir, int depth, walk_kinds kinds,
                                  std::int64_t gen, std::vector<index_db::seen_file>& batch,
                                  std::vector<std::int64_t>& changed, bool& failed, std::uint64_t* listed = nullptr);
  // docs/plans/index-watcher.md: walks only the folders the host said
  // changed (MV_ADDON_TREE_* flags; a folder gone takes its rows with it).
  void scan_dirs(const root_row& root, const std::map<std::string, std::uint32_t>& dirs);
  // Tells the host which folder roots to watch when that changed (or, with
  // `retry`, to try again those it could not). `fresh` reads the roots from
  // the index rather than refresh_counts' copy (a walk is about to start).
  // Control thread.
  void sync_watch(bool retry, bool fresh);
  static void MV_CALL on_tree_change(void* user, std::uint32_t root, const char* dir_utf8, std::uint32_t flags);
  // The host's changes, once due (tree_quiet_s / tree_max_wait_s), walked
  // by root: a root with too many, or that lost some, is walked whole.
  void scan_changes(const std::map<std::string, std::uint32_t>& changes);
  // A scan's batch into the index and the asset map; false on a write error.
  bool see_batch(const root_row& root, std::vector<index_db::seen_file>& batch, std::int64_t gen,
                 std::vector<std::int64_t>& changed);
  // A scan's end: removed assets leave every index, changed ones their vectors.
  void keep_unlistable(const root_row& root, std::int64_t gen, const std::vector<std::string>* trees = nullptr);
  void end_root_scan(const root_row& root, std::int64_t gen, const std::vector<std::int64_t>& changed);
  // end_root_scan's part after the index: `gone` and `changed` leave the
  // matrices, faces and text rows.
  // `walked_whole` false: a walk that failed part way (the root is not marked
  // as checked; what it found is still indexed).
  void after_scan(const root_row& root, const std::vector<std::int64_t>& gone,
                  const std::vector<std::int64_t>& changed, bool walked_whole = true);
  void forget_vectors(const std::vector<std::int64_t>& ids);
  // Whether an unavailable Photos asset is on this Mac now (the launch check).
  [[nodiscard]] bool photos_local(const asset_row& a) const;
  // Every enabled root not held; with `watched` false, not those the host
  // watches either (the hourly backstop takes them, docs/plans/index-watcher.md).
  void scan_all(bool watched = true);
  // #291: reads the tags of assets that have none yet (new, changed, or an
  // index migrated from schema 3) through the host's tag_facts, in batches,
  // yielding to the viewer. Resumable: the index's `tags` column is the
  // bookmark. True while more remain.
  bool backfill_tags();
  void adopt_tags(const asset_tags& t);
  // #832 (Clear-out): photos indexed before their pixel statistics, measured
  // while the picture pass is idle. Returns false (never skips the wait).
  bool backfill_pixel_stats();
  [[nodiscard]] std::vector<std::int64_t> unreadable_roots() const;
  static pixel_stats_row stats_row(const asset_row& a, const pixel_measure& m);
  // Set at start and whenever a walk adds or changes a still; cleared when
  // the backfill finds nothing left.
  std::atomic<bool> pixel_stats_pending_{true};
  // Stills the backfill could not read since the last walk (control thread).
  std::unordered_set<std::int64_t> stats_skipped_;
  // #832 Clear-out (S1): the person's decisions (clearout.db, opened on first
  // use) and the looks prompts embedded by the answering tower. Under
  // clearout_m_, taken before
  // models_m_ / assets_m_ and never inside them.
  std::mutex clearout_m_;
  std::unique_ptr<clearout_db> clearout_;
  std::string looks_spec_;
  std::vector<std::vector<float>> looks_text_;
  clearout_db* clearout_db_locked();
  std::string clearout_answer_locked(const json::value& req);
  // #833: scores the pictures whose rows changed since they were scored, from
  // their stored vectors (no decode), a few seconds per turn, yielding to the
  // viewer. True while more remain. Only while the setting is on.
  bool score_sensitive();
  // Recomputes sensitive_paths_ and posts MV_ADDON_EVENT_AI_SENSITIVE when it changed.
  void refresh_sensitive();
  // The tower's head, opened once per spec (nullptr: none, or unreadable).
  std::shared_ptr<sensitive_head> head_for(const clip_meta& m);
  // Pixels and files for an asset path: a file goes to the host, a Photos
  // library key ("photos:...") to the Photos source.
  [[nodiscard]] result<rgb_frame> still_of(const std::string& path, std::uint32_t edge) const;
  [[nodiscard]] result<std::string> file_of(const std::string& path) const;  // a clip's readable file
  [[nodiscard]] result<rgb_frame> frame_of(const std::string& path, std::int64_t pts_ms, std::uint32_t edge) const;
  // A result or face tile: a JPEG in the viewer's cache, or for a Photos
  // library still the "photos:" key itself (the chrome asks PhotoKit).
  [[nodiscard]] result<std::string> tile_of(const std::string& path, std::int64_t pts_ms) const;
  // The edge the launch check asks a still at: what the picture pass reads
  // (process_photos, 448 px at the base quality), so "local" means the same.
  static constexpr std::uint32_t kPhotosProbeEdge = 448;
  // The root the indexer leaves alone: the Photos library while access is off.
  [[nodiscard]] std::int64_t skip_root() const noexcept {
    return photos_readable_ ? 0 : photos_root_.load();
  }
  void refresh_counts();
  // The spec a folder's progress is counted against: the tower indexing now,
  // else the one answering, else the index's active spec. Never empty while
  // the index holds vectors, so Settings never reads "0 of N" for a folder
  // that is done (owner report, 2026-10-05).
  [[nodiscard]] std::string counting_spec();
  // The opt-in iCloud fetch (docs/design/17 "Photos library source", 2026-10-05):
  // its thread downloads iCloud-only clips a couple ahead of the workers,
  // re-queues each at the front, and deletes its file once every track is done.
  void fetch_loop();
  // #482 T3: the model downloader's thread (dl_*).
  void download_loop();
  void kick_download();
  // #482 T4: set_setting("tier", "\"potato\"").
  [[nodiscard]] expected set_tier(const std::string& value_json);
  [[nodiscard]] mv_ai_icloud_fetch fetch_gate() const;  // why it waits; DOWNLOADING when it may go
  void fetch_reap(bool all);  // delete the files the workers are done with (all: every one)
  [[nodiscard]] bool fetch_wanted(std::int64_t asset);  // a track still wants this clip
  [[nodiscard]] std::vector<std::int64_t> fetched_ids() const;
  // Cloud files (cloud_files.h, 2026-10-05), on the same thread and under the
  // same two-on-disk rule: an online-only file is brought down in place,
  // indexed first, and made online-only again once no track wants it.
  [[nodiscard]] mv_ai_icloud_fetch cloud_gate() const;
  [[nodiscard]] bool fetch_cloud_one(std::vector<asset_row>& candidates, std::size_t& next);
  void note_hydrated() const;    // <data>/cache/cloud-fetched: the row ids given back after a crash
  void give_back_crashed();      // makes those online-only again at start
  // models
  void load_models();
  // People and Sound only ("reload", People turned on); the towers stay.
  void load_pieces();
  struct faces_parts {
    std::shared_ptr<face_analyzer> model;
    std::unique_ptr<faces_db> db;
    std::set<std::int64_t> scanned;
  };
  // With the opt-in on: `model` (opened when null) and its database.
  faces_parts open_faces_parts(const settings& s, std::shared_ptr<face_analyzer> model = nullptr);
  // The end of a re-run: every asset analysed with this model, so the faces
  // are filed into the people (a full refinement, no focus), then merged.
  // The control thread, when indexing is idle.
  void settle_people();
  struct refine_run {
    refine_output out;
    refine_stats stats;  // empty for a look first
    refine_params params;
    std::uint32_t dim = 0;
    std::uint64_t serial = 0;
    // The faces judged, and the person each is in after the moves (0 nobody;
    // a look first: after the moves it would make): find_duplicates' input.
    refine_snapshot snap;
    std::vector<std::int64_t> where;
  };
  // person 0: everyone (no focus).
  [[nodiscard]] result<refine_run> refine_person_run(std::int64_t person, bool dry);
  struct dedupe_run {
    std::vector<std::vector<std::int64_t>> groups;      // survivor first
    std::vector<std::vector<std::int64_t>> tokens;      // undo per merged member (0: not merged)
    std::map<std::int64_t, person_row> rows;
    std::uint32_t merged = 0, moved = 0;
  };
  [[nodiscard]] result<dedupe_run> people_dedupe_run(bool dry);
  std::atomic<bool> settling_{false};
  // Faces landed since the control loop last posted AI_PEOPLE (faces_of).
  std::atomic<bool> people_changed_{false};
  // #291: the Photos library's location and creation date by asset key, from
  // the last enumeration, for the tag backfill.
  struct photos_tag {
    bool has_location = false;
    double lat = 0, lon = 0;
    std::int64_t created = 0;
    // #832: PhotoKit's size, the name as shot and photos_flag bits.
    std::uint32_t width = 0, height = 0;
    std::string name;
    std::uint32_t flags = 0;
  };
  std::mutex photos_tags_m_;
  std::unordered_map<std::string, photos_tag> photos_tags_;
  std::atomic<bool> tags_pending_{true};
  // #833 (sensitive_m_ guards the maps and the set).
  mutable std::mutex sensitive_m_;
  std::map<std::string, std::shared_ptr<sensitive_head>> heads_;  // spec key -> head (or null)
  std::vector<std::string> sensitive_paths_;
  std::atomic<std::uint64_t> sensitive_gen_{1};
  std::atomic<bool> sensitive_on_{false};
  clip_meta sensitive_start_meta_;  // the stored tower's, until a model loads (models_m_)  // settings_.sensitive, readable without settings_m_
  std::atomic<bool> sensitive_refresh_{true};  // the set needs recomputing
  std::uint64_t sensitive_seen_ = 0;           // frames_version when nothing was pending (control thread)
  // The tag level this host can serve (#405): kTagsLevel, or 1 once its
  // tag_facts came back without the rating and exposure fields.
  std::atomic<int> tags_level_{kTagsLevel};
  // `replacing`: a piece reload, so an absent piece clears what it answered.
  void load_audio(const settings& s, std::uint32_t speech_quality, bool replacing);
  // Blocks until the viewer is quiet (or stopping): opening sessions contends
  // with the present loop for the GPU. False when stopping.
  bool wait_viewer_quiet();
  void load_vectors(const std::string& spec, std::uint32_t dim);
  void load_labels();  // after load_vectors: the label vocabulary into store_ (issue #85)
  std::uint32_t effective_quality(infer::backend on) const;
  // Auto with an accelerated provider: the large tower failed on it here
  // (deps_.accelerated_failure), so the small one runs (2026-10-05).
  [[nodiscard]] bool large_failed_here() const;
  // The tower is still its CPU stand-in while an accelerated provider compiles.
  [[nodiscard]] static bool upgrading(const loaded_clip& c);
  [[nodiscard]] bool upgrading() const;
  void maybe_finish_migration();
  // The answering tower and the search matrix change together (a reload, the
  // end of a migration): answer_gen_ is odd while they do, and a search that
  // saw it change starts again on the new pair, so a query vector never
  // scans vectors of another model (docs/design/17 "never mixed").
  void begin_answer_swap() noexcept { answer_gen_.fetch_add(1); }
  void end_answer_swap() noexcept { answer_gen_.fetch_add(1); }
  // An even generation (waits out a swap in progress: the vector reload).
  [[nodiscard]] std::uint64_t settled_answer_gen() const;
  // A tower taken out of service. Its last reference goes on the control
  // thread with no lock held, once nothing else holds it and it has stopped
  // settling (Core ML still compiling it: its destructor waits for that,
  // minutes on a first compile). Never under models_m_, never on a thread a
  // chrome calls from.
  void retire(std::shared_ptr<infer::embedder> model);
  void reap_retired();
  // With models_m_ held: what Settings reads of the pieces (pieces_).
  void publish_pieces_locked();
  // search helpers
  std::uint64_t submit(std::function<void(search_state&)> run);
  std::function<bool(std::int64_t)> scope_filter(const std::string& scope_dir, std::uint32_t scope,
                                                 std::uint32_t kinds) const;
  // The assets in scope, of `kinds`, dated (asset_meta::when) in [from_unix, to_unix):
  // a snapshot, so a scan never takes assets_m_.
  std::shared_ptr<std::set<std::int64_t>> scope_assets(
      const std::string& scope_dir, std::uint32_t scope, std::uint32_t kinds,
      std::int64_t from_unix = std::numeric_limits<std::int64_t>::min(),
      std::int64_t to_unix = std::numeric_limits<std::int64_t>::max()) const;
  // The picture tower's rows for a description (find_text), the query and the
  // matrix read as one pair (answer_gen_). `gate` false: no "nothing found".
  // `closest`: no rule at all, every allowed row, for group() to rank by its
  // margin over the generic prompts (engine_options::rank_when_unanswered).
  std::vector<vector_store::hit> picture_hits(const std::string& text, const std::function<bool(std::int64_t)>& allow,
                                              bool gate, std::uint32_t precision, bool closest = false);
  // Merges one model's hits into the result rows (one row per asset, its best
  // moment first). `text`: rank by margin over the generic prompts and apply
  // the "nothing found" rule; else rank by score.
  void group(search_state& st, const std::vector<vector_store::hit>& hits, bool text,
             float query_margin, std::uint32_t match = MV_AI_MATCH_PICTURE, bool stands_out = false) const;
  void add_row(search_state& st, std::int64_t asset, std::int64_t pts_ms, float score, float rank,
               std::uint32_t match, std::string snippet) const;
  static void finish(search_state& st);
  // `allowed`, newest by date created first (#412): a Photos item's
  // creationDate, a file's date taken, else its modification time; the same
  // second by path. A filter-only query, and a description the engine cannot
  // answer, list this rather than a score ranking or an empty page.
  void newest_first(search_state& st, const std::set<std::int64_t>& allowed);
  // #814: the photos and clips in scope with their capture day (timeline::capture_day over
  // taken_at, or a Photos item's creationDate while its tags are unread), from index_db's
  // dated_assets. `paths` false leaves path empty.
  struct dated_item {
    std::int64_t id = 0;
    std::optional<std::int32_t> day;
    std::int64_t wall = 0;
    std::int32_t preference = 0;
    std::optional<double> lat, lon;
    std::string path;
  };
  [[nodiscard]] result<std::vector<dated_item>> dated_in_scope(const std::string& scope_dir, std::uint32_t scope,
                                                               std::uint32_t kinds, bool paths);
  // On this day and trips (timeline::suggest) over the items in scope, which come back too (with
  // paths when asked); `places`: the Places add-on named the trips. moments_json and the
  // suggested albums (compute_suggestions) both read them from here.
  struct moments {
    std::vector<timeline::suggested> all;
    bool places = false;
    std::vector<dated_item> items;
  };
  [[nodiscard]] result<moments> find_moments(std::int32_t today, const std::string& scope_dir, std::uint32_t scope,
                                             std::uint32_t kinds, bool paths);
  // The suggested albums' trips and On this day, with their items (docs/plans/albums.md §8).
  [[nodiscard]] std::vector<suggest::suggestion> moment_suggestions();
  std::vector<float> query_vector(const loaded_clip& answer, const std::string& text);
  // sharing an index
  struct transfer_job {
    std::uint64_t id = 0;
    bool import = false;
    std::string file;
    std::vector<std::int64_t> roots;                         // export
    std::vector<std::pair<std::int64_t, std::string>> map;   // import: file root -> folder here
    std::uint32_t flags = 0;
  };
  void run_transfer(transfer_job job);  // control thread
  [[nodiscard]] std::string run_export(const transfer_job& job, mv::status& st);
  // An export's thumbnail: the viewer's cached one, else made now.
  [[nodiscard]] result<std::vector<std::uint8_t>> export_thumb(const transfer::thumb_want& w, const std::atomic<bool>& cancel);
  [[nodiscard]] std::string run_import(const transfer_job& job, mv::status& st);
  // The picture specs a file's rows may land under here, and the Quality to
  // adopt (0 none) when this index is empty and the file's tower is carried.
  struct spec_plan {
    std::set<std::string> specs;
    std::string picture;       // the file's picture spec when usable here, else ""
    std::uint32_t adopt = 0;
    std::string why_not;       // "model" | "no_models" | ""
  };
  [[nodiscard]] spec_plan plan_specs(const std::string& file_picture_spec);
  // Every in-memory view of the index from its rows again (after an import).
  void reload_from_db();
  void set_transfer_progress(double f);
  // An import holds index.db (and People) for its one transaction: a [no-block]
  // call that would write them answers status::busy rather than wait on it.
  [[nodiscard]] bool importing_elsewhere() const noexcept {
    return transferring_.load() && std::this_thread::get_id() != control_.get_id();
  }
  // settings
  void save_settings() const;
  void load_settings();
  void post(mv_addon_event_kind kind, std::uint64_t id = 0, std::int64_t payload = 0) const;

  host host_;
  engine_deps deps_;
  engine_options options_;
  // A reader's catch-up marks (reader_loop only).
  std::int64_t reader_version_ = 0;
  std::int64_t reader_frame_ = 0;  // the last picture frame id taken
  std::int64_t reader_sound_ = 0;  // the last sound frame id taken
  std::string reader_speech_spec_;
  // The Photos library (issue #72): the source, its root's id (0 none) and
  // whether it is readable now (read by the control thread each scan).
  std::unique_ptr<photos_source> photos_;
  std::atomic<std::int64_t> photos_root_{0};
  std::atomic<bool> photos_readable_{false};
  std::atomic<bool> photos_changed_{false};  // PhotoKit said so; the control thread rescans
  // Photos assets first seen this session (control thread): one that came
  // only in iCloud is asked again at each change, not only at launch.
  std::set<std::int64_t> photos_new_;
  bool photos_note_new_ = false;  // this walk's additions are new (not the library's first walk)
  std::string data_dir_;
  std::unique_ptr<index_db> db_;

  mutable std::mutex settings_m_;
  settings settings_;

  // models (swapped by the control thread; workers copy the shared_ptr)
  mutable std::mutex models_m_;
  loaded_clip build_;   // the tower indexing now (the target)
  loaded_clip answer_;  // the tower whose vectors answer queries (the active spec)
  std::uint32_t build_compute_ = MV_AI_COMPUTE_AUTO;  // the compute choice build_ opened on
  std::shared_ptr<face_analyzer> faces_model_;
  // The unknown-faces queue in answering order, and the faces.db generation it was scored at.
  std::mutex unknown_m_;
  std::shared_ptr<const std::vector<loose_face>> unknown_;
  std::uint64_t unknown_gen_ = 0;
  std::unique_ptr<faces_db> faces_;
  std::set<std::int64_t> faces_scanned_;  // under models_m_
  loaded_sound sound_;    // empty model: no ai-audio piece
  loaded_speech speech_;
  vector_store sounds_;   // the CLAP matrix (window starts as pts)
  loaded_docs docs_;      // #354 D3: empty model: no ai-docs piece
  vector_store meanings_; // its passage vectors (pts: the passage id)
  std::int64_t reader_meaning_ = 0;  // a reader: the last passage id taken
  // A reader: people and transcripts are in, so searches that need no tower answer.
  std::atomic<bool> catalogue_ready_{false};
  mutable std::mutex speech_m_;
  std::vector<speech_row> speech_rows_;
  // Under speech_m_: marks handed out in order; the clips committed and not
  // yet settled into memory, with their mark; every clip's last commit mark.
  std::uint64_t speech_mark_ = 0;
  std::map<std::int64_t, std::uint64_t> speech_dirty_;
  // Commits and drops since the oldest full install still reading began
  // (empty while none reads); the starts of the installs reading now; the
  // mark of the last clear, for an install whose read it overtook.
  std::unordered_map<std::int64_t, std::uint64_t> speech_committed_;
  std::unordered_map<std::int64_t, std::uint64_t> speech_dropped_;  // assets dropped, by mark
  std::multiset<std::uint64_t> speech_installs_;
  std::uint64_t speech_cleared_mark_ = 0;
  std::vector<cue_row> cue_rows_;  // under speech_m_ (#406)
  // #403: made on the control thread (Windows joins it to the MTA first), set
  // once under models_m_ and never replaced, so a worker may keep the pointer.
  std::unique_ptr<text_reader> text_;
  std::atomic<bool> text_none_{false};  // make_text_reader was asked and the OS has none
  // #354: made on the control thread, set once under models_m_, never
  // replaced (as text_). Null: this pack cannot read PDFs here.
  std::unique_ptr<pdf_reader> pdf_;
  std::atomic<bool> pdf_ready_{false};
  std::atomic<bool> models_ready_{false};
  std::atomic<bool> models_failed_{false};
  // Settings opened the pack without the towers (defer_models). First search
  // or set_setting "start" sets this; control_loop then load_models().
  std::atomic<bool> models_requested_{false};
  std::atomic<bool> reload_models_{false};
  std::atomic<bool> reload_pieces_{false};
  std::atomic<bool> first_compile_{false};  // this load compiles a tower for the first time
  // load_models is opening towers. The towers already in keep answering
  // searches meanwhile (a reload); the indexer waits for the new ones.
  std::atomic<bool> loading_{false};
  std::atomic<std::uint64_t> answer_gen_{0};
  std::atomic<std::uint64_t> reloads_done_{0};
  std::vector<std::shared_ptr<infer::embedder>> retired_;  // control thread only

  // What settings_json reports of the pieces, so that call (the UI thread's)
  // never takes models_m_, which a worker holds across a People database
  // write. Written under models_m_ -> pieces_m_ (a leaf).
  struct pieces_view {
    bool faces_ready = false;
    bool sound_ready = false;
    bool speech_ready = false;
    bool docs_ready = false;
    std::string docs_name;
    std::string sound_name;
    std::string speech_name;
  };
  mutable std::mutex pieces_m_;
  pieces_view pieces_;

  vector_store store_;
  mutable std::mutex assets_m_;
  std::unordered_map<std::int64_t, asset_meta> assets_;
  // path_key -> id beside assets_ (issue #174): a path's asset without a walk
  // of every indexed asset under assets_m_. Kept with assets_ under assets_m_.
  std::unordered_map<std::string, std::int64_t> asset_by_key_;
  // #407: a Live Photo movie's key -> its still's id (under assets_m_).
  std::unordered_map<std::string, std::int64_t> motion_by_key_;
  // A path's asset, or the still a Live Photo movie belongs to. [assets_m_ held]
  [[nodiscard]] std::int64_t asset_or_motion_locked(const std::string& key) const;
  void set_motion_locked(std::int64_t id, asset_meta& m, const std::string& motion, bool cloud);
  void unindex_key_locked(std::int64_t id, const std::string& key);
  void erase_asset_locked(std::int64_t id);
  [[nodiscard]] std::int64_t asset_of_key_locked(const std::string& key) const;

  // work queue. Lock order: work_m_ -> models_m_ -> assets_m_ -> status_m_;
  // no path takes an earlier one while holding a later one.
  mutable std::mutex work_m_;
  std::condition_variable work_cv_;
  std::deque<job> queue_;
  std::set<std::int64_t> in_flight_;
  std::string prefer_dir_key_;
  // The folder a host just opened, for the next claim (note_folder_opened
  // never waits on work_m_). Leaf lock: nothing is taken while it is held.
  std::mutex prefer_m_;
  std::string prefer_next_;
  bool prefer_due_ = false;
  bool queue_exhausted_ = false;
  unsigned busy_workers_ = 0;

  // control
  std::atomic<bool> stopping_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> index_full_{false};
  // Auto fell back to the small tower (large_failed_here); its reason, for the
  // status. Set by load_models; the switch is asked for once per engine.
  std::atomic<bool> small_fallback_{false};
  std::atomic<bool> fallback_asked_{false};
  std::string fallback_detail_;  // under status_m_
  std::atomic<int> yield_now_{MV_AI_YIELD_NONE};
  // "Index anyway": the user's session override of the battery pause. Never
  // saved; ended by the machine going back to AC (so the next unplug pauses
  // again) or by a restart.
  mutable std::atomic<bool> battery_override_{false};
  std::atomic<bool> clearing_{false};
  // Issue #299: the roots held since start (engine_options::hold_unfinished).
  // A leaf lock; held_list() copies the set out for a filter.
  mutable std::mutex held_m_;
  std::set<std::int64_t> held_roots_;
  [[nodiscard]] std::vector<std::int64_t> held_list() const;
  [[nodiscard]] bool held(std::int64_t root) const;
  // Lets `root` (0: every root) index again: walked first, then queued.
  // True when one was held.
  bool unhold(std::int64_t root);
  // data/resume.json, the roots with work left on any pass that is on (not
  // only their pictures), for the host to read at launch without loading the
  // pack (issue #299). Written by the control loop when that set changes. The
  // last text written, control thread.
  std::string resume_written_;
  void write_resume(const std::string& spec, const std::vector<root_row>& roots);
  // True while `root` has work left that claim would take: the picture pass
  // under `spec`, then every other pass that is on (claim's specs, filters and
  // `after`s), with no root held or skipped.
  [[nodiscard]] bool work_left_in_root(std::int64_t root, const std::string& spec);
  // The roots data/resume.json listed when this engine started: what the last
  // session left unfinished on any pass. start() holds them.
  [[nodiscard]] std::vector<std::int64_t> read_resume() const;
  std::mutex control_m_;
  std::condition_variable control_cv_;
  std::set<std::int64_t> rescan_roots_;
  bool rescan_all_ = true;
  // What the host's watch said changed (control_m_): folder -> flags, and
  // when the first and the last came (now_s()).
  std::map<std::string, std::uint32_t> dirty_dirs_;
  double dirty_first_ = 0;
  double dirty_last_ = 0;
  // The set last sent to watch_tree (control thread), and whether one is on.
  std::vector<std::int64_t> watch_ids_;
  std::vector<std::string> watch_paths_;
  bool watching_ = false;
  // Roots on a network share (control thread): the host may stop telling
  // without an error, so they keep the 15-minute walk.
  std::set<std::int64_t> network_roots_;
  std::atomic<bool> scanning_{true};  // the control thread is scanning (wait_idle)
  // The roots the control thread is walking now (control_m_; 0 = every root):
  // roots_json's "scanning", so Rescan shows it is working.
  std::set<std::int64_t> scanning_roots_;
  std::thread control_;
  std::vector<std::thread> workers_;

  // The iCloud fetch: at most kFetchAhead clips on disk, keyed by asset id;
  // file_of answers these paths for their "photos:" keys.
  struct fetched_clip {
    std::int64_t id = 0;
    std::string key;   // "photos:<localIdentifier>"
    std::string file;  // under <data>/cache/icloud; a cloud file: the file itself
    bool in_place = false;  // a cloud file brought down where it is: given back, not deleted
  };
  std::thread fetch_thread_;
  // #482 T3: the model downloader. download_loop runs deps_.fetch_models when
  // kicked (start with a tier chosen, a tier change, a piece installed,
  // Retry); dl_stop_ cancels it (Cancel, a tier change, stop).
  std::thread download_thread_;
  std::mutex dl_m_;
  std::condition_variable dl_cv_;
  bool dl_kick_ = false;
  std::atomic<bool> dl_stop_{false};
  std::atomic<bool> dl_running_{false};
  fetch_progress dl_progress_;  // under dl_m_
  std::atomic<bool> models_waiting_{false};  // the towers' files are still to come
  std::atomic<bool> kick_{false};            // set_setting: kick the downloader once unlocked
  std::atomic<bool> quiet_sounds_{false};    // the tier's sounds_off_by_default (control thread)
  mutable std::mutex machine_m_;
  std::string machine_json_;  // the local check (machine.h), made once on the control thread
  mutable std::mutex fetch_m_;
  std::condition_variable fetch_cv_;
  std::vector<fetched_clip> fetched_;     // under fetch_m_
  std::set<std::int64_t> fetch_skip_;     // iCloud did not answer for these this run (fetch thread)
  std::atomic<std::uint32_t> fetch_state_{MV_AI_ICLOUD_OFF};
  std::atomic<float> fetch_progress_{0};
  std::atomic<std::uint64_t> fetched_count_{0};
  std::atomic<std::uint64_t> icloud_left_{0};
  std::unique_ptr<cloud_files> cloud_;
  // #355: "audio_files" was turned off: the control thread deletes the audio
  // assets (index_db::remove_kind) and drops them from memory.
  std::atomic<bool> drop_audio_{false};
  // Its value for the walk and the search, read without settings_m_.
  std::atomic<bool> audio_files_{false};
  void drop_audio();
  // #354: "document_files" turned off: the control thread deletes every
  // document with its text (index_db::remove_kind). Its value and doc_index's
  // for the walk, the claim and the search, read without settings_m_.
  std::atomic<bool> drop_documents_{false};
  std::atomic<bool> document_files_{false};
  std::atomic<std::uint32_t> doc_index_{1};
  void drop_documents();
  // #354 D2: a Documents level went below Words and pages (the setting or a
  // folder's choice): the control thread deletes those documents' page
  // pictures (index_db::drop_pages) and takes them out of the matrix.
  std::atomic<bool> drop_pages_{false};
  void drop_pages();
  std::atomic<bool> fetch_wake_{false};  // a fetch setting changed: look again now
  std::set<std::int64_t> cloud_skip_;  // the provider would not bring these down this run (fetch thread)
  std::atomic<std::uint32_t> cloud_state_{MV_AI_ICLOUD_OFF};
  std::atomic<float> cloud_progress_{0};
  std::atomic<std::uint64_t> cloud_fetched_count_{0};
  // Roots whose last walk failed (unreadable, offline), under status_m_.
  std::set<std::int64_t> root_errors_;
  // docs/plans/index-watcher.md: the folder roots the host watches for us
  // (status_m_; roots_json's "watching", the backstop's skip).
  std::set<std::int64_t> watched_roots_;

  // status
  mutable std::mutex status_m_;
  mv_ai_status status_{};
  struct tick {
    double t = 0;
    double units = 0;
    std::uint64_t frames = 0;
  };
  std::deque<tick> ticks_;
  counts counts_{};
  // The text passes' counts (cue, photo text, clip-moment text), kept between
  // refreshes: three queries over every asset are ~14 ms at 25 k assets, so an
  // idle refresh (once a second) reuses them unless something can have moved
  // them (text_counts_due_, the picture counts or spec, work pending) or 30 s
  // have passed. Under status_m_.
  struct text_counts {
    counts cues, photos, moments, docs, pages, meaning, scans;
    std::string key;  // the specs and picture counts they were taken with
    double at = -1e9;
  };
  text_counts text_counts_;
  // Set by a cue or text commit and by read_text: the next refresh counts again.
  std::atomic<bool> text_counts_due_{true};
  std::string active_root_;
  std::map<std::int64_t, std::pair<std::uint64_t, std::uint64_t>> root_counts_;  // assets, done
  std::vector<root_row> roots_cache_;
  double units_done_ = 0;          // under status_m_
  std::uint64_t frames_done_ = 0;  // under status_m_

  // search
  std::thread search_thread_;
  mutable std::mutex search_m_;
  std::condition_variable search_cv_;
  std::deque<search_job> search_queue_;
  std::map<std::uint64_t, std::shared_ptr<search_state>> searches_;
  std::uint64_t next_search_ = 1;
  std::mutex text_cache_m_;

  // sharing an index
  mutable std::mutex transfer_m_;
  std::deque<transfer_job> transfer_queue_;  // at most one
  std::uint64_t next_transfer_ = 1;
  struct transfer_view {
    std::uint64_t id = 0;
    bool import = false;
    bool running = false;
    bool done = false;
    std::int32_t status = 0;  // mv_status once done
    double fraction = 0;
    std::string outcome;      // the finished job's counts, a JSON object
  } transfer_;
  std::atomic<bool> transfer_cancel_{false};

  // Phone access: one publish at a time, on its own thread, so a share that
  // hangs holds up only this and never the control thread.
  struct phone_view {
    bool running = false;
    std::string phase;   // "building" / "sending"
    double fraction = 0;
    std::string error;   // "" / unreachable / other_library / no_index / no_folders / cancelled / failed
    std::string library_id;
    std::string destination;
    std::uint64_t generation = 0;   // the last one that became current
    std::uint64_t high_water = 0;   // the highest ever used: never used twice
    std::uint64_t epoch = 1;
    std::string public_key_hex;
    std::string fingerprint;
    std::int64_t published_unix = 0;
    std::uint64_t assets = 0;
    std::map<std::string, std::string> root_ids;  // index root id -> stable id
    bool auto_on = true;           // a quiet scan publishes (the person turned it on by publishing)
    std::uint64_t runs = 0;        // publishes started, either way
    std::uint64_t thumbs_made = 0;
    bool thumbs_left = false;      // the last run stopped short: the next hour carries on
    std::uint64_t waiting = 0;     // built here, not on the share yet
    std::uint64_t waiting_assets = 0;
    std::int64_t waiting_created = 0;
    std::string stamp;             // the index as the current generation has it
    std::string waiting_stamp;
    double last_attempt = 0;       // wall clock: at most hourly survives a restart
    std::vector<catalog::root_map> roots;  // as last seen on the share, for building while it is away
    std::string share_device;      // its volume, to tell whether a new folder is on it
    // A generation that failed to land waits longer each time, until the share
    // or its free space changes.
    int retries = 0;
    double retry_at = 0;           // wall clock
    bool share_seen = true;
    std::uint64_t last_free = 0;
    std::string deliver_error;     // said again while waiting out the back-off
    std::uint64_t needs_bytes = 0; // no_space: what the generation needs
    std::uint64_t deliver_attempts = 0;
  };
  void load_phone_state();
  [[nodiscard]] bool save_phone_state() const;
  [[nodiscard]] bool write_phone_state(const phone_view& v) const;
  void finish_phone(const std::function<void(phone_view&)>& change, const std::string& error);
  bool start_phone_thread(const char* phase, const std::function<bool(const phone_view&)>& admit,
                          std::function<void()> body);
  void run_phone_publish(const std::string& destination, bool automatic);
  void run_phone_deliver();
  void deliver_phone_generation(const std::vector<std::uint8_t>& secret, const std::vector<std::uint8_t>& public_key,
                                const std::string& library_id, const std::function<void(const std::string&)>& finish,
                                const std::function<void(const char*, double)>& set_progress);
  void phone_publish_auto();
  void phone_deliver_waiting();
  void phone_tick(bool walked);
  void fill_phone_thumbs(catalog::thumb_store& store, const std::vector<std::int64_t>& roots,
                         const std::string& destination, bool& left);
  [[nodiscard]] result<std::vector<std::uint8_t>> phone_thumb(const catalog::thumb_want& w);
  void note_phone_delivery_failed(const std::string& why);
  [[nodiscard]] std::uint64_t phone_bytes_needed(const std::string& gen_dir, const std::vector<catalog::shared_file>& shared,
                                                 const std::string& destination) const;
  [[nodiscard]] std::vector<std::int64_t> phone_carried_roots();
  [[nodiscard]] std::string phone_stamp(std::span<const std::int64_t> roots) const;
  [[nodiscard]] result<std::vector<std::string>> stored_place_matches(const std::string& place);
  // The publisher key, shared with the app's Phone access (catalogue/publisher.h).
  [[nodiscard]] result<std::vector<std::uint8_t>> phone_key(bool make);
  bool adopt_phone_library(const std::string& destination, std::span<const std::uint8_t> public_key);
  mutable std::mutex phone_m_;
  mutable std::mutex phone_save_m_;  // taken before phone_m_
  bool phone_stopped_ = false;       // under phone_m_: stop() has taken the thread
  phone_view phone_;
  std::atomic<bool> phone_cancel_{false};
  std::thread phone_thread_;
  // Suggested albums: one pass at a time on its own thread, joined in stop().
  std::mutex suggest_m_;
  std::thread suggest_thread_;     // under suggest_m_
  bool suggest_running_ = false;   // under suggest_m_
  std::string suggest_json_;       // under suggest_m_: the last pass's answer, "" before one
  std::chrono::steady_clock::time_point suggest_at_{};  // under suggest_m_
  [[nodiscard]] std::string compute_suggestions();
  // The control thread's alone (phone_tick).
  bool phone_check_ = true;      // compare the index with the published stamp, once
  bool phone_was_busy_ = false;
  bool phone_changed_ = false;
  double phone_quiet_since_ = 0;
  double phone_next_poll_ = 0;
  std::map<std::string, bool> phone_root_on_share_;  // folders added since the last build
  std::atomic<bool> phone_recheck_{false};      // a delivery found this generation can never land
  std::atomic<double> phone_cancelled_at_{0};   // wall clock
  std::atomic<bool> transferring_{false};  // workers wait (an import)
  std::deque<std::pair<std::string, std::vector<float>>> text_cache_;
};

// Media by name, for the walk only (the host still probes bytes when it
// decodes; docs/design/04 "probe by magic bytes"): what is worth offering it.
// 3 is an audio file (#355), which the walk offers only while audio_files is
// on, and 4 a document (#354: PDF, DOCX), only while document_files is.
[[nodiscard]] int media_kind_of_name(const std::string& name) noexcept;  // 0 none, 1 photo, 2 video, 3 audio, 4 document
// An asset kind as the MV_AI_KIND_* bit a search filters and a result carries.
[[nodiscard]] std::uint32_t kind_bit(asset_kind kind) noexcept;
// A comparable form of a path: '/' separators, no trailing '/', and on
// Windows ASCII case folded.
[[nodiscard]] std::string path_key(const std::string& path);

}  // namespace mv::ai
