// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/ai/engine.h"
#include "catalogue/publisher.h"
#include "catalogue/catalog_chain.h"

#include <ctime>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include "addons/ai/face_hints.h"
#include "addons/ai/machine.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <algorithm>
#include <numeric>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>

#include "addons/ai/passages.h"
#include "addons/ai/pixel_stats.h"
#include "addons/ai/platform.h"
#include "addons/ai/query.h"
#include "addons/ai/suggest.h"
#include "addons/ai/transfer.h"
#include "addons/ai/vocabulary.h"
#include "core/fold.h"
#include "core/json.h"

namespace mv::ai {
namespace {

using clock = std::chrono::steady_clock;

double now_s() {
  return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

std::int64_t unix_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string lower_ascii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string extension_of(const std::string& name) {
  const std::size_t dot = name.find_last_of('.');
  const std::size_t slash = name.find_last_of("/\\");
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
  return lower_ascii(name.substr(dot + 1));
}

// Folders nothing should index (docs/design/10 PR 26's housekeeping list).
bool housekeeping(const std::string& key) {
  for (const char* part : {"/@eadir/", "/#recycle/", "/$recycle.bin/", "/system volume information/",
                           "/.trashes/", "/.spotlight-v100/"}) {
    if (lower_ascii(key).find(part) != std::string::npos) return true;
  }
  return false;
}

std::filesystem::path fs_path(const std::string& utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string join(const std::string& dir, const std::string& name) {
  if (dir.empty()) return name;
  const char last = dir.back();
  return (last == '/' || last == '\\') ? dir + name : dir + "/" + name;
}

float max_dot(std::span<const float> v, const std::vector<std::vector<float>>& set) {
  float best = -1;
  for (const auto& g : set) best = std::max(best, infer::dot(v, g));
  return best < -0.5f ? 0.0f : best;
}

std::string key_parent(const std::string& key) {
  const std::size_t slash = key.find_last_of('/');
  return slash == std::string::npos ? std::string() : key.substr(0, slash);
}

// The folder an asset counts as in: its parent, or the library for a Photos
// asset (its identifier's slashes are not folders).
std::string dir_of(const std::string& key) {
  return is_photos_key(key) ? std::string(kPhotosRoot) : key_parent(key);
}

bool under(const std::string& key, const std::string& dir_key) {
  return key.size() > dir_key.size() && key.compare(0, dir_key.size(), dir_key) == 0 &&
         key[dir_key.size()] == '/';
}

void copy_str(char* dst, std::size_t cap, const std::string& src) {
  const std::size_t n = std::min(src.size(), cap - 1);
  std::memcpy(dst, src.data(), n);
  dst[n] = '\0';
}

constexpr std::size_t kPhotoBatch = 4;
// Small text on a sign or a shirt needs pixels: a 2,048 px decode, not the
// picture pass's 448. A clip's moment is decoded at the same edge (capped at
// the clip's own size by the host).
constexpr std::uint32_t kTextEdge = 2048;

// #354 D3: passages embedded per run of the text model, between wait_turns.
constexpr std::size_t kMeaningBatch = 16;
constexpr std::size_t kFrameBatch = 8;
constexpr std::int32_t kMaxTries = 3;
// resume.json (issue #299) is rewritten at most this often while nothing is
// walked, and only when its text changes.
constexpr double kResumeWriteSeconds = 5.0;
// The iCloud fetch: clips on disk ahead of the workers, and the free space it
// leaves alone (2026-10-05).
constexpr std::size_t kFetchAhead = 2;
constexpr std::uint64_t kFetchMinFreeBytes = 10'000'000'000;
constexpr std::uint32_t kPeopleMinFaces = 2;
// Below this many photos and clips in view (the open folder's, or the whole
// index), one face is enough to be listed: in a small folder nobody may be in
// two photos, and People read "No people found yet" over five clear faces
// (owner report, 2026-10-05). A large library keeps two, so a stranger in one
// photo does not fill the grid.
constexpr std::size_t kPeopleSmallSet = 100;

std::uint32_t people_min_faces(std::size_t assets) noexcept {
  return assets < kPeopleSmallSet ? 1u : kPeopleMinFaces;
}

}  // namespace

// ---- names and keys ---------------------------------------------------------------

int media_kind_of_name(const std::string& name) noexcept {
  static const char* const photos[] = {"jpg", "jpeg", "jpe", "png", "bmp", "gif", "tif", "tiff", "webp",
                                       "heic", "heif", "hif", "avif", "ico", "dng", "cr2", "cr3", "crw",
                                       "nef", "nrw", "arw", "srf", "sr2", "raf", "orf", "rw2", "pef",
                                       "srw", "x3f", "3fr", "erf", "kdc", "mrw", "iiq", "rwl", "raw"};
  static const char* const videos[] = {"mp4", "m4v", "mov", "mkv", "webm", "avi", "ts", "mts",
                                       "m2ts", "mpg", "mpeg", "3gp", "wmv"};
  const std::string ext = extension_of(name);
  if (ext.empty()) return 0;
  for (const char* e : photos) {
    if (ext == e) return 1;
  }
  for (const char* e : videos) {
    if (ext == e) return 2;
  }
  // #355: MP3 and iTunes M4A / M4P (io::is_audio_name's set).
  for (const char* e : {"mp3", "m4a", "m4p"}) {
    if (ext == e) return 3;
  }
  // #354: PDF and DOCX (io::is_document_name's set).
  if (ext == "pdf" || ext == "docx") return 4;
  return 0;
}

std::uint32_t kind_bit(asset_kind kind) noexcept {
  switch (kind) {
    case asset_kind::video: return MV_AI_KIND_VIDEOS;
    case asset_kind::audio: return MV_AI_KIND_AUDIO;
    case asset_kind::document: return MV_AI_KIND_DOCUMENTS;
    default: return MV_AI_KIND_PHOTOS;
  }
}

std::string path_key(const std::string& path) {
  std::string k = path;
  for (char& c : k) {
    if (c == '\\') c = '/';
  }
  while (k.size() > 1 && k.back() == '/') k.pop_back();
#if defined(_WIN32)
  k = lower_ascii(std::move(k));
#endif
  return k;
}

// ---- lifetime ------------------------------------------------------------------------

engine::engine(const mv_host_api* api, engine_deps deps, engine_options options)
    : host_(api), deps_(std::move(deps)), options_(options) {
  status_.struct_size = sizeof(mv_ai_status);
  status_.state = MV_AI_STATE_LOADING;
  status_.eta_low_seconds = -1;
  status_.eta_high_seconds = -1;
}

engine::~engine() { stop(); }

expected engine::start() {
  MV_TRY(std::string dir, host_.data_dir());
  data_dir_ = dir;
  if (options_.read_only) {
    // A reader creates nothing: no folder, no schema, no settings file.
    load_settings();
    MV_TRY(auto db, index_db::open_read_only(join(data_dir_, "index.db"), options_.immutable));
    db_ = std::move(db);
  } else {
    MV_TRY_VOID(host_.make_directories(data_dir_));
    load_settings();
    load_phone_state();
    MV_TRY(auto db, index_db::open(join(data_dir_, "index.db")));
    db_ = std::move(db);
  }
  load_assets();
  load_cues();
  roots_cache_ = db_->roots();
  // A reader (the search agent) never touches PhotoKit: that would ask for
  // Photos access from a background process. It still knows the Photos root.
  if (!options_.read_only) photos_ = deps_.photos ? deps_.photos() : make_photos_source();
  if (!options_.read_only) cloud_ = deps_.cloud ? deps_.cloud() : make_cloud_files();
  for (const root_row& r : roots_cache_) {
    if (is_photos_key(r.path)) photos_root_ = r.id;
  }
  if (options_.hold_unfinished && !options_.read_only) {
    // Issue #299: what a quit or a kill left part-way waits for Resume. Read
    // before any walk or model load: the roots with pictures left, and every
    // root the last session's resume.json listed. That file counts every pass
    // (documents, clip text, sounds, speech, People), whose specs need models
    // this start has not loaded; without it those passes carried on unasked.
    const std::string spec = db_->meta("active_spec");
    const std::vector<std::int64_t> listed = read_resume();
    const track_filter pictures{true, MV_AI_MEDIA_PICTURES, default_media(), 0, {}};
    std::lock_guard lock(held_m_);
    for (const root_row& r : roots_cache_) {
      if (!r.enabled) continue;
      if (std::find(listed.begin(), listed.end(), r.id) != listed.end() ||
          (!spec.empty() && db_->pending_in_root(r.id, spec, kMaxTries, pictures) > 0)) {
        held_roots_.insert(r.id);
      }
    }
  }
  if (!options_.read_only) {
    // #482: an index made before tiers came from the Default tier's towers:
    // that install already chose, and keeps them without asking.
    std::lock_guard lock(settings_m_);
    if (settings_.tier.empty() && !db_->meta("active_spec").empty()) settings_.tier = "default";
  }
  if (deps_.set_tier) {
    std::lock_guard lock(settings_m_);
    deps_.set_tier(settings_.tier);
  }
  // #833: the flagged set now, from the stored tower's scores and levels, so
  // nothing shows unblurred while the models load.
  if (!options_.read_only && deps_.clip_meta_of) {
    if (auto m = deps_.clip_meta_of(db_->meta("active_spec"))) {
      std::lock_guard lock(models_m_);
      sensitive_start_meta_ = std::move(*m);
    }
  }
  if (!options_.read_only) refresh_sensitive();
  if (options_.read_only) {
    control_ = std::thread([this] { reader_loop(); });
  } else {
    control_ = std::thread([this] { control_loop(); });
    if (photos_ || cloud_) fetch_thread_ = std::thread([this] { fetch_loop(); });
    if (deps_.fetch_models) download_thread_ = std::thread([this] { download_loop(); });
    bool chosen = false;
    {
      std::lock_guard lock(settings_m_);
      chosen = !settings_.tier.empty();
    }
    // Nothing downloads until a tier is chosen (the picker); with one, what
    // is missing of it (a cut download, a piece installed) comes now.
    // Settings without the towers (defer_models): the download waits until
    // request_models, so opening Settings does not fetch weights.
    if (chosen && !options_.defer_models) kick_download();
  }
  search_thread_ = std::thread([this] { search_loop(); });
  return {};
}

void engine::load_assets() {
  std::unordered_map<std::int64_t, asset_meta> all;
  std::unordered_map<std::string, std::int64_t> by_key;
  for (asset_row& a : db_->all_assets()) {
    asset_meta m;
    m.key = path_key(a.path);
    m.dir_key = dir_of(m.key);
    m.path = std::move(a.path);
    m.kind = a.kind;
    m.root = a.root_id;
    m.mtime = a.mtime;
    m.cloud = a.cloud;
    m.motion = std::move(a.motion);
    m.motion_cloud = a.motion_cloud;
    by_key[m.key] = a.id;
    all.emplace(a.id, std::move(m));
  }
  {
    std::lock_guard lock(assets_m_);
    assets_ = std::move(all);
    asset_by_key_ = std::move(by_key);
    motion_by_key_.clear();
    for (auto& [id, m] : assets_) {
      if (m.motion.empty()) continue;
      m.motion_key = path_key(m.motion);
      motion_by_key_[m.motion_key] = id;
    }
  }
  (void)db_->each_tags([this](const asset_tags& t) { adopt_tags(t); });
  tags_pending_ = true;
}

namespace {
// The fields as asset_text holds them: as shown, U+001F between.
std::vector<std::string> split_fields(const std::string& s) {
  std::vector<std::string> out;
  std::size_t b = 0;
  while (b <= s.size() && !s.empty()) {
    const std::size_t e = s.find('\x1f', b);
    out.push_back(s.substr(b, e == std::string::npos ? std::string::npos : e - b));
    if (e == std::string::npos) break;
    b = e + 1;
  }
  return out;
}
std::string folded_fields(const std::vector<std::string>& fields) {
  std::string out;
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (i) out.push_back('\x1f');
    text::fold_into(out, fields[i]);
  }
  return out;
}
// Where `word` starts a word of `folded` (at its start, or after a byte that
// is not a letter or digit: "r5" in "canon eos r5", "70" in "rf24-70mm"), or
// npos. A bare substring would rank "cat" in "location" or "dedicated" above
// every picture of a cat.
std::size_t find_word_start(const std::string& folded, const std::string& word) {
  const auto letter = [](unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c >= 0x80;
  };
  for (std::size_t at = folded.find(word); at != std::string::npos; at = folded.find(word, at + 1)) {
    if (at == 0 || !letter(static_cast<unsigned char>(folded[at - 1]))) return at;
  }
  return std::string::npos;
}
// search.h's match_fields, at word starts (Local search ranks these first):
// every word somewhere; the first word's field, or -1.
int match_fields(const std::string& folded, const std::vector<std::string>& words) {
  if (words.empty() || folded.empty()) return -1;
  int first = -1;
  for (std::size_t w = 0; w < words.size(); ++w) {
    const std::size_t at = find_word_start(folded, words[w]);
    if (at == std::string::npos) return -1;
    if (w == 0) first = static_cast<int>(std::count(folded.begin(), folded.begin() + static_cast<std::ptrdiff_t>(at), '\x1f'));
  }
  return first;
}
}  // namespace

// ---- sensitive content (#833) ------------------------------------------------------

std::shared_ptr<sensitive_head> engine::head_for(const clip_meta& m) {
  std::lock_guard lock(sensitive_m_);
  if (auto it = heads_.find(m.spec_key); it != heads_.end()) return it->second;
  std::shared_ptr<sensitive_head> h;
  if (!m.sensitive_file.empty()) {
    if (auto opened = sensitive_head::open(m.sensitive_file); opened && opened->dim() == m.dim) {
      h = std::make_shared<sensitive_head>(std::move(*opened));
    }
  }
  heads_[m.spec_key] = h;  // a missing or unreadable head is not retried every turn
  return h;
}

bool engine::score_sensitive() {
  if (sensitive_refresh_.exchange(false)) refresh_sensitive();
  {
    std::lock_guard lock(settings_m_);
    if (!settings_.sensitive) return false;
  }
  // The tower answering first (its rows are the ones that blur now), then
  // the one a migration is indexing, so its rows are ready when it answers.
  std::vector<clip_meta> towers;
  {
    std::lock_guard lock(models_m_);
    if (!answer_.meta.spec_key.empty()) towers.push_back(answer_.meta);
    if (!build_.meta.spec_key.empty() && build_.meta.spec_key != answer_.meta.spec_key) {
      towers.push_back(build_.meta);
    }
  }
  if (towers.empty()) return false;
  const std::uint64_t version = db_->frames_version();
  if (version == sensitive_seen_) return false;  // nothing committed since all was scored
  const auto started = std::chrono::steady_clock::now();
  bool wrote = false, more = false;
  std::vector<moment_score> moments;
  for (const clip_meta& m : towers) {
    const std::shared_ptr<sensitive_head> head = head_for(m);
    if (!head) continue;
    std::vector<float> v(m.dim);
    bool done = false;
    while (!stopping_ && !more && std::chrono::steady_clock::now() - started < std::chrono::seconds(2)) {
      const std::vector<index_db::sensitive_todo> todo = db_->sensitive_pending(m.spec_key, 128);
      if (todo.empty()) {
        done = true;
        break;
      }
      std::vector<index_db::sensitive_score_in> rows;
      rows.reserve(todo.size());
      for (const index_db::sensitive_todo& t : todo) {
        if (stopping_) return true;
        // The viewer first, as the tag backfill does: what is scored is kept.
        if (host_.should_yield()) {
          more = true;
          break;
        }
        moments.clear();
        (void)db_->each_frame_of(t.asset, m.spec_key, [&](const frame_out& f) {
          if (f.emb.size() != m.dim) return;
          for (std::size_t i = 0; i < v.size(); ++i) v[i] = static_cast<float>(f.emb[i]) * f.scale;
          moments.push_back({f.pts_ms, head->score(v)});
        });
        const asset_score a = combine_moments(moments);
        rows.push_back({t.asset, a.score, a.pts_ms, t.frames});
      }
      if (!rows.empty() && db_->put_sensitive(m.spec_key, rows)) wrote = true;
    }
    if (!done) {
      more = true;
      break;
    }
  }
  if (!more && !stopping_) sensitive_seen_ = version;
  if (!more && std::chrono::steady_clock::now() - started >= std::chrono::seconds(2)) more = true;
  if (wrote) refresh_sensitive();
  return more;
}

void engine::refresh_sensitive() {
  bool on = false;
  std::uint32_t level = 1;
  {
    std::lock_guard lock(settings_m_);
    on = settings_.sensitive;
    level = settings_.sensitive_level;
  }
  const bool was_on = sensitive_on_.load();
  std::vector<std::string> paths;
  if (on && db_) {
    // The tower answering searches: its scores and its thresholds. One that
    // has no head (an older pack) blurs only what a person marked.
    clip_meta m;
    {
      std::lock_guard lock(models_m_);
      m = !answer_.meta.spec_key.empty() ? answer_.meta
          : !build_.meta.spec_key.empty() ? build_.meta : sensitive_start_meta_;
    }
    const float threshold = m.sensitive_file.empty()
                                ? 2.0f
                                : m.sensitive_levels[std::min<std::uint32_t>(level, kSensitivityLevels - 1)];
    for (index_db::sensitive_row& r : db_->sensitive_rows(m.spec_key)) {
      const float score = r.score < 0 ? 0.0f : r.score;
      const auto mark = r.mark < 0 ? sensitive_mark::none
                                   : (r.mark > 0 ? sensitive_mark::blur : sensitive_mark::not_sensitive);
      if (is_flagged(r.score < 0 ? -1.0f : score, threshold, mark)) paths.push_back(std::move(r.path));
    }
    std::sort(paths.begin(), paths.end());
  }
  bool changed = false;
  {
    // The switch and the paths together: a reader never sees "off" beside the
    // old paths, nor "on" before them.
    std::lock_guard lock(sensitive_m_);
    if (paths != sensitive_paths_) {
      sensitive_paths_ = std::move(paths);
      changed = true;
    }
    sensitive_on_.store(on);
  }
  if (changed) sensitive_gen_.fetch_add(1);
  // Turning it on or off with nothing flagged still changes what the app offers.
  if (changed || on != was_on) post(MV_ADDON_EVENT_AI_SENSITIVE);
}

std::vector<std::string> engine::sensitive_paths(std::uint64_t* generation) const {
  std::lock_guard lock(sensitive_m_);
  if (generation) *generation = sensitive_generation();
  return sensitive_paths_;
}

void engine::adopt_tags(const asset_tags& t) {
  std::lock_guard lock(assets_m_);
  auto it = assets_.find(t.id);
  if (it == assets_.end()) return;
  asset_meta& m = it->second;
  m.tags = true;
  m.camera = text::fold(t.camera);
  m.lens = text::fold(t.lens);
  m.made_with = text::fold(t.made_with);
  m.ai = t.ai;
  m.has_where = t.has_where;
  m.taken_at = t.taken_at;
  m.exposure = query::exposure_facts{};
  if (t.level >= 2) {
    m.exposure.rated = t.rating.has_value();
    m.exposure.rating = t.rating.value_or(0);
    m.exposure.label = text::fold(t.label);
    m.exposure.iso = t.iso;
    m.exposure.aperture_x100 = t.aperture_x100;
    m.exposure.focal_mm = t.focal_mm;
    m.exposure.shutter_us = t.shutter_us;
  }
  m.fields = split_fields(t.text);
  m.folded = folded_fields(m.fields);
}

// #832 review: the roots whose files cannot be read now, which the backfills
// leave for later: held ones, the Photos library without access, and those
// whose last walk failed (a drive unplugged, a share offline).
std::vector<std::int64_t> engine::unreadable_roots() const {
  std::vector<std::int64_t> out = held_list();
  out.push_back(skip_root());
  std::lock_guard lock(status_m_);
  out.insert(out.end(), root_errors_.begin(), root_errors_.end());
  return out;
}

// #832 (Clear-out): one measurement as an index row.
pixel_stats_row engine::stats_row(const asset_row& a, const pixel_measure& m) {
  pixel_stats_row r;
  r.asset = a.id;
  r.mtime = a.mtime;
  r.size = a.size;
  r.edge = m.edge;
  r.mean = m.mean;
  r.spread = m.spread;
  r.sharp = m.sharp;
  r.dark = m.dark;
  r.bright = m.bright;
  return r;
}

// #832 (Clear-out): photos indexed before the statistics existed are measured
// here, once each, on a kStatsEdge decode. Only when the picture pass itself
// would run (not paused, not full, not clearing or transferring, no reason to
// yield such as the battery) and has nothing to do (it measures what it
// decodes itself), never in a held root; about a second per control-loop turn. A still that cannot be read here
// (only in iCloud, damaged) is stored as measured with nothing (edge 0), so
// it is not asked again until it changes.
bool engine::backfill_pixel_stats() {
  if (!pixel_stats_pending_.load()) return false;
  if (paused_ || index_full_ || clearing_ || transferring_ || yield_reason() != MV_AI_YIELD_NONE) return false;
  {
    std::lock_guard wl(work_m_);
    if (!queue_exhausted_ || busy_workers_ != 0) return false;
  }
  const std::vector<std::int64_t> skip = unreadable_roots();
  const auto started = std::chrono::steady_clock::now();
  while (!stopping_ && std::chrono::steady_clock::now() - started < std::chrono::seconds(1)) {
    // Assets that could not be read this run (control thread only) are passed
    // over, so the same few never hold back the rest.
    std::vector<asset_row> todo;
    for (asset_row& a : db_->assets_needing_pixel_stats(16 + stats_skipped_.size(), skip)) {
      if (!stats_skipped_.count(a.id)) todo.push_back(std::move(a));
      if (todo.size() >= 16) break;
    }
    if (todo.empty()) {
      pixel_stats_pending_ = false;
      return false;
    }
    std::vector<pixel_stats_row> rows;
    bool denied = false;
    for (const asset_row& a : todo) {
      if (stopping_ || host_.should_yield()) break;
      auto img = still_of(a.path, kStatsEdge);
      if (img) {
        rows.push_back(stats_row(a, measure_pixels(*img)));
      } else if (img.error() == status::corrupt || img.error() == status::unsupported_format) {
        // It will not decode as it is: measured with nothing, until it changes.
        rows.push_back(stats_row(a, pixel_measure{}));
      } else if (img.error() == status::permission_denied && is_photos_key(a.path)) {
        photos_readable_ = false;  // as the picture pass: the library waits for access
        denied = true;
        break;
      } else {
        // Unplugged, gone, only in iCloud: not now, and not stored, so it is
        // measured when it can be read.
        stats_skipped_.insert(a.id);
      }
    }
    if (!rows.empty() && !db_->commit_pixel_stats(rows)) return false;
    if (denied || host_.should_yield()) return false;
  }
  return false;
}

bool engine::backfill_tags() {
  if (!tags_pending_.load()) return false;
  const bool facts = host_.has_tag_facts();
  if (!facts) {
    // A host older than tag_facts (the pack updated first): leave every row
    // at tags = 0, so the first host that serves them fills them, rather
    // than marking them read with nothing in them.
    tags_pending_ = false;
    return false;
  }
  // #606: a host without route_of reads to level 2 and no further this run,
  // so the first host that has it reads the clips' routes.
  if (!host_.has_route_of() && tags_level_.load() > 2) tags_level_ = 2;
  const auto started = std::chrono::steady_clock::now();
  // #832 review: roots whose files cannot be read now (held, the Photos library
  // without access, a walk that failed: a drive unplugged) wait. Read now, a
  // row already at a lower level would be overwritten with nothing.
  const std::vector<std::int64_t> skip = unreadable_roots();
  // A few seconds at most per control-loop turn: a scan or a model load waits
  // no longer than that behind it.
  while (!stopping_ && std::chrono::steady_clock::now() - started < std::chrono::seconds(2)) {
    const int level = tags_level_.load();
    std::vector<asset_row> todo = db_->assets_needing_tags(128, level, skip);
    if (todo.empty()) {
      tags_pending_ = false;
      return false;
    }
    std::vector<asset_tags> rows;
    rows.reserve(todo.size());
    bool yielded = false;
    bool unlisted = false;  // a Photos asset the library's walk has not listed yet
    for (const asset_row& a : todo) {
      if (stopping_) return true;
      // The viewer is presenting (panning, playing, loading): it goes first.
      // Not by holding this thread, whose turns refresh the status ("waiting
      // for the viewer") and run the scans: what is read is kept, the rest
      // waits for a later turn (a release build sat at INDEXING, 2026-10-19).
      if (host_.should_yield()) {
        yielded = true;
        break;
      }
      asset_tags t;
      t.id = a.id;
      t.mtime = a.mtime;
      t.size = a.size;
      t.level = level;
      if (is_photos_key(a.path)) {
        std::lock_guard lock(photos_tags_m_);
        // Not listed this session yet: wait for the walk, rather than write a
        // row with nothing (#832 review: a re-read for a new level would erase
        // the date and place it has).
        if (!photos_tags_.count(a.path)) {
          unlisted = true;
          continue;
        }
        if (auto p = photos_tags_.find(a.path); p != photos_tags_.end()) {
          t.has_where = p->second.has_location;
          t.lat = p->second.lat;
          t.lon = p->second.lon;
          if (p->second.created != 0) t.taken_at = p->second.created;
          // #832 (level 5): PhotoKit's size, the name as shot and its flags.
          if (level >= 5) {
            t.width = p->second.width;
            t.height = p->second.height;
            t.name = p->second.name;
            t.photos_flags = p->second.flags;
          }
        }
      } else {
        if (auto f = host_.tag_facts(a.path)) {
          if (f->flags & MV_ADDON_TAG_HAS_DATE) t.taken_at = f->taken_unix;
          if (f->flags & MV_ADDON_TAG_HAS_LOCATION) {
            t.has_where = true;
            t.lat = f->lat;
            t.lon = f->lon;
          }
          t.ai = (f->flags & MV_ADDON_TAG_AI_GENERATED) != 0;
          t.camera = f->camera_utf8;
          t.lens = f->lens_utf8;
          t.made_with = f->made_with_utf8;
          t.text = f->fields_utf8;
          if (f->struct_size >= MV_ADDON_TAG_FACTS_V2_SIZE) {
            // #405: rating, label and exposure. Never search text.
            t.rating = f->rating;
            t.label.assign(f->label_utf8, strnlen(f->label_utf8, sizeof(f->label_utf8)));
            t.iso = f->iso;
            t.aperture_x100 = f->aperture_x100;
            t.focal_mm = f->focal_mm;
            t.shutter_den = f->shutter_den;
            t.shutter_us = f->shutter_us;
            // #606 (level 3): a GoPro or DJI clip's route, read once here
            // (every telemetry packet) and kept as kTrackPoints points.
            if (level >= 3 && (f->flags & MV_ADDON_TAG_HAS_ROUTE)) {
              if (auto r = host_.route_of(a.path, static_cast<std::uint32_t>(kTrackPoints))) {
                for (const mv_addon_route_point& p : *r) t.track.push_back({p.lat, p.lon});
              }
            }
            // Level 4: the clip's length from the same header read, so the
            // phone's catalogue has it before the content pass opens the clip.
            if (f->struct_size >= MV_ADDON_TAG_FACTS_V3_SIZE) {
              t.duration_ms = f->duration_ms;
              // #832 (level 5): the size as shown, the sound track and the
              // writing software, from the same read.
              if (f->struct_size >= MV_ADDON_TAG_FACTS_V4_SIZE) {
                t.width = f->width;
                t.height = f->height;
                t.audio = f->audio;
                t.software.assign(f->software_utf8, strnlen(f->software_utf8, sizeof(f->software_utf8)));
              } else if (level > 4) {
                // A host from before them: level 4, and no more asked of it this run.
                t.level = 4;
                tags_level_ = 4;
              }
            } else if (level > 3) {
              // A host from before it: level 3, and no more asked of it this run.
              t.level = 3;
              tags_level_ = 3;
            }
          } else {
            // A host from before #405: read to level 1 and ask nothing more
            // of it this run (the next host that knows them reads them).
            t.level = 1;
            tags_level_ = 1;
          }
        }
        // else unreadable: an empty row stands, so it is not asked again.
      }
      rows.push_back(std::move(t));
    }
    // Try again next turn, after the loop's usual wait: "more" here would
    // skip that wait, and an index that cannot take the write (a full disk)
    // would spin the control thread re-reading the same 128 files.
    if (!rows.empty()) {
      if (!db_->commit_tags(rows)) return false;
      for (const asset_tags& t : rows) adopt_tags(t);
    }
    // The usual wait, not "more": that would spin this thread while the viewer is busy.
    // Unlisted Photos assets wait for the library's walk the same way.
    if (yielded || unlisted) return false;
  }
  return true;
}

void engine::unindex_key_locked(std::int64_t id, const std::string& key) {
  if (auto k = asset_by_key_.find(key); k != asset_by_key_.end() && k->second == id) asset_by_key_.erase(k);
}

void engine::erase_asset_locked(std::int64_t id) {
  auto it = assets_.find(id);
  if (it == assets_.end()) return;
  unindex_key_locked(id, it->second.key);
  if (!it->second.motion_key.empty()) {
    if (auto k = motion_by_key_.find(it->second.motion_key); k != motion_by_key_.end() && k->second == id) {
      motion_by_key_.erase(k);
    }
  }
  assets_.erase(it);
}

void engine::set_motion_locked(std::int64_t id, asset_meta& m, const std::string& motion, bool cloud) {
  m.motion_cloud = cloud;
  if (m.motion == motion) return;
  if (!m.motion_key.empty()) {
    if (auto k = motion_by_key_.find(m.motion_key); k != motion_by_key_.end() && k->second == id) motion_by_key_.erase(k);
  }
  m.motion = motion;
  m.motion_key = motion.empty() ? std::string() : path_key(motion);
  if (!m.motion_key.empty()) motion_by_key_[m.motion_key] = id;
}

std::int64_t engine::asset_or_motion_locked(const std::string& key) const {
  if (const std::int64_t id = asset_of_key_locked(key); id != 0) return id;
  const auto it = motion_by_key_.find(key);
  return it == motion_by_key_.end() ? 0 : it->second;
}

void engine::row_target_locked(std::int64_t asset, std::int64_t pts_ms, std::string& path, std::uint32_t& kind) const {
  const auto it = assets_.find(asset);
  if (it == assets_.end()) return;
  const asset_meta& m = it->second;
  path = m.path;
  kind = kind_bit(m.kind);
  // A Live Photo's moment opens its movie there, as a clip's moment does.
  if (m.kind == asset_kind::photo && pts_ms >= 0 && !m.motion.empty()) {
    path = m.motion;
    kind = MV_AI_KIND_VIDEOS;
  }
}

std::int64_t engine::asset_of_key_locked(const std::string& key) const {
  const auto it = asset_by_key_.find(key);
  return it == asset_by_key_.end() ? 0 : it->second;
}

void engine::stop() noexcept {
  if (stopping_.exchange(true)) return;
  transfer_cancel_ = true;  // an export making thumbnails stops at the next one
  phone_cancel_ = true;
  if (photos_) photos_->observe(nullptr);  // before the threads it wakes go
  // Every wake goes through the lock, so a thread about to wait (an immutable
  // reader's has no timeout) cannot miss it. Each loop checks stopping_ under
  // its own mutex before it waits. Taking
  // that mutex once, after stopping_ is set, means a loop is either still
  // before its check (and sees stopping_) or parked (and gets the notify):
  // a notify sent with no lock can fall between the two, and a loop that
  // waits with no timeout then never wakes, and stop() never returns.
  const auto wake = [](std::mutex& m, std::condition_variable& cv) {
    { std::lock_guard lock(m); }
    cv.notify_all();
  };
  wake(control_m_, control_cv_);
  wake(work_m_, work_cv_);
  wake(search_m_, search_cv_);
  wake(fetch_m_, fetch_cv_);
  if (fetch_thread_.joinable()) fetch_thread_.join();  // a download in flight cancels (stopping_)
  {
    std::lock_guard lock(dl_m_);
    dl_stop_ = true;
  }
  dl_cv_.notify_all();
  if (download_thread_.joinable()) download_thread_.join();  // a model download stops between chunks
  if (control_.joinable()) control_.join();
  // Phone access after the control thread: its tick starts both threads, and
  // a tick between their joins and its own would start one nobody joins.
  // Taken out under the lock their starters hold, which see stopping_ and
  // phone_stopped_ there, and joined without it (start_phone_thread).
  {
    std::thread t;
    {
      std::lock_guard lock(phone_m_);
      phone_stopped_ = true;
      t = std::move(phone_thread_);
    }
    if (t.joinable()) t.join();
  }
  // After the control thread (which sets it): no change is called in after this.
  if (watching_) {
    (void)host_.watch_tree({}, nullptr, nullptr);
    watching_ = false;
  }
  for (std::thread& t : workers_) {
    if (t.joinable()) t.join();
  }
  workers_.clear();
  if (search_thread_.joinable()) search_thread_.join();
  {
    std::thread t;
    {
      std::lock_guard lock(suggest_m_);
      t = std::move(suggest_thread_);
    }
    if (t.joinable()) t.join();  // a pass checks stopping_ between its steps
  }
}

void engine::post(mv_addon_event_kind kind, std::uint64_t id, std::int64_t payload) const {
  host_.post(kind, MV_OK, id, payload);
}

// ---- settings --------------------------------------------------------------------------

void engine::load_settings() {
  std::ifstream in(fs_path(join(data_dir_, "settings.json")), std::ios::binary);
  if (!in) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto doc = json::parse(ss.str(), 4);
  if (!doc || doc->k != json::kind::object) return;
  std::lock_guard lock(settings_m_);
  settings_.compute = static_cast<std::uint32_t>(std::clamp<std::int64_t>(doc->integer("compute").value_or(0), 0, 4));
  settings_.quality = static_cast<std::uint32_t>(std::clamp<std::int64_t>(doc->integer("quality").value_or(0), 0, 2));
  settings_.battery_percent = static_cast<int>(std::clamp<std::int64_t>(doc->integer("pause_on_battery_percent").value_or(30), 0, 100));
  settings_.index_cap = static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("index_cap_bytes").value_or(8'000'000'000)));
  settings_.faces = doc->boolean("faces").value_or(false);
  settings_.video_index = static_cast<std::uint32_t>(std::clamp<std::int64_t>(doc->integer("video_index").value_or(0), 0, 3));
  settings_.precision = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
      doc->integer("precision").value_or(kPrecisionDefault), 0, kPrecisionLevels - 1));
  settings_.icloud_videos = doc->boolean("icloud_videos").value_or(false);
  settings_.cloud_files = doc->boolean("cloud_files").value_or(false);
  settings_.read_text = doc->boolean("read_text").value_or(true);
  settings_.audio_files = doc->boolean("audio_files").value_or(false);
  audio_files_ = settings_.audio_files;
  settings_.document_files = doc->boolean("document_files").value_or(false);
  document_files_ = settings_.document_files;
  settings_.doc_index = static_cast<std::uint32_t>(std::clamp<std::int64_t>(doc->integer("doc_index").value_or(1), 0, 2));
  doc_index_ = settings_.doc_index;
  if (const std::string* tier = doc->str("tier"); tier && tier->size() < 32) settings_.tier = *tier;
  settings_.sensitive = doc->boolean("sensitive").value_or(false);
  settings_.sensitive_level = static_cast<std::uint32_t>(
      std::clamp<std::int64_t>(doc->integer("sensitive_level").value_or(1), 0, kSensitivityLevels - 1));
}

void engine::save_settings() const {
  json::writer w;
  {
    std::lock_guard lock(settings_m_);
    w.begin_object();
    w.key("compute").integer(settings_.compute);
    w.key("quality").integer(settings_.quality);
    w.key("pause_on_battery_percent").integer(settings_.battery_percent);
    w.key("index_cap_bytes").integer(static_cast<std::int64_t>(settings_.index_cap));
    w.key("faces").boolean(settings_.faces);
    w.key("video_index").integer(settings_.video_index);
    w.key("precision").integer(settings_.precision);
    w.key("icloud_videos").boolean(settings_.icloud_videos);
    w.key("cloud_files").boolean(settings_.cloud_files);
    w.key("read_text").boolean(settings_.read_text);
    w.key("audio_files").boolean(settings_.audio_files);
    w.key("document_files").boolean(settings_.document_files);
    w.key("doc_index").integer(settings_.doc_index);
    w.key("tier").string(settings_.tier);
    w.key("sensitive").boolean(settings_.sensitive);
    w.key("sensitive_level").integer(settings_.sensitive_level);
    w.end_object();
  }
  const std::string tmp = join(data_dir_, "settings.json.tmp");
  {
    std::ofstream out(fs_path(tmp), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << w.str();
  }
  std::error_code ec;
  std::filesystem::rename(fs_path(tmp), fs_path(join(data_dir_, "settings.json")), ec);
}

std::string engine::settings_json() const {
  json::writer w;
  settings s;
  {
    std::lock_guard lock(settings_m_);
    s = settings_;
  }
  w.begin_object();
  w.key("compute").integer(s.compute);
  w.key("quality").integer(s.quality);
  w.key("pause_on_battery_percent").integer(s.battery_percent);
  w.key("battery_override").boolean(battery_override_.load());
  w.key("index_cap_bytes").integer(static_cast<std::int64_t>(s.index_cap));
  w.key("faces").boolean(s.faces);
  // What videos are indexed for, in effect: an unset choice reads as Pictures,
  // or Both once the ai-audio piece is installed (default_media).
  w.key("video_index").integer(default_media());
  w.key("video_index_setting").integer(s.video_index);
  w.key("precision").integer(s.precision);
  w.key("icloud_videos").boolean(s.icloud_videos);
  w.key("cloud_files").boolean(s.cloud_files);
  w.key("read_text").boolean(s.read_text);
  w.key("audio_files").boolean(s.audio_files);
  w.key("document_files").boolean(s.document_files);
  w.key("doc_index").integer(s.doc_index);
  // #833: on, the Sensitivity, and whether a loaded tower can score at all
  // (an older pack's towers carry no head: the chromes say so). No counts.
  w.key("sensitive").boolean(s.sensitive);
  w.key("sensitive_level").integer(s.sensitive_level);
  {
    std::lock_guard ml(models_m_);
    w.key("sensitive_available").boolean(!answer_.meta.sensitive_file.empty() || !build_.meta.sensitive_file.empty());
  }
  // #354: PDFium loaded (false until the control thread has looked).
  w.key("pdf_available").boolean(pdf_ready_.load());
  // Whether the OS can read text here (Settings says why the switch does
  // nothing when it cannot): true until the reader has been asked for. Not
  // models_m_: this is the UI thread's call.
  w.key("text_available").boolean(!text_none_.load());
  // A second window's reader (docs/design/18 "One host process"): it searches,
  // and the chrome hides what would change the index or the settings.
  w.key("read_only").boolean(options_.read_only);
#if defined(_WIN32)
  w.key("cloud_provider").string(cloud_ ? "onedrive" : "");
  // The Cloud Files API is delay-loaded (cloud_win.cpp): false where Windows
  // has none (before 10 1709, Server 2016), and the OneDrive option says so.
  // A reader never fetches, so it does not ask.
  w.key("cloud_supported").boolean(options_.read_only || cloud_ != nullptr);
#elif defined(__APPLE__)
  w.key("cloud_provider").string(cloud_ ? "icloud" : "");
#else
  w.key("cloud_provider").string("");
#endif
  {
    // Not models_m_: this is the UI thread's call (pieces_).
    std::lock_guard lock(pieces_m_);
    w.key("faces_ready").boolean(pieces_.faces_ready);
    w.key("audio_ready").boolean(pieces_.sound_ready || pieces_.speech_ready);
    w.key("sound_model").string(pieces_.sound_name);
    w.key("speech_model").string(pieces_.speech_name);
    // #354 D3: the ai-docs piece: document words also match by meaning.
    w.key("docs_ready").boolean(pieces_.docs_ready);
    w.key("docs_model").string(pieces_.docs_name);
  }
  w.key("available").begin_object();
  w.key("cuda").boolean(deps_.backend_available && deps_.backend_available(infer::backend::cuda));
  w.key("openvino").boolean(deps_.backend_available && deps_.backend_available(infer::backend::openvino));
  w.key("coreml").boolean(deps_.backend_available && deps_.backend_available(infer::backend::coreml));
  w.end_object();
  w.key("models").begin_array();
  if (deps_.qualities) {
    for (std::uint32_t q : deps_.qualities()) {
      w.begin_object();
      w.key("quality").integer(q);
      w.key("name").string(deps_.model_name ? deps_.model_name(q) : std::string());
      w.end_object();
    }
  }
  w.end_array();
  w.key("runtime").string(deps_.runtime_version ? deps_.runtime_version() : std::string());
  w.key("restart_needed").boolean(deps_.restart_needed && deps_.restart_needed());
  // #482: the model tiers, the choice and the local check, for the picker.
  w.key("tier").string(s.tier);
  {
    const std::string tiers = deps_.tiers_json ? deps_.tiers_json() : std::string("{}");
    const auto parsed = json::parse(tiers, 16);
    w.key("tiers").raw(parsed && parsed->k == json::kind::object ? tiers : std::string("{}"));
  }
  {
    std::lock_guard lock(machine_m_);
    w.key("machine").raw(machine_json_.empty() ? std::string("{}") : machine_json_);
  }
  w.key("models_held").boolean(models_held());
  w.end_object();
  return w.take();
}

expected engine::set_setting(const std::string& key, const std::string& value_json) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (key == "tier") return set_tier(value_json);
  if (key == "fetch_cancel") {
    dl_stop_ = true;  // the part fetched so far is kept for the next run
    post(MV_ADDON_EVENT_AI_STATUS);
    return {};
  }
  if (key == "fetch_retry") {
    if (!models_held()) kick_download();
    return {};
  }
  if (key == "start") {
    // Settings' Start indexing: open the towers. Before the number parse:
    // the value is unused.
    request_models();
    post(MV_ADDON_EVENT_AI_STATUS);
    return {};
  }
  if (key == "sensitive_mark") {
    // #833 "This isn't sensitive" / "Blur this one" / forget: {"path", "state": 0 | 1 | -1}.
    const auto m = json::parse(value_json, 2);
    const std::string* path = m ? m->str("path") : nullptr;
    const auto state = m ? m->integer("state") : std::nullopt;
    if (!path || !state || *state < -1 || *state > 1) return err(status::invalid_arg);
    MV_TRY_VOID(db_->set_sensitive_mark(*path, static_cast<std::int32_t>(*state)));
    sensitive_refresh_ = true;
    control_cv_.notify_all();
    return {};
  }
  if (key == "sensitive_forget") {
    // "Forget my choices": every mark goes; the model's scores stay.
    MV_TRY_VOID(db_->clear_sensitive_marks());
    sensitive_refresh_ = true;
    control_cv_.notify_all();
    return {};
  }
  const auto v = json::parse(value_json, 2);
  if (!v || v->k != json::kind::number) return err(status::invalid_arg);
  const double x = v->is_integer ? static_cast<double>(v->i) : v->d;
  if (key == "retry_large") {
    // "Try the larger model again" (2026-10-05): forget that the provider
    // failed it here; Auto opens it again (and re-indexes once it passes).
    if (deps_.forget_accelerated_failure) deps_.forget_accelerated_failure(MV_AI_QUALITY_HIGH);
    fallback_asked_ = false;
    if (!models_held()) {
      reload_models_ = true;
      control_cv_.notify_all();
    }
    post(MV_ADDON_EVENT_AI_STATUS);
    return {};
  }
  if (key == "resume_root") {
    // Issue #299: Resume on the launch notice or a root's row (0: all).
    if (x < 0) return err(status::invalid_arg);
    (void)unhold(static_cast<std::int64_t>(x));
    request_models();  // Resume asks for the work, held towers or not
    return {};
  }
  if (key == "battery_override") {
    // "Index anyway": for this spell on battery only, never written to
    // settings.json. The workers pick it up on their next turn (wait_turn).
    battery_override_ = x != 0;
    return {};
  }
  bool reload = false;
  bool pieces = false;
  int audio_turned = 0;  // #355: 1 on, -1 off
  int docs_turned = 0;   // #354: 1 on (or more folders indexed), -1 off
  {
    std::lock_guard lock(settings_m_);
    if (key == "compute") {
      if (x < 0 || x > 4) return err(status::invalid_arg);
      reload = settings_.compute != static_cast<std::uint32_t>(x);
      settings_.compute = static_cast<std::uint32_t>(x);
    } else if (key == "quality") {
      if (x < 0 || x > 2) return err(status::invalid_arg);
      reload = settings_.quality != static_cast<std::uint32_t>(x);
      settings_.quality = static_cast<std::uint32_t>(x);
    } else if (key == "phone_auto") {
      // Publishing after a scan goes quiet; "Publish now" is always there.
      {
        std::lock_guard pl(phone_m_);
        phone_.auto_on = x != 0;
      }
      (void)save_phone_state();
    } else if (key == "pause_on_battery_percent") {
      settings_.battery_percent = static_cast<int>(std::clamp(x, 0.0, 100.0));
    } else if (key == "index_cap_bytes") {
      settings_.index_cap = static_cast<std::uint64_t>(std::max(0.0, x));
      index_full_ = false;  // re-checked by the control thread
    } else if (key == "min_score") {
      // Calibrated per model (model.json); accepted and ignored.
    } else if (key == "reload") {
      pieces = true;  // a piece came or went: the towers stay as they are
      kick_.store(true);  // ...and its models of the tier in force are fetched
    } else if (key == "video_index") {
      if (x < 0 || x > 3) return err(status::invalid_arg);
      settings_.video_index = static_cast<std::uint32_t>(x);
    } else if (key == "icloud_videos") {
      settings_.icloud_videos = x != 0;
    } else if (key == "cloud_files") {
      settings_.cloud_files = x != 0;
    } else if (key == "read_text") {
      settings_.read_text = x != 0;  // #403: the next claim takes (or leaves) the text track
      text_counts_due_ = true;
    } else if (key == "audio_files") {
      const bool on = x != 0;
      if (on != settings_.audio_files) audio_turned = on ? 1 : -1;
      settings_.audio_files = on;
      audio_files_ = on;  // the search drops audio results from here on
    } else if (key == "document_files") {
      const bool on = x != 0;
      if (on != settings_.document_files) docs_turned = on ? 1 : -1;
      settings_.document_files = on;
      document_files_ = on;  // the search drops document results from here on
    } else if (key == "doc_index") {
      if (x < 0 || x > 2) return err(status::invalid_arg);
      const auto level = static_cast<std::uint32_t>(x);
      // A walk of every root either way: Off drops what folders that follow
      // the setting hold (their documents are no longer seen), on lists them.
      if (level != settings_.doc_index) docs_turned = 1;
      // D2: below Words and pages, the page pictures of the documents that
      // follow the setting go (drop_pages).
      if (level < 2 && settings_.doc_index == 2) drop_pages_ = true;
      settings_.doc_index = level;
      doc_index_ = level;
    } else if (key == "sensitive") {
      // #833: on scores what the index holds (from its vectors, no decode);
      // off empties the set at once and scores nothing more. Scores already
      // made stay, so turning it on again is immediate.
      settings_.sensitive = x != 0;
      sensitive_refresh_ = true;
      control_cv_.notify_all();
    } else if (key == "sensitive_level") {
      settings_.sensitive_level = static_cast<std::uint32_t>(
          std::clamp(std::round(x), 0.0, static_cast<double>(kSensitivityLevels - 1)));
      sensitive_refresh_ = true;
      control_cv_.notify_all();
    } else if (key == "precision") {
      // Read by each search as it starts: no reload, no re-index (docs/design/17
      // "Precision scale"). Out of range clamps to the nearest end.
      settings_.precision = static_cast<std::uint32_t>(std::clamp(std::round(x), 0.0, static_cast<double>(kPrecisionLevels - 1)));
    } else {
      return err(status::invalid_arg);
    }
  }
  if (!pieces) save_settings();
  const bool held = models_held();
  if (kick_.exchange(false) && !held) kick_download();
  if ((reload || pieces) && !held) {
    (reload ? reload_models_ : reload_pieces_) = true;
    control_cv_.notify_all();
  }
  if (audio_turned != 0) {
    // On: every enabled root is walked again and its audio files queued (the
    // rest are unchanged by (mtime, size)). Off: the control thread deletes
    // the audio rows; the search already leaves them out.
    std::lock_guard lock(control_m_);
    if (audio_turned > 0) {
      rescan_all_ = true;
    } else {
      drop_audio_ = true;
    }
    control_cv_.notify_all();
  }
  if (drop_pages_.load()) control_cv_.notify_all();
  if (docs_turned != 0) {
    // #354, as audio_files: on (or a level change), every enabled root is
    // walked again; off, the control thread deletes the documents and their
    // text, which the search already leaves out.
    std::lock_guard lock(control_m_);
    if (docs_turned > 0) {
      rescan_all_ = true;
    } else {
      drop_documents_ = true;
    }
    control_cv_.notify_all();
  }
  if (key == "icloud_videos" || key == "cloud_files") {
    fetch_wake_ = true;
    fetch_cv_.notify_all();
  }
  if (key == "video_index" || key == "read_text" || key == "doc_index") {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
    work_cv_.notify_all();
  }
  post(MV_ADDON_EVENT_AI_STATUS);
  return {};
}

void engine::pause(bool paused) {
  if (options_.read_only) return;
  paused_ = paused;
  work_cv_.notify_all();
  control_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_STATUS);
}

// ---- held roots (issue #299) ---------------------------------------------------------------

std::vector<std::int64_t> engine::held_list() const {
  std::lock_guard lock(held_m_);
  return {held_roots_.begin(), held_roots_.end()};
}

bool engine::held(std::int64_t root) const {
  std::lock_guard lock(held_m_);
  return held_roots_.count(root) != 0;
}

bool engine::unhold(std::int64_t root) {
  std::vector<std::int64_t> freed;
  {
    std::lock_guard lock(held_m_);
    if (root == 0) {
      freed.assign(held_roots_.begin(), held_roots_.end());
      held_roots_.clear();
    } else if (held_roots_.erase(root) != 0) {
      freed.push_back(root);
    }
  }
  if (freed.empty()) return false;
  pixel_stats_pending_ = true;  // #832: its photos may be measured now
  {
    // Its startup walk was skipped: files added meanwhile are found first.
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(freed.begin(), freed.end());
  }
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  control_cv_.notify_all();
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_ROOTS);
  post(MV_ADDON_EVENT_AI_STATUS);
  return true;
}

void engine::write_resume(const std::string& spec, const std::vector<root_row>& roots) {
  if (!options_.hold_unfinished || options_.read_only || spec.empty()) return;
  json::writer w;
  w.begin_object();
  w.key("version").integer(1);
  w.key("roots");
  w.begin_array();
  for (const root_row& r : roots) {
    if (!r.enabled) continue;
    // A held root stays listed until Resume: its passes cannot all be counted
    // before the models load, and the next launch must still ask.
    if (!held(r.id) && !work_left_in_root(r.id, spec)) continue;
    const std::uint64_t total = db_->assets_in_root(r.id);
    w.begin_object();
    w.key("id").integer(r.id);
    w.key("path").string(r.path);
    w.key("kind").string(is_photos_key(r.path) ? "photos" : "folder");
    w.key("done").integer(static_cast<std::int64_t>(db_->done_in_root(r.id, spec)));
    w.key("total").integer(static_cast<std::int64_t>(total));
    w.key("held").boolean(held(r.id));
    w.end_object();
  }
  w.end_array();
  w.end_object();
  std::string text = w.take();
  if (text == resume_written_) return;
  const std::string tmp = join(data_dir_, "resume.json.tmp");
  {
    std::ofstream out(fs_path(tmp), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << text;
    if (!out) return;
  }
  std::error_code ec;
  std::filesystem::rename(fs_path(tmp), fs_path(join(data_dir_, "resume.json")), ec);
  if (!ec) resume_written_ = std::move(text);
}

bool engine::work_left_in_root(std::int64_t root, const std::string& spec) {
  const std::uint32_t media = default_media();
  const auto left = [&](const std::string& pass, const track_filter& f, const std::string& after = {}) {
    return !pass.empty() && db_->pending_in_root(root, pass, kMaxTries, f, after) > 0;
  };
  // claim's passes, in its order; most roots with work left stop at the first.
  if (left(spec, track_filter{true, MV_AI_MEDIA_PICTURES, media, 0, {}})) return true;
  const bool docs = document_files_.load();
  if (docs && left(kDocTextSpec, docs_filter(media, 0, {}))) return true;
  if (docs && left(doc_page_spec(spec), pages_filter(media, 0, {}), kDocTextSpec)) return true;
  std::string sound_spec, speech_spec, meaning_spec;
  {
    std::lock_guard lock(models_m_);
    if (sound_.model) sound_spec = sound_.spec_key;
    if (speech_.model) speech_spec = speech_.spec_key;
    if (docs && docs_.model) meaning_spec = docs_.spec_key;
  }
  if (left(meaning_spec, docs_filter(media, 0, {}), meaning_after())) return true;
  if (host_.has_cues() && left(kCueSpec, track_filter{false, MV_AI_MEDIA_BOTH, media, 0, {}})) return true;
  if (left(text_spec(), track_filter{true, 0, media, 0, {}})) return true;
  if (left(text_moments_spec(), track_filter{false, MV_AI_MEDIA_PICTURES, media, 0, {}}, spec)) return true;
  if (left(sound_spec, track_filter{false, MV_AI_MEDIA_SOUND, media, 0, {}})) return true;
  if (left(speech_spec, track_filter{false, MV_AI_MEDIA_SOUND, media, 0, {}})) return true;
  if (left(scan_spec(), docs_filter(media, 0, {}), kDocTextSpec)) return true;
  // The People pass (claim's rule): a still or a clip of the root not yet scanned.
  std::lock_guard ml(models_m_);
  if (faces_ == nullptr) return false;
  std::lock_guard al(assets_m_);
  for (const auto& [id, m] : assets_) {
    if (m.root != root || m.cloud || faces_scanned_.count(id)) continue;
    if (m.kind == asset_kind::audio || m.kind == asset_kind::document) continue;
    return true;
  }
  return false;
}

std::vector<std::int64_t> engine::read_resume() const {
  std::vector<std::int64_t> out;
  std::ifstream in(fs_path(join(data_dir_, "resume.json")), std::ios::binary);
  if (!in) return out;
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto doc = json::parse(ss.str(), 4);
  if (!doc || doc->integer("version").value_or(0) != 1) return out;
  const json::value* roots = doc->find("roots");
  if (!roots || roots->k != json::kind::array) return out;
  for (const json::value& r : roots->a) {
    if (const auto id = r.integer("id"); id && *id > 0) out.push_back(*id);
  }
  return out;
}

// ---- status ------------------------------------------------------------------------------

void engine::status(mv_ai_status& out) const {
  std::lock_guard lock(status_m_);
  out = status_;
  out.struct_size = sizeof(mv_ai_status);
}

void engine::refresh_counts() {
  std::string build_spec, active_spec;
  loaded_clip build;
  {
    std::lock_guard lock(models_m_);
    build = build_;
    build_spec = build_.meta.spec_key;
    active_spec = answer_.meta.spec_key;
  }
  const std::uint32_t media = default_media();
  const std::int64_t skip = skip_root();
  const std::vector<std::int64_t> held_now = held_list();
  const counts c = build_spec.empty() ? counts{}
                                      : db_->count(build_spec, track_filter{true, MV_AI_MEDIA_PICTURES, media, skip, held_now});
  std::string sound_spec, speech_spec;
  {
    std::lock_guard lock(models_m_);
    sound_spec = sound_.spec_key;
    speech_spec = speech_.spec_key;
  }
  const track_filter audio{false, MV_AI_MEDIA_SOUND, media, skip, held_now};
  const counts cs = sound_spec.empty() ? counts{} : db_->count(sound_spec, audio);
  const counts cp = speech_spec.empty() ? counts{} : db_->count(speech_spec, audio);
  // The text passes: a clip's own text, then the text in photos and on the
  // moments of clips whose pictures are done (claim's filters). Counted again
  // only when they can have moved (text_counts_).
  const std::string ocr_spec = text_spec();
  const std::string cue_spec = host_.has_cues() ? std::string(kCueSpec) : std::string();
  const std::string scans_spec = scan_spec();
  const std::string text_key = cue_spec + "|" + ocr_spec + "|" + scans_spec + "|" + build_spec + "|" +
                               std::to_string(document_files_.load()) + std::to_string(doc_index_.load()) + "|" +
                               std::to_string(c.assets) + "|" +
                               std::to_string(c.done + c.failed + c.unavailable) + "|" + std::to_string(skip) + "|" +
                               std::to_string(held_now.size());
  text_counts tc;
  bool recount = text_counts_due_.exchange(false);
  {
    std::lock_guard lock(status_m_);
    tc = text_counts_;
  }
  const auto open = [](const counts& k) {
    return k.assets > k.done + k.failed + k.unavailable + k.locked + k.cloud_only;
  };
  recount = recount || tc.key != text_key || open(tc.cues) || open(tc.photos) || open(tc.moments) || open(tc.docs) || open(tc.pages) || open(tc.meaning) ||
            open(tc.scans) ||
            now_s() - tc.at >= 30.0;
  if (recount) {
    tc.cues = cue_spec.empty() ? counts{}
                               : db_->count(cue_spec, track_filter{false, MV_AI_MEDIA_BOTH, media, skip, held_now});
    tc.photos = ocr_spec.empty() ? counts{} : db_->count(ocr_spec, track_filter{true, 0, media, skip, held_now});
    tc.moments = ocr_spec.empty() || build_spec.empty()
                     ? counts{}
                     : db_->count(ocr_spec + kMomentsSuffix,
                                  track_filter{false, MV_AI_MEDIA_PICTURES, media, skip, held_now}, build_spec);
    tc.docs = document_files_.load() ? db_->count(kDocTextSpec, docs_filter(media, skip, held_now)) : counts{};
    tc.pages = document_files_.load() && !build_spec.empty()
                   ? db_->count(doc_page_spec(build_spec), pages_filter(media, skip, held_now), kDocTextSpec)
                   : counts{};
    {
      std::string meaning_spec;
      {
        std::lock_guard lock(models_m_);
        if (docs_.model) meaning_spec = docs_.spec_key;
      }
      tc.meaning = document_files_.load() && !meaning_spec.empty()
                       ? db_->count(meaning_spec, docs_filter(media, skip, held_now), meaning_after())
                       : counts{};
    }
    // #354 D4: documents whose words are read, and those whose scanned pages
    // are (a document with none is done when its words are).
    tc.scans = scans_spec.empty() ? counts{} : db_->count(scans_spec, docs_filter(media, skip, held_now), kDocTextSpec);
    tc.key = text_key;
    tc.at = now_s();
  }
  const counts& cc = tc.cues;
  const counts& ct = tc.photos;
  const counts& cm = tc.moments;
  const counts& cd = tc.docs;
  const counts& cg = tc.pages;
  const counts& cn = tc.meaning;
  const counts& co = tc.scans;
  std::map<std::int64_t, std::pair<std::uint64_t, std::uint64_t>> per_root;
  const std::vector<root_row> roots = db_->roots();
  const std::string root_spec = counting_spec();
  for (const root_row& r : roots) {
    per_root[r.id] = {db_->assets_in_root(r.id), root_spec.empty() ? 0 : db_->done_in_root(r.id, root_spec)};
  }
  const std::uint64_t cloud_left = db_->cloud_count();
  std::uint64_t bytes = db_->bytes();
  std::uint64_t face_total = 0;
  std::uint32_t people = 0;
  bool faces_ready = false;
  bool rerun = false;
  std::uint64_t people_total = 0, people_done = 0;
  std::string people_model;
  {
    std::lock_guard lock(models_m_);
    faces_ready = faces_model_ != nullptr;
    if (faces_model_) people_model = faces_model_->name();
    if (faces_) {
      face_total = faces_->face_count();
      rerun = faces_->rerun_pending();
      std::lock_guard al(assets_m_);
      people_total = assets_.size();
      people = faces_->person_count(people_min_faces(people_total));
      if (rerun) {
        // Exact while a re-run shows progress; one pass over the assets.
        for (const auto& [id, m] : assets_) people_done += faces_scanned_.count(id);
      } else {
        people_done = std::min<std::uint64_t>(faces_scanned_.size(), people_total);
      }
    }
  }
  {
    std::error_code ec;
    const auto fsz = std::filesystem::file_size(fs_path(join(data_dir_, "faces.db")), ec);
    if (!ec) bytes += fsz;
  }
  settings s;
  {
    std::lock_guard lock(settings_m_);
    s = settings_;
  }
  if (s.index_cap != 0 && bytes > s.index_cap && !index_full_) index_full_ = true;

  std::unique_lock lock(status_m_);
  counts_ = c;
  if (recount) text_counts_ = tc;
  // A folder's count moved (a file indexed, added or gone): Settings' folder
  // rows read roots_json on AI_ROOTS, so they follow the work, not only a
  // root being added (owner report, 2026-10-05: "0 of 26" after it finished).
  // At most once a pass of the control loop (~1 s) while indexing.
  const bool roots_moved = per_root != root_counts_;
  root_counts_ = std::move(per_root);
  roots_cache_ = roots;
  status_.assets_total = c.assets;
  status_.assets_done = c.done;
  status_.assets_failed = c.failed;
  status_.assets_unavailable = c.unavailable;
  status_.cloud_files_left = cloud_left;
  status_.sound_total = cs.assets;
  status_.sound_done = cs.done + cs.failed + cs.unavailable;
  status_.speech_total = cp.assets;
  status_.speech_done = cp.done + cp.failed + cp.unavailable;
  status_.cues_total = cc.assets;
  status_.cues_done = cc.done + cc.failed + cc.unavailable;
  status_.text_total = ct.assets + cm.assets;
  status_.text_done = ct.done + ct.failed + ct.unavailable + cm.done + cm.failed + cm.unavailable;
  status_.docs_total = cd.assets;
  status_.docs_done = cd.done + cd.failed + cd.unavailable + cd.locked;
  status_.docs_locked = cd.locked;
  status_.docs_failed = cd.failed + cd.unavailable;
  status_.pages_total = cg.assets;
  status_.pages_done = cg.done + cg.failed + cg.unavailable + cg.locked;
  status_.meaning_total = cn.assets;
  status_.meaning_done = cn.done + cn.failed + cn.unavailable + cn.locked;
  status_.scans_total = co.assets;
  status_.scans_done = co.done + co.failed + co.unavailable + co.locked;
  status_.frames_indexed = store_.live_rows();
  status_.index_bytes = bytes;
  status_.faces_total = face_total;
  status_.people = people;
  status_.people_scan_total = people_total;
  status_.people_scan_done = people_done;
  copy_str(status_.people_model_utf8, sizeof(status_.people_model_utf8), people_model);
  // Read live: on the Mac, Core ML takes over from CPU once it has compiled.
  status_.backend = static_cast<std::uint32_t>(build.model ? build.model->on() : build.on);
  const bool own_fault = build.fault != infer::provider_fault::none || !build.model;
  const infer::provider_fault fault = own_fault ? build.fault : build.model->fault();
  status_.provider_fault = static_cast<std::uint32_t>(fault);
  copy_str(status_.provider_detail_utf8, sizeof(status_.provider_detail_utf8),
           fault != infer::provider_fault::none ? (own_fault ? build.fault_detail : build.model->fault_detail())
           : small_fallback_ ? fallback_detail_ : std::string());
  status_.quality = build.meta.quality;
  copy_str(status_.model_utf8, sizeof(status_.model_utf8), build.meta.name);
  copy_str(status_.active_root_utf8, sizeof(status_.active_root_utf8), active_root_);
  status_.migrate_total = build_spec != active_spec ? c.assets : 0;
  status_.migrate_done = build_spec != active_spec ? c.done + c.failed + c.unavailable + c.cloud_only : 0;
  std::uint32_t flags = 0;
  if (index_full_) flags |= MV_AI_STATUS_INDEX_FULL;
  if (s.faces) flags |= MV_AI_STATUS_FACES_ON;
  if (face_total > 0 || faces_ready) flags |= MV_AI_STATUS_FACES_READY;
  if (models_failed_) flags |= MV_AI_STATUS_NO_MODELS;
  const bool upgrading_now = upgrading(build);
  if (first_compile_ && (loading_ || !models_ready_ || upgrading_now) && !models_failed_) {
    flags |= MV_AI_STATUS_FIRST_COMPILE;
  }
  if (!sound_spec.empty() || !speech_spec.empty()) flags |= MV_AI_STATUS_AUDIO_READY;
  if (rerun) flags |= MV_AI_STATUS_PEOPLE_RERUN;
  if (small_fallback_) flags |= MV_AI_STATUS_SMALL_FALLBACK;
  if (settling_) flags |= MV_AI_STATUS_PEOPLE_SETTLING;
  {
    std::lock_guard pl(pieces_m_);
    if (pieces_.docs_ready) flags |= MV_AI_STATUS_DOCS_READY;
  }
  {
    std::lock_guard sl(settings_m_);
    if (settings_.tier.empty()) flags |= MV_AI_STATUS_TIER_UNCHOSEN;
    copy_str(status_.tier_utf8, sizeof(status_.tier_utf8), settings_.tier);
  }
  {
    std::lock_guard dl(dl_m_);
    status_.fetch_state = static_cast<std::uint32_t>(dl_progress_.state);
    status_.fetch_files_done = dl_progress_.files_done;
    status_.fetch_files_total = dl_progress_.files_total;
    status_.fetch_retry_seconds = static_cast<std::uint32_t>(dl_progress_.retry_in_s);
    status_.fetch_done_bytes = dl_progress_.done_bytes;
    status_.fetch_total_bytes = dl_progress_.total_bytes;
    if (dl_running_ || dl_progress_.state == fetch_state::waiting) flags |= MV_AI_STATUS_FETCHING;
  }
  if (models_held()) flags |= MV_AI_STATUS_MODELS_HELD;
  status_.flags = flags;

  // Rates over the last minute of active work; the ETA is a range from them
  // (docs/design/17: "based on completed work, not a hard-coded claim").
  const double t = now_s();
  while (!ticks_.empty() && t - ticks_.front().t > 60.0) ticks_.pop_front();
  ticks_.push_back(tick{t, units_done_, frames_done_});
  if (ticks_.size() >= 2 && ticks_.back().t - ticks_.front().t > 5.0) {
    const double dt = ticks_.back().t - ticks_.front().t;
    const double du = ticks_.back().units - ticks_.front().units;
    const double df = static_cast<double>(ticks_.back().frames - ticks_.front().frames);
    status_.frames_per_second = df / dt;
    const double assets_rate = du / dt;
    status_.assets_per_second = assets_rate;
    const double remaining = static_cast<double>(c.pending_photos) + static_cast<double>(c.pending_video_ms) / 1000.0;
    if (du > 0 && remaining > 0) {
      const double eta = remaining / assets_rate;
      status_.eta_low_seconds = eta * 0.8;
      status_.eta_high_seconds = eta * 1.35;
    } else if (remaining <= 0) {
      status_.eta_low_seconds = 0;
      status_.eta_high_seconds = 0;
    } else {
      status_.eta_low_seconds = -1;
      status_.eta_high_seconds = -1;
    }
  }
  // Online-only cloud files are not work in hand: they wait for the opt-in
  // fetch, whose own state says when one is on its way.
  const bool pending = c.assets > c.done + c.failed + c.unavailable + c.cloud_only ||
                       cs.assets > cs.done + cs.failed + cs.unavailable + cs.cloud_only ||
                       cp.assets > cp.done + cp.failed + cp.unavailable + cp.cloud_only ||
                       cc.assets > cc.done + cc.failed + cc.unavailable + cc.cloud_only ||
                       ct.assets > ct.done + ct.failed + ct.unavailable + ct.cloud_only ||
                       cm.assets > cm.done + cm.failed + cm.unavailable + cm.cloud_only ||
                       cd.assets > cd.done + cd.failed + cd.unavailable + cd.locked + cd.cloud_only ||
                       cg.assets > cg.done + cg.failed + cg.unavailable + cg.locked + cg.cloud_only ||
                       cn.assets > cn.done + cn.failed + cn.unavailable + cn.locked + cn.cloud_only ||
                       co.assets > co.done + co.failed + co.unavailable + co.locked + co.cloud_only;
  std::uint32_t state = MV_AI_STATE_INDEXING;
  if (models_held()) {
    state = MV_AI_STATE_IDLE;
  } else if (models_failed_) {
    state = MV_AI_STATE_ERROR;
  } else if (!models_ready_ || loading_ || upgrading_now) {
    state = MV_AI_STATE_LOADING;
  } else if (paused_ || index_full_) {
    state = MV_AI_STATE_PAUSED;
  } else if (!pending) {
    state = MV_AI_STATE_IDLE;
  } else if (yield_now_ != MV_AI_YIELD_NONE) {
    state = MV_AI_STATE_YIELDING;
  }
  status_.icloud_fetch = fetch_state_.load();
  status_.icloud_fetch_progress = fetch_progress_.load();
  status_.icloud_videos_left = icloud_left_.load();
  status_.icloud_videos_fetched = fetched_count_.load();
  status_.cloud_fetch = cloud_state_.load();
  status_.cloud_fetch_progress = cloud_progress_.load();
  status_.cloud_files_fetched = cloud_fetched_count_.load();
  if (state == MV_AI_STATE_IDLE && (status_.icloud_fetch == MV_AI_ICLOUD_DOWNLOADING ||
                                    status_.icloud_fetch == MV_AI_ICLOUD_WAIT_INDEXER ||
                                    status_.cloud_fetch == MV_AI_ICLOUD_DOWNLOADING ||
                                    status_.cloud_fetch == MV_AI_ICLOUD_WAIT_INDEXER)) {
    state = MV_AI_STATE_INDEXING;  // nothing local left, but a file is on its way
  }
  status_.state = state;
  status_.yield_reason = state == MV_AI_STATE_YIELDING || state == MV_AI_STATE_LOADING
                             ? static_cast<std::uint32_t>(yield_now_.load())
                             : 0;
  lock.unlock();
  if (roots_moved) post(MV_ADDON_EVENT_AI_ROOTS);
}

std::string engine::counting_spec() {
  {
    std::lock_guard lock(models_m_);
    if (!build_.meta.spec_key.empty()) return build_.meta.spec_key;
    if (!answer_.meta.spec_key.empty()) return answer_.meta.spec_key;
  }
  return db_->meta("active_spec");
}

// ---- models ---------------------------------------------------------------------------------

std::uint32_t engine::effective_quality(infer::backend on) const {
  std::uint32_t q;
  {
    std::lock_guard lock(settings_m_);
    q = settings_.quality;
  }
  const std::vector<std::uint32_t> have = deps_.qualities ? deps_.qualities() : std::vector<std::uint32_t>{};
  const auto has = [&](std::uint32_t x) { return std::find(have.begin(), have.end(), x) != have.end(); };
  if (q == MV_AI_QUALITY_AUTO) {
    // docs/design/17 PR 20 spike: the large tower where a GPU / Neural Engine runs
    // it, the small one on CPU only (it is ~12x faster there), and the small
    // one where that provider failed the large one on this machine.
    q = on != infer::backend::cpu && !large_failed_here() ? MV_AI_QUALITY_HIGH : MV_AI_QUALITY_FAST;
  }
  if (!has(q)) q = has(MV_AI_QUALITY_FAST) ? MV_AI_QUALITY_FAST : MV_AI_QUALITY_HIGH;
  return q;
}

// The tower is headed for an accelerated provider and still answers on its
// CPU stand-in while that compiles (pack.cpp upgrading_clip; Core ML, minutes
// for L/14 on a MacBook Air). Searches answer meanwhile; the indexer waits:
// embedding the library with L/14 on CPU is a twelfth of the small tower's
// speed and fought the compile for the cores (694 s for a load from the
// cache, 2026-10-05).
bool engine::upgrading(const loaded_clip& c) {
  return c.model && c.on != infer::backend::cpu && c.model->on() == infer::backend::cpu && c.model->settling();
}

bool engine::upgrading() const {
  std::lock_guard lock(models_m_);
  return upgrading(build_);
}

bool engine::large_failed_here() const {
  return deps_.accelerated_failure && deps_.accelerated_failure(MV_AI_QUALITY_HIGH).has_value();
}

bool engine::wait_viewer_quiet() {
  // A GPU context, CUDA or Core ML compilation and a gigabyte of weights
  // cost the present loop frames (the PR 1 soak dropped two while a pack
  // loaded): load between the viewer's busy spells, as indexing works.
  bool waited = false;
  while (!stopping_ && host_.should_yield()) {
    if (!waited) {
      // Say why it is still loading (LOADING with yield_reason VIEWER).
      yield_now_ = MV_AI_YIELD_VIEWER;
      refresh_counts();
      post(MV_ADDON_EVENT_AI_STATUS);
      waited = true;
    }
    std::unique_lock lock(control_m_);
    control_cv_.wait_for(lock, std::chrono::milliseconds(250), [this] { return stopping_.load(); });
  }
  yield_now_ = MV_AI_YIELD_NONE;
  if (waited && !stopping_) {
    refresh_counts();
    post(MV_ADDON_EVENT_AI_STATUS);
  }
  return !stopping_;
}

void engine::request_models() {
  if (!options_.defer_models || models_requested_.load()) return;
  {
    // Under the lock: control_loop tests the flag under it before it sleeps,
    // so a request between that test and the sleep is not lost.
    std::lock_guard lock(control_m_);
    if (models_requested_.exchange(true)) return;
  }
  control_cv_.notify_all();
}

bool engine::models_held() const noexcept {
  return options_.defer_models && !models_requested_.load() && !models_ready_.load();
}

void engine::wait_for_models() {
  if (!options_.defer_models) return;
  request_models();
  std::unique_lock lock(control_m_);
  // Timed: stop() sets stopping_ without this lock, and it joins this thread.
  while (!stopping_ && !models_ready_ && !models_failed_ && !catalogue_ready_) {
    control_cv_.wait_for(lock, std::chrono::milliseconds(200));
  }
}

void engine::load_models() {
  // A reload keeps the towers in answering searches until the new ones are
  // open (the swap below); only a first load (or one after a failure) has
  // nothing to answer with. The indexer waits either way (loading_).
  loading_ = true;
  // A search that asked for the towers waits on this (wait_for_models). Under
  // the lock, or the wake can land between its test and its sleep.
  struct wake_search {
    engine* e;
    ~wake_search() {
      { std::lock_guard lock(e->control_m_); }
      e->control_cv_.notify_all();
    }
  } wake{this};
  struct done_loading {
    std::atomic<bool>* flag;
    ~done_loading() { *flag = false; }
  } const done{&loading_};
  const bool reloading = models_ready_.load();
  if (!reloading) models_ready_ = false;
  if (!wait_viewer_quiet()) return;
  if (deps_.prepare) deps_.prepare();
  quiet_sounds_ = deps_.sounds_off_by_default && deps_.sounds_off_by_default();
  if (!deps_.open_clip) {
    models_ready_ = false;
    models_failed_ = true;
    return;
  }
  settings s;
  {
    std::lock_guard lock(settings_m_);
    s = settings_;
  }
  if (reloading) {
    // Already running what these settings ask for: nothing opens. Quality
    // High where Auto already chose High (Core ML) is the same tower, and
    // reopening it was a second multi-minute Core ML compile of L/14 beside
    // the first, with gigabytes written (2026-09-28).
    std::uint32_t quality = 0;
    std::uint32_t compute = 0;
    infer::backend on = infer::backend::cpu;
    bool have_model = false;
    {
      std::lock_guard lock(models_m_);
      have_model = build_.model != nullptr;
      quality = build_.meta.quality;
      compute = build_compute_;
      on = build_.on;
    }
    // A change of tier keeps the quality and changes the tower behind it.
    const std::string spec_now = deps_.clip_spec_key ? deps_.clip_spec_key(quality) : std::string();
    bool same_tower = true;
    {
      std::lock_guard lock(models_m_);
      same_tower = spec_now.empty() || spec_now == build_.meta.spec_key;
    }
    if (have_model && compute == s.compute && effective_quality(on) == quality && same_tower) {
      post(MV_ADDON_EVENT_AI_STATUS);
      return;
    }
  }
  if (reloading) {
    // Say so while the new tower opens (the one in service still answers).
    refresh_counts();
    post(MV_ADDON_EVENT_AI_STATUS);
  }
  // Open the preferred tower on the chosen compute; with Auto quality, the
  // backend that tower lands on decides between the two.
  const std::vector<std::uint32_t> have = deps_.qualities ? deps_.qualities() : std::vector<std::uint32_t>{};
  std::uint32_t first = s.quality;
  bool fallback = false;
  if (first == MV_AI_QUALITY_AUTO) {
    fallback = s.compute != MV_AI_COMPUTE_CPU_ONLY && large_failed_here();
    first = s.compute == MV_AI_COMPUTE_CPU_ONLY || fallback ? MV_AI_QUALITY_FAST : MV_AI_QUALITY_HIGH;
  }
  small_fallback_ = fallback;
  {
    std::lock_guard lock(status_m_);
    fallback_detail_ = fallback && deps_.accelerated_failure
                           ? deps_.accelerated_failure(MV_AI_QUALITY_HIGH).value_or(std::string())
                           : std::string();
  }
  if (std::find(have.begin(), have.end(), first) == have.end() && !have.empty()) first = have.front();
  // "The first time on this Mac takes a few minutes" only when it is: Core
  // ML's cache holds no compiled copy of this tower (the status flag).
  first_compile_ = deps_.first_compile && deps_.first_compile(first, s.compute);
  if (first_compile_) {
    refresh_counts();
    post(MV_ADDON_EVENT_AI_STATUS);
  }
  auto opened = deps_.open_clip(first, s.compute);
  if (opened) {
    const std::uint32_t want = effective_quality(opened->on);
    if (want != opened->meta.quality) {
      auto other = deps_.open_clip(want, s.compute);
      if (other) {
        retire(std::move(opened->model));
        opened = std::move(other);
      }
    }
  }
  if (!opened && opened.error() == status::not_found) {
    // The tier's towers are still downloading (#482 T3): not a pack without
    // models. The downloader reloads once the pictures are verified. A tower
    // in service (a change of tier) goes on answering meanwhile.
    models_waiting_ = true;
    models_failed_ = false;
    if (!reloading) models_ready_ = false;
    post(MV_ADDON_EVENT_AI_STATUS);
    return;
  }
  if (!opened) {
    models_ready_ = false;
    models_failed_ = true;
    post(MV_ADDON_EVENT_AI_COMPUTE, 0, -1);
    return;
  }
  models_waiting_ = false;
  // The generic prompts, embedded once per tower (the result margin, PR 20).
  const auto embed_generic = [](loaded_clip& c) {
    c.generic.clear();
    for (const std::string& p : c.meta.generic_prompts) {
      if (auto v = c.model->embed_text(p)) c.generic.push_back(std::move(*v));
    }
  };
  embed_generic(*opened);
  loaded_clip build = std::move(*opened);

  // The tower that answers queries is the one whose vectors are in the index
  // (the active spec); a different build spec is a migration in progress.
  std::string active = db_->meta("active_spec");
  const bool fresh = active.empty() || db_->count(active).frames == 0;
  loaded_clip answer = build;
  if (!fresh && active != build.meta.spec_key) {
    bool found = false;
    {
      // Migrating already and the answering tower is still in: keep it
      // rather than open it a second time.
      std::lock_guard lock(models_m_);
      if (answer_.model && answer_.meta.spec_key == active) {
        answer = answer_;
        found = true;
      }
    }
    for (std::uint32_t q : have) {
      if (found) break;
      if (q == build.meta.quality) continue;
      auto other = deps_.open_clip(q, MV_AI_COMPUTE_CPU_ONLY);
      if (other && other->meta.spec_key == active) {
        embed_generic(*other);
        answer = std::move(*other);
        found = true;
      } else if (other) {
        retire(std::move(other->model));
      }
    }
    if (!found && deps_.open_clip_spec) {
      // A change of tier (#482): the old tier's tower still opens (CPU) and
      // answers until the new one covers the folders.
      if (auto other = deps_.open_clip_spec(active)) {
        embed_generic(*other);
        answer = std::move(*other);
        found = true;
      }
    }
    if (!found) {
      // The pack no longer carries the model those vectors came from: they
      // cannot answer a query, so they go (never mixed; PR 23).
      (void)db_->drop_spec(active);
      active = build.meta.spec_key;
    }
  } else {
    active = build.meta.spec_key;
  }
  (void)db_->set_meta("active_spec", active);
  faces_parts people = open_faces_parts(s);
  const std::uint32_t speech_quality = build.meta.quality;
  const std::uint32_t answer_dim = answer.meta.dim;
  // What goes out is released below, after the swap and with no lock held:
  // a tower's destructor can wait minutes for a Core ML compile (retire).
  loaded_clip old_build, old_answer;
  faces_parts old_people;
  loaded_sound old_sound;
  loaded_speech old_speech;
  begin_answer_swap();
  {
    std::lock_guard lock(models_m_);
    old_build = std::move(build_);
    old_answer = std::move(answer_);
    old_people.model = std::move(faces_model_);
    old_people.db = std::move(faces_);
    old_sound = std::move(sound_);
    old_speech = std::move(speech_);
    build_ = std::move(build);
    answer_ = std::move(answer);
    sensitive_refresh_ = true;  // #833: the answering tower's scores and thresholds
    sensitive_seen_ = 0;
    build_compute_ = s.compute;
    faces_model_ = std::move(people.model);
    faces_ = std::move(people.db);
    faces_scanned_ = std::move(people.scanned);
    sound_ = {};
    speech_ = {};
    docs_ = {};
    publish_pieces_locked();
  }
  load_vectors(active, answer_dim);
  sounds_.reset(0);
  meanings_.reset(0);
  {
    std::lock_guard lock(speech_m_);
    speech_rows_.clear();
    forget_speech_locked(nullptr);
  }
  end_answer_swap();
  retire(std::move(old_build.model));
  retire(std::move(old_answer.model));
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  // Pictures index and answer from here; the audio models (another ~15 s on
  // a GPU) load behind them rather than holding the whole pack in LOADING.
  models_failed_ = false;
  models_ready_ = true;
  loading_ = false;
  work_cv_.notify_all();
  infer::backend landed = infer::backend::cpu;
  {
    std::lock_guard lock(models_m_);
    landed = build_.on;
  }
  post(MV_ADDON_EVENT_AI_COMPUTE, 0, static_cast<std::int64_t>(landed));

  load_labels();
  load_audio(s, speech_quality, false);
  load_docs(false);
}

void engine::retire(std::shared_ptr<infer::embedder> model) {
  if (!model) return;
  {
    std::lock_guard lock(models_m_);
    if (model == build_.model || model == answer_.model) return;  // still in service
  }
  for (const auto& r : retired_) {
    if (r == model) return;
  }
  retired_.push_back(std::move(model));
  reap_retired();
}

void engine::reap_retired() {
  // use_count 1: nothing else can reach it (it is in neither slot), so no
  // other thread can take a copy between the test and the release.
  retired_.erase(std::remove_if(retired_.begin(), retired_.end(),
                                [](const std::shared_ptr<infer::embedder>& m) {
                                  return m.use_count() == 1 && !m->settling();
                                }),
                 retired_.end());
}

void engine::publish_pieces_locked() {
  pieces_view v;
  v.faces_ready = faces_model_ != nullptr;
  v.sound_ready = sound_.model != nullptr;
  v.speech_ready = speech_.model != nullptr;
  v.docs_ready = docs_.model != nullptr;
  v.docs_name = docs_.name;
  v.sound_name = sound_.name;
  v.speech_name = speech_.name;
  std::lock_guard lock(pieces_m_);
  pieces_ = std::move(v);
}

std::uint64_t engine::settled_answer_gen() const {
  // A swap holds the generation odd for the vector reload only (the towers
  // opened before it began): well under a second at 100 k frames.
  for (int i = 0; i < 1000 && !stopping_; ++i) {
    const std::uint64_t g = answer_gen_.load();
    if ((g & 1) == 0) return g;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return answer_gen_.load();
}

// People refinement (docs/design/17): re-checks one person's faces against the core
// of that person and of everyone else, in passes. Only when the user asks
// ("Refine" on the person in People); the caller's worker thread. The
// snapshot and the commit hold the People lock (a full snapshot reads every
// face vector: ~50 MB at 100 k faces); the compute between them holds
// nothing, so an indexing worker or a People call never waits on it, and a
// user correction made meanwhile wins (the commit skips any face that changed).
result<std::uint32_t> engine::person_refine(std::int64_t person) {
  MV_TRY(refine_run r, refine_person_run(person, false));
  // Every move leaves `person` (focus): to someone else, to nobody, or to a
  // new person made of faces that left together.
  return r.stats.evicted + r.stats.moved + r.stats.regrouped;
}

// The refinement of one person (focus) or of everyone (0), as a look first
// (`dry`: nothing committed) or for real. Same lock discipline as before: the
// snapshot and the commit hold the People lock, the compute holds nothing.
result<engine::refine_run> engine::refine_person_run(std::int64_t person, bool dry) {
  refine_snapshot snap;
  refine_params params;
  std::string spec;
  std::uint32_t dim = 0;
  {
    std::lock_guard lock(models_m_);
    if (!faces_ || !faces_model_ || person < 0) return err(status::invalid_arg);
    if (!dry && options_.read_only) return err(status::unsupported_format);
    params = faces_model_->tuning().refine();  // the model's own (model.json)
    spec = faces_model_->spec_key();
    dim = faces_model_->dim();
    snap = faces_->refine_begin(true);
  }
  refine_input in;
  in.dim = dim;
  in.emb = snap.emb;
  in.faces = snap.faces;
  in.fixed = snap.fixed;
  in.named = snap.named;
  in.regroup = true;
  in.focus = person;
  in.cancel = &stopping_;
  refine_run r;
  r.out = refine_people(in, params);
  r.params = params;
  r.dim = dim;
  r.serial = snap.serial;
  if (stopping_) return err(status::cancelled);
  const auto place = [&r](const std::vector<refine_move>& moves) {
    std::map<std::int64_t, std::int64_t> to;
    for (const refine_move& m : moves) to[m.face] = m.to > 0 ? m.to : 0;
    r.where.clear();
    r.where.reserve(r.snap.faces.size());
    for (const refine_face& f : r.snap.faces) {
      const auto it = to.find(f.id);
      r.where.push_back(it == to.end() ? f.person : it->second);
    }
  };
  if (dry) {
    r.snap = std::move(snap);
    place(r.out.moves);
    return r;
  }
  std::size_t rescanned = 0;
  {
    std::lock_guard lock(models_m_);
    if (!faces_ || faces_->serial() != snap.serial) return err(status::cancelled);  // People turned off or reopened
    r.stats = faces_->refine_commit(snap, r.out);
    // Borderline stills from before flip averaging: the People pass looks
    // at them again, and the new vectors replace the old box by box.
    for (std::int64_t asset : r.stats.recheck_assets) {
      if (faces_->rescan(asset, spec)) {
        faces_scanned_.erase(asset);
        ++rescanned;
      }
    }
  }
  if (rescanned > 0) {
    std::lock_guard lock(work_m_);
    queue_exhausted_ = false;
    work_cv_.notify_all();
  }
  if (r.stats.changed()) post(MV_ADDON_EVENT_AI_PEOPLE);
  r.snap = std::move(snap);
  place(r.stats.applied);
  return r;
}

namespace {

void face_fields(json::writer& w, const face_row& f) {
  w.key("face").integer(f.id);
  w.key("path").string(f.path);
  w.key("pts_ms").integer(f.pts_ms);
  w.key("box").begin_array();
  w.number(f.x).number(f.y).number(f.w).number(f.h);
  w.end_array();
}

const char* why_name(refine_why w) {
  switch (w) {
    case refine_why::move: return "move";
    case refine_why::evict: return "evict";
    case refine_why::admit: return "admit";
    case refine_why::regroup: return "regroup";
  }
  return "move";
}

void cover_fields(json::writer& w, const face_row& c) {
  w.key("cover_face").integer(c.id);
  w.key("cover_path").string(c.path);
  w.key("cover_ms").integer(c.pts_ms);
  w.key("cover_box").begin_array();
  w.number(c.x).number(c.y).number(c.w).number(c.h);
  w.end_array();
}

}  // namespace

result<std::string> engine::person_refine_json(std::int64_t person, bool dry) {
  if (person <= 0) return err(status::invalid_arg);
  MV_TRY(refine_run r, refine_person_run(person, dry));
  // A look first lists what the refinement would do (a new person as its
  // group number); for real, what it did, `to` the person each face went to.
  const std::vector<refine_move>& moves = dry ? r.out.moves : r.stats.applied;
  std::vector<std::pair<refine_move, face_row>> rows;
  std::map<std::int64_t, std::string> names;
  {
    std::lock_guard lock(models_m_);
    if (!faces_) return err(status::invalid_arg);
    for (const auto& [id, name] : faces_->names()) names[id] = name;
    for (const refine_move& m : moves) {
      if (m.from != person) continue;
      if (auto f = faces_->face(m.face)) rows.emplace_back(m, std::move(*f));
    }
  }
  json::writer w;
  w.begin_object();
  w.key("dry").boolean(dry);
  w.key("removed").integer(static_cast<std::int64_t>(rows.size()));
  w.key("faces").begin_array();
  for (const auto& [m, f] : rows) {
    w.begin_object();
    face_fields(w, f);
    w.key("why").string(why_name(m.why));
    w.key("to").integer(m.to > 0 ? m.to : 0);
    w.key("group").integer(m.to < 0 ? -m.to : 0);
    w.key("to_name").string(m.to > 0 && names.count(m.to) ? names[m.to] : std::string());
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

result<engine::dedupe_result> engine::people_dedupe() {
  MV_TRY(dedupe_run r, people_dedupe_run(false));
  dedupe_result out;
  out.merged = r.merged;
  out.moved = r.moved;
  return out;
}

result<engine::dedupe_run> engine::people_dedupe_run(bool dry) {
  // 1. Every face re-checked: person_refine's pass, for everyone at once.
  //    Misfiled faces move, unassigned faces join or regroup.
  MV_TRY(refine_run rr, refine_person_run(0, dry));
  // 2. Who is named, how large, and which pairs the user kept apart, after
  //    the moves (committed, unless this is a look first).
  dedupe_run r;
  std::vector<dedupe_person> people;
  std::vector<std::pair<std::int64_t, std::int64_t>> apart;
  {
    std::lock_guard lock(models_m_);
    if (!faces_ || faces_->serial() != rr.serial) return err(status::cancelled);  // People turned off or reopened
    for (const person_row& p : faces_->people(0, nullptr)) {
      people.push_back({p.id, p.name, p.faces});
      r.rows[p.id] = p;
    }
    apart = faces_->merge_blocks();
  }
  // 3. The same person twice (face_refine.h find_duplicates), computed with
  //    no lock held; then the merges, survivor first. merge_auto checks the
  //    pair again (a split or a rejection since) and pins nothing.
  dedupe_input din;
  din.dim = rr.dim;
  din.protos = rr.out.protos;
  din.people = people;
  din.apart = apart;
  din.emb = rr.snap.emb;
  din.faces = rr.snap.faces;
  din.where = rr.where;
  din.cancel = &stopping_;
  r.groups = find_duplicates(din, rr.params);
  if (stopping_) return err(status::cancelled);
  r.tokens.assign(r.groups.size(), {});
  if (!dry) {
    std::lock_guard lock(models_m_);
    if (!faces_ || faces_->serial() != rr.serial) return err(status::cancelled);
    for (std::size_t g = 0; g < r.groups.size(); ++g) {
      r.tokens[g].assign(r.groups[g].size(), 0);
      for (std::size_t i = 1; i < r.groups[g].size(); ++i) {
        std::int64_t token = 0;
        const auto merged = faces_->merge_auto(r.groups[g][0], r.groups[g][i], &token);
        if (merged && merged.value()) {
          ++r.merged;
          r.tokens[g][i] = token;
        }
      }
    }
  } else {
    for (const auto& g : r.groups) r.merged += static_cast<std::uint32_t>(g.size() - 1);
  }
  r.moved = dry ? static_cast<std::uint32_t>(rr.out.moves.size())
                : rr.stats.evicted + rr.stats.moved + rr.stats.admitted + rr.stats.regrouped;
  if (!dry && r.merged > 0) post(MV_ADDON_EVENT_AI_PEOPLE);
  return r;
}

result<std::string> engine::people_dedupe_json(bool dry) {
  MV_TRY(dedupe_run r, people_dedupe_run(dry));
  json::writer w;
  w.begin_object();
  w.key("dry").boolean(dry);
  w.key("merged").integer(r.merged);
  w.key("moved").integer(r.moved);
  w.key("merges").begin_array();
  for (std::size_t g = 0; g < r.groups.size(); ++g) {
    const std::int64_t into = r.groups[g][0];
    const person_row& in = r.rows[into];
    w.begin_object();
    w.key("into").integer(into);
    w.key("into_name").string(in.name);
    w.key("into_faces").integer(in.faces);
    cover_fields(w, in.cover);
    w.key("from").begin_array();
    for (std::size_t i = 1; i < r.groups[g].size(); ++i) {
      const std::int64_t id = r.groups[g][i];
      // For real, only the merges that happened (a pair kept apart since is left).
      if (!dry && (r.tokens[g].size() <= i || r.tokens[g][i] == 0)) continue;
      const person_row& p = r.rows[id];
      w.begin_object();
      w.key("id").integer(id);
      w.key("name").string(p.name);
      w.key("faces").integer(p.faces);
      cover_fields(w, p.cover);
      w.key("undo").integer(dry ? 0 : r.tokens[g][i]);
      w.end_object();
    }
    w.end_array();
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

// "Re-analyse faces" (docs/design/17 "People model"): forget what the People pass
// has scanned, so the workers analyse every asset again. faces_db::add then
// replaces each face in place (box by box, keeping person, pin, rejections)
// and holds new faces back until settle_people files them.
expected engine::people_reanalyse() {
  if (importing_elsewhere()) return err(status::busy);
  {
    std::lock_guard lock(models_m_);
    if (!faces_ || !faces_model_) return err(status::invalid_arg);
    MV_TRY_VOID(faces_->rerun_all());
    faces_scanned_.clear();
  }
  {
    std::lock_guard lock(work_m_);
    queue_exhausted_ = false;
  }
  work_cv_.notify_all();
  refresh_counts();
  post(MV_ADDON_EVENT_AI_STATUS);
  return {};
}

// #398: the index's coordinates for the host table's locations_of_index.
// index.db is the only thing read: the tag backfill put lat / lon there.
expected engine::each_location(const std::function<bool(const index_db::located&)>& visit) {
  if (!db_) return err(status::not_found);
  std::int64_t after = 0;
  for (;;) {
    if (stopping_.load(std::memory_order_relaxed)) return err(status::cancelled);
    MV_TRY(std::vector<index_db::located> batch, db_->located_assets(after, kLocationBatch));
    for (const index_db::located& l : batch) {
      if (!visit(l)) return err(status::cancelled);
    }
    if (batch.size() < kLocationBatch) return {};
    after = batch.back().id;
  }
}

// The settle at the end of a re-run. Every face is this model's now, the
// people are the user's (carried box by box); a full refinement with no
// focus judges every unpinned face: it may leave a person the new vectors
// say it never belonged to, move to the one it does, or (waiting since its
// re-analysis) join the person it clearly matches; waiting faces that match
// each other but nobody become new people. A few calls, until nothing moves,
// then the merge. Same lock discipline as person_refine: the snapshot and
// commit hold the People lock, the compute holds nothing.
void engine::settle_people() {
  settling_ = true;
  refresh_counts();
  post(MV_ADDON_EVENT_AI_STATUS);
  bool any = false;
  for (int round = 0; round < 3 && !stopping_; ++round) {
    refine_snapshot snap;
    refine_params params;
    std::uint32_t dim = 0;
    {
      std::lock_guard lock(models_m_);
      if (!faces_ || !faces_model_) break;
      params = faces_model_->tuning().refine();
      dim = faces_model_->dim();
      snap = faces_->refine_begin(true);
    }
    refine_input in;
    in.dim = dim;
    in.emb = snap.emb;
    in.faces = snap.faces;
    in.fixed = snap.fixed;
    in.named = snap.named;
    in.regroup = true;
    in.cancel = &stopping_;
    const refine_output out = refine_people(in, params);
    if (stopping_) break;
    refine_stats st;
    {
      std::lock_guard lock(models_m_);
      if (!faces_ || faces_->serial() != snap.serial) break;
      st = faces_->refine_commit(snap, out);
    }
    if (!st.changed()) break;
    any = true;
  }
  {
    std::lock_guard lock(models_m_);
    if (faces_ && faces_model_ && !stopping_) {
      if (faces_->consolidate(faces_model_->tuning().merge_at) > 0) any = true;
      faces_->rerun_done();
    }
  }
  settling_ = false;
  refresh_counts();
  if (any) post(MV_ADDON_EVENT_AI_PEOPLE);
  post(MV_ADDON_EVENT_AI_STATUS);
}

engine::faces_parts engine::open_faces_parts(const settings& s, std::shared_ptr<face_analyzer> model) {
  faces_parts out;
  if (!s.faces) return out;
  if (!model && deps_.open_faces) {
    if (auto f = deps_.open_faces(s.compute); f && *f) model = std::shared_ptr<face_analyzer>(std::move(*f));
  }
  if (model) {
    out.model = std::move(model);
    auto db = faces_db::open(join(data_dir_, "faces.db"), out.model->tuning(), out.model->dim(),
                             out.model->spec_key());
    if (db) {
      out.db = std::move(*db);
      for (std::int64_t a : out.db->scanned_assets(out.model->spec_key())) out.scanned.insert(a);
    } else {
      out.model.reset();
    }
  }
  return out;
}

// A piece (People, Sound) came or went, or People was turned on: re-read the
// pieces only. The picture towers keep running and nothing waits in LOADING:
// reopening them was a second Core ML compile of the tower (minutes, gigabytes
// written) on every piece install, while indexing and searches were stopped.
void engine::load_pieces() {
  if (!models_ready_) {
    // The towers are not in (they failed, or a full load is pending): the
    // full load reads the pieces as well.
    if (!models_failed_) return;
    reload_models_ = true;
    return;
  }
  settings s;
  {
    std::lock_guard lock(settings_m_);
    s = settings_;
  }
  std::uint32_t speech_quality;
  std::string faces_spec;  // "" when People is not running
  {
    std::lock_guard lock(models_m_);
    speech_quality = build_.meta.quality;
    if (faces_ && faces_model_) faces_spec = faces_model_->spec_key();
  }
  // People: the piece may have come or gone. Running already with the same
  // model: only the analyzer is swapped, so the database a worker is adding
  // to (and what it has scanned) stays. Anything else reopens it all.
  if (s.faces || !faces_spec.empty()) {
    std::shared_ptr<face_analyzer> model;
    if (s.faces && deps_.open_faces) {
      if (auto f = deps_.open_faces(s.compute); f && *f) model = std::shared_ptr<face_analyzer>(std::move(*f));
    }
    if (model && !faces_spec.empty() && model->spec_key() == faces_spec) {
      std::lock_guard lock(models_m_);
      faces_model_ = std::move(model);
      publish_pieces_locked();
    } else {
      faces_parts people = model ? open_faces_parts(s, std::move(model)) : faces_parts{};
      std::lock_guard lock(models_m_);
      faces_model_ = std::move(people.model);
      faces_ = std::move(people.db);
      faces_scanned_ = std::move(people.scanned);
      publish_pieces_locked();
    }
    post(MV_ADDON_EVENT_AI_PEOPLE);
  }
  load_audio(s, speech_quality, true);
  load_docs(true);
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  refresh_counts();
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_STATUS);
}

void engine::load_audio(const settings& s, std::uint32_t speech_quality, bool replacing) {
  // Audio (2026-09-27): only with the ai-audio piece. Speech follows the
  // picture tower's quality: Whisper small where CLIP High runs, else base.
  loaded_sound sound;
  loaded_speech speech;
  if ((deps_.open_sound || deps_.open_speech) && !wait_viewer_quiet()) return;
  if (deps_.open_sound && !stopping_) {
    if (auto so = deps_.open_sound(s.compute)) {
      sound = std::move(*so);
      sound.generic.clear();
      for (const std::string& g : sound.generic_prompts) {
        if (auto v = sound.model->embed_text(g)) sound.generic.push_back(std::move(*v));
      }
    }
  }
  if (deps_.open_speech && !stopping_) {
    if (auto sp = deps_.open_speech(speech_quality, s.compute)) speech = std::move(*sp);
  }
  if (!sound.model && !speech.model) {
    if (!replacing) return;
    // The piece went: its models first (a worker holding one finishes its
    // clip with its own copy), then what they answered from.
    // The Whisper and what it answers go together, in one section.
    install_speech(std::string(), [&] {
      sound_ = {};
      speech_ = {};
      publish_pieces_locked();
    });
    sounds_.reset(0);
    if (deps_.after_speech_install) deps_.after_speech_install();
    return;
  }
  // The stored vectors and transcripts first, then the models: a job that
  // lands between the two must not be wiped by the reload.
  sounds_.reset(sound.model ? sound.dim : 0);
  if (sound.model) {
    (void)db_->each_frame(sound.spec_key, [&](const frame_out& f) {
      sounds_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
    });
  }
  // With a Whisper: its transcript where it wrote one, else whichever Whisper
  // did (Auto on the CPU picks the fast one; the high one may have written
  // every transcript there is). Without one, no transcript answers. Read
  // outside the locks; swapped in with the Whisper, in one section.
  const std::string preferred = speech.model ? speech.spec_key : std::string();
  install_speech(preferred, [&] {
    sound_ = std::move(sound);
    speech_ = std::move(speech);
    publish_pieces_locked();
  });
  if (deps_.after_speech_install) deps_.after_speech_install();
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  refresh_counts();
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_STATUS);
}

void engine::load_docs(bool replacing) {
  // #354 D3: only with the ai-docs piece. Small (tens of MB) and on CPU: it
  // answers a query in milliseconds and embeds a passage in a few.
  loaded_docs docs;
  if (deps_.open_docs && !stopping_) {
    if (!options_.read_only && !wait_viewer_quiet()) return;
    if (auto d = deps_.open_docs()) {
      docs = std::move(*d);
      docs.generic.clear();
      for (const std::string& g : docs.generic_prompts) {
        if (auto v = docs.model->embed_query(g)) docs.generic.push_back(std::move(*v));
      }
    }
  }
  if (!docs.model) {
    if (!replacing) return;
    {
      std::lock_guard lock(models_m_);
      docs_ = {};
      publish_pieces_locked();
    }
    meanings_.reset(0);
    return;
  }
  // The stored vectors first, then the model: a job that lands between the
  // two must not be wiped by the reload.
  meanings_.reset(docs.dim);
  reader_meaning_ = 0;
  (void)db_->each_passage_vec(docs.spec_key, [&](const frame_out& f) {
    meanings_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
    reader_meaning_ = f.id;
  });
  {
    std::lock_guard lock(models_m_);
    docs_ = std::move(docs);
    publish_pieces_locked();
  }
  if (options_.read_only) return;
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  text_counts_due_ = true;
  refresh_counts();
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_STATUS);
}

void engine::load_vectors(const std::string& spec, std::uint32_t dim) {
  store_.reset(dim);
  (void)db_->each_frame(spec, [&](const frame_out& f) { store_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb); });
}

void engine::load_labels() {
  // The label vocabulary in the answering tower's space (vocabulary.h, issue
  // #85): embedded once per tower and label list, kept in labels.f32 beside
  // the index (a few seconds of text tower on first use), then each row's bar
  // is filled behind the searches. Until then every row passes, as before.
  loaded_clip answer;
  {
    std::lock_guard lock(models_m_);
    answer.model = answer_.model;
    answer.meta = answer_.meta;
  }
  if (!answer.model || answer.meta.dim == 0 || store_.dim() != answer.meta.dim) return;
  const auto words = labels();
  std::uint64_t key = 1469598103934665603ull;  // FNV-1a of the tower and the list
  const auto mix = [&](std::string_view s) {
    for (unsigned char c : s) key = (key ^ c) * 1099511628211ull;
    key = (key ^ 0xFFu) * 1099511628211ull;
  };
  mix(answer.meta.spec_key);
  for (std::string_view w : words) mix(w);
  const std::uint32_t dim = answer.meta.dim;
  const std::uint32_t count = static_cast<std::uint32_t>(words.size());
  const std::string file = join(data_dir_, "labels.f32");
  std::vector<float> vocab;
  {
    std::ifstream in(fs_path(file), std::ios::binary);
    std::uint64_t k = 0;
    std::uint32_t n = 0, d = 0;
    if (in.read(reinterpret_cast<char*>(&k), 8) && in.read(reinterpret_cast<char*>(&n), 4) &&
        in.read(reinterpret_cast<char*>(&d), 4) && k == key && n == count && d == dim) {
      vocab.resize(std::size_t{count} * dim);
      if (!in.read(reinterpret_cast<char*>(vocab.data()), static_cast<std::streamsize>(vocab.size() * 4))) vocab.clear();
    }
  }
  if (vocab.empty()) {
    // A reader writes nothing and embeds nothing: without the file every row passes.
    if (options_.read_only) return;
    vocab.reserve(std::size_t{count} * dim);
    for (std::string_view w : words) {
      if (stopping_ || reload_models_) return;
      auto v = answer.model->embed_text(w);
      if (!v || v->size() != dim) return;
      vocab.insert(vocab.end(), v->begin(), v->end());
    }
    const std::string tmp = file + ".tmp";
    {
      std::ofstream out(fs_path(tmp), std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(&key), 8);
      out.write(reinterpret_cast<const char*>(&count), 4);
      out.write(reinterpret_cast<const char*>(&dim), 4);
      out.write(reinterpret_cast<const char*>(vocab.data()), static_cast<std::streamsize>(vocab.size() * 4));
    }
    std::error_code ec;
    std::filesystem::rename(fs_path(tmp), fs_path(file), ec);
  }
  // The tower may have changed while the labels embedded: the store is only
  // given labels of the tower whose vectors it holds.
  {
    std::lock_guard lock(models_m_);
    if (answer_.model != answer.model) return;
  }
  store_.set_labels(vocab, count);
}

void engine::maybe_finish_migration() {
  std::string build_spec, active_spec;
  {
    std::lock_guard lock(models_m_);
    build_spec = build_.meta.spec_key;
    active_spec = answer_.meta.spec_key;
  }
  if (build_spec.empty() || build_spec == active_spec) return;
  const counts c = db_->count(build_spec);
  if (c.assets > c.done + c.failed) return;
  // The new index is complete: it answers from now on, and the old vectors go.
  // The tower and its vectors change together (answer_gen_), and the old
  // tower is released off the lock (retire).
  loaded_clip old_answer;
  std::uint32_t dim = 0;
  begin_answer_swap();
  {
    std::lock_guard lock(models_m_);
    old_answer = std::move(answer_);
    answer_ = build_;
    dim = build_.meta.dim;
  }
  sensitive_refresh_ = true;  // #833: the new tower's scores answer now
  (void)db_->set_meta("active_spec", build_spec);
  load_vectors(build_spec, dim);
  end_answer_swap();
  retire(std::move(old_answer.model));
  (void)db_->drop_spec(active_spec);
  // A change of tier (#482): the old tier's fetched models are no longer
  // needed by anything that answers.
  if (deps_.prune_models && !dl_running_) deps_.prune_models();
  post(MV_ADDON_EVENT_AI_STATUS);
  load_labels();
}

// ---- model tiers and downloads (#482) -------------------------------------------------

expected engine::set_tier(const std::string& value_json) {
  const auto v = json::parse(value_json, 2);
  if (!v || v->k != json::kind::string || v->s.empty() || v->s.size() >= 32) return err(status::invalid_arg);
  for (const char c : v->s) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return err(status::invalid_arg);
  }
  {
    std::lock_guard lock(settings_m_);
    if (settings_.tier == v->s) {
      kick_.store(true);  // the same tier again: fetch what is missing (Retry)
    } else {
      settings_.tier = v->s;
    }
  }
  save_settings();
  if (deps_.set_tier) deps_.set_tier(v->s);
  if (models_held()) {
    // The choice is saved; the download and the towers wait for Start indexing.
    post(MV_ADDON_EVENT_AI_STATUS);
    return {};
  }
  // A download for the old tier stops (its part files stay until pruned);
  // the pack switches; the new tier's files come, then its towers open and
  // re-index while the old index answers (load_models, open_clip_spec).
  dl_stop_ = true;
  kick_.store(false);
  kick_download();
  reload_models_ = true;
  reload_pieces_ = true;
  control_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_STATUS);
  return {};
}

void engine::kick_download() {
  {
    std::lock_guard lock(dl_m_);
    dl_kick_ = true;
  }
  dl_cv_.notify_all();
}

void engine::download_loop() {
  platform::enter_background();
  for (;;) {
    {
      std::unique_lock lock(dl_m_);
      dl_cv_.wait(lock, [this] { return dl_kick_ || stopping_.load(); });
      if (stopping_) return;
      dl_kick_ = false;
      dl_stop_ = false;  // under dl_m_: stop() sets it there, and this must not undo that
    }
    dl_running_ = true;
    auto last_post = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    const auto progress = [&](const fetch_progress& p) {
      {
        std::lock_guard lock(dl_m_);
        dl_progress_ = p;
      }
      const auto now = std::chrono::steady_clock::now();
      if (p.state != fetch_state::downloading || now - last_post > std::chrono::milliseconds(500)) {
        last_post = now;
        post(MV_ADDON_EVENT_AI_STATUS);
      }
    };
    // The picture towers are verified: search can open on them now, while
    // speech, sounds, faces and documents follow.
    const auto pictures = [this] {
      if (models_waiting_ || !models_ready_) {
        reload_models_ = true;
        control_cv_.notify_all();
      }
    };
    const expected r = deps_.fetch_models(dl_stop_, progress, pictures);
    dl_running_ = false;
    {
      std::lock_guard lock(dl_m_);
      if (r) {
        dl_progress_.state = fetch_state::done;
      } else if (r.error() == status::cancelled) {
        dl_progress_.state = fetch_state::idle;
      } else if (r.error() == status::not_found) {
        dl_progress_.state = fetch_state::gone;
      } else if (r.error() != status::unsupported_format) {
        dl_progress_.state = fetch_state::failed;
      }
    }
    if (r) {
      // Everything is here: the pieces' models open (and the towers, if the
      // pictures came before the engine looked).
      reload_pieces_ = true;
      if (models_waiting_ || !models_ready_) reload_models_ = true;
      control_cv_.notify_all();
    }
    post(MV_ADDON_EVENT_AI_STATUS);
  }
}

// ---- control ------------------------------------------------------------------------------

void engine::control_loop() {
  loading_ = true;
  {
    // #482 T4: the picker's local check, once, here (sysctl / DXGI: never the
    // UI thread). Never sent anywhere.
    std::string m = deps_.machine ? deps_.machine() : machine_json(probe_machine(data_dir_));
    std::lock_guard lock(machine_m_);
    machine_json_ = std::move(m);
  }
  // #509: the tiers too, now, not with the models: those wait for a quiet
  // viewer and the runtime, and until then the picker had nothing to offer.
  // The chromes re-read on this status.
  if (deps_.read_tiers) deps_.read_tiers();
  refresh_counts();
  post(MV_ADDON_EVENT_AI_STATUS);
  {
    // #403: the OS text reader, on this thread (not a host's UI thread).
    auto reader = deps_.text ? deps_.text() : make_text_reader();
    std::lock_guard lock(models_m_);
    text_none_ = reader == nullptr;
    text_ = std::move(reader);
  }
  {
    // #354: PDFium from beside the pack, on this thread. Documents set aside
    // because nothing here could read them (an older pack or host) are tried
    // again now that something may.
    auto pdf = deps_.pdf ? deps_.pdf() : make_pdf_reader();
    const bool any = pdf != nullptr || host_.has_document_text();
    {
      std::lock_guard lock(models_m_);
      pdf_ready_ = pdf != nullptr;
      pdf_ = std::move(pdf);
    }
    if (any) (void)db_->reset_state(kDocTextSpec, work_state::unavailable);
  }
  if (options_.defer_models && !models_requested_.load()) {
    loading_ = false;
    refresh_counts();
    post(MV_ADDON_EVENT_AI_STATUS);
    {
      std::unique_lock lock(control_m_);
      // Timed: stop() sets stopping_ without this lock, and it joins this thread.
      while (!stopping_ && !models_requested_) control_cv_.wait_for(lock, std::chrono::milliseconds(200));
    }
    if (stopping_) return;
    bool chosen = false;
    {
      std::lock_guard lock(settings_m_);
      chosen = !settings_.tier.empty();
    }
    if (chosen) kick_download();
    loading_ = true;
  }
  load_models();
  const unsigned cores = std::max(1u, platform::hardware_threads());
  const unsigned n = std::max(1u, std::min(2u, cores / 4));
  for (unsigned i = 0; i < n; ++i) workers_.emplace_back([this, i] { worker_loop(i); });
  double last_full_scan = 0;
  double last_watched_scan = 0;
  double last_photos_scan = 0;
  double last_consolidate = now_s();
  double last_resume_write = 0;
  std::uint32_t last_state = 0xFFFF;
  while (!stopping_) {
    if (reload_models_.load()) {
      loading_ = true;  // before the flag clears (wait_idle reads them in the other order)
      reload_models_ = false;
      reload_pieces_ = false;  // a full load reads the pieces too
      load_models();
      refresh_counts();
      ++reloads_done_;
    } else if (reload_pieces_.exchange(false)) {
      load_pieces();
    }
    {
      // An export / import (docs/design/17 "Sharing an index"): here, so it never
      // runs beside a scan or a model load.
      std::optional<transfer_job> t;
      {
        std::lock_guard lock(transfer_m_);
        if (!transfer_queue_.empty()) {
          t = std::move(transfer_queue_.front());
          transfer_queue_.pop_front();
        }
      }
      if (t) run_transfer(std::move(*t));
    }
    if (drop_audio_.exchange(false)) drop_audio();
    if (drop_documents_.exchange(false)) drop_documents();
    if (drop_pages_.exchange(false)) drop_pages();
    bool all = false;
    std::set<std::int64_t> some;
    const double t = now_s();
    // PhotoKit reports bursts (an iCloud sync is many); one enumeration (~0.4 s
    // warm at 23 k assets) per ten seconds at most.
    if (photos_root_ != 0 && t - last_photos_scan >= deps_.photos_rescan_gap_s && photos_changed_.exchange(false)) {
      std::lock_guard lock(control_m_);
      rescan_roots_.insert(photos_root_);
    }
    std::map<std::string, std::uint32_t> changes;  // the host's watch, once due
    {
      std::lock_guard lock(control_m_);
      all = rescan_all_;
      rescan_all_ = false;
      some.swap(rescan_roots_);
      if (!dirty_dirs_.empty() &&
          (t - dirty_last_ >= deps_.tree_quiet_s || t - dirty_first_ >= deps_.tree_max_wait_s)) {
        changes.swap(dirty_dirs_);
      }
      scanning_ = all || !some.empty() || !changes.empty();
      scanning_roots_ = some;
      if (all) scanning_roots_.insert(0);
    }
    const bool walked = all || !some.empty() || !changes.empty();
    // docs/plans/index-watcher.md: the watch is set before any walk, so
    // nothing that lands between a walk and the watch is missed; a root it
    // could not watch is tried again with the backstop.
    const bool backstop = all || (t - last_full_scan) > 15 * 60;
    sync_watch(backstop, all || !some.empty() || backstop);
    if (walked) post(MV_ADDON_EVENT_AI_ROOTS);  // "Checking for changes…"
    if (all || some.count(photos_root_)) last_photos_scan = t;
    if (backstop) {
      // A root the host watches is walked whole once an hour, for what the
      // OS may have dropped without saying (docs/plans/index-watcher.md).
      const bool hourly = all || (t - last_watched_scan) > 60 * 60;
      scan_all(hourly);
      last_full_scan = t;
      if (hourly) last_watched_scan = t;
    } else {
      for (const root_row& r : db_->roots()) {
        if (some.count(r.id) && r.enabled && !held(r.id)) scan_root(r);
      }
    }
    if (!changes.empty()) scan_changes(changes);
    {
      std::lock_guard lock(control_m_);
      scanning_roots_.clear();
    }
    refresh_counts();
    scanning_ = false;
    // The walk is over even when it found nothing new: the rows stop saying so.
    if (walked) {
      post(MV_ADDON_EVENT_AI_ROOTS);
      // #832 review: a root that could not be read (held, unplugged, no
      // access) may be readable after this walk; the backfills look again.
      tags_pending_ = true;
      pixel_stats_pending_ = true;
      stats_skipped_.clear();
    }
    // #291: what the walk found (and an index migrated from schema 3) gets
    // its tags, a few seconds' worth per turn; the wait below is skipped
    // while more remain.
    const bool more_tags = backfill_tags();
    // #832: photos indexed before the pixel statistics, while nothing else runs.
    (void)backfill_pixel_stats();
    const bool more_sensitive = score_sensitive();
    if (walked || t - last_resume_write >= kResumeWriteSeconds) {
      // What a quit or a kill now would leave unfinished (issue #299): kept
      // current so the next launch can ask without loading the pack.
      write_resume(counting_spec(), db_->roots());
      last_resume_write = t;
    }
    {
      // Auto's large tower, still on CPU because the provider failed it in
      // the background (Core ML's upgrade): the small tower from here, and
      // from every start (the verdict is kept; 2026-10-05).
      bool auto_quality = false;
      {
        std::lock_guard sl(settings_m_);
        auto_quality = settings_.quality == MV_AI_QUALITY_AUTO && settings_.compute != MV_AI_COMPUTE_CPU_ONLY;
      }
      bool failed = false;
      {
        std::lock_guard ml(models_m_);
        failed = auto_quality && build_.model && build_.meta.quality == MV_AI_QUALITY_HIGH &&
                 !build_.model->settling() && build_.model->fault() != infer::provider_fault::none;
      }
      if (failed && large_failed_here() && !fallback_asked_.exchange(true)) reload_models_ = true;
    }
    maybe_finish_migration();
    reap_retired();
    // Plugging in ends an override even while no worker is asking (idle).
    if (battery_override_ && !power_state().on_battery) battery_override_ = false;
    {
      bool idle = false;
      {
        std::lock_guard wl(work_m_);
        idle = queue_exhausted_ && busy_workers_ == 0;
      }
      bool settle = false;
      {
        // Mean pairwise cosine now (faces_db::consolidate): the model's
        // merge_at (SFace 0.42) is just past same_person, where 0.55 to a
        // normalised centroid let two clusters whose faces averaged ~0.28
        // merge. Not during a re-run: its settle merges once, at the end,
        // as soon as the last asset is analysed.
        std::lock_guard lock(models_m_);
        if (faces_ && faces_model_ && idle) {
          if (faces_->settle_due()) {
            settle = true;
          } else if (t - last_consolidate > 60) {
            if (faces_->consolidate(faces_model_->tuning().merge_at) > 0) post(MV_ADDON_EVENT_AI_PEOPLE);
            last_consolidate = t;
          }
        }
      }
      if (settle) settle_people();
    }
    std::uint32_t state;
    {
      std::lock_guard lock(status_m_);
      state = status_.state;
    }
    if (state != last_state || state == MV_AI_STATE_INDEXING || state == MV_AI_STATE_YIELDING) {
      post(MV_ADDON_EVENT_AI_STATUS);
      last_state = state;
    }
    if (people_changed_.exchange(false)) post(MV_ADDON_EVENT_AI_PEOPLE);
    phone_tick(walked || backstop);
    std::unique_lock lock(control_m_);
    control_cv_.wait_for(lock, std::chrono::milliseconds(more_tags || more_sensitive ? 0 : 1000), [this] {
      if (stopping_.load() || reload_models_.load() || reload_pieces_.load() || rescan_all_ ||
          !rescan_roots_.empty() || drop_audio_.load() || drop_documents_.load() ||
          drop_pages_.load() || sensitive_refresh_.load()) {
        return true;
      }
      std::lock_guard tl(transfer_m_);  // control_m_ -> transfer_m_ (a leaf)
      return !transfer_queue_.empty();
    });
  }
}

// ---- a reader (docs/design/23) ------------------------------------------------------------------

void engine::reader_loop() {
  loading_ = true;
  const bool ok = load_reader();
  loading_ = false;
  models_ready_ = ok;
  models_failed_ = !ok;
  refresh_counts();
  post(MV_ADDON_EVENT_AI_STATUS);
  double last = now_s();
  if (options_.immutable) {
    // Nothing can have been committed: no timer, so an idle phone wakes for nothing.
    std::unique_lock lock(control_m_);
    control_cv_.wait(lock, [this] { return stopping_.load(); });
    return;
  }
  while (!stopping_) {
    {
      std::unique_lock lock(control_m_);
      control_cv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return stopping_.load(); });
    }
    if (stopping_) return;
    const double t = now_s();
    if (t - last < kReaderCatchUpSeconds) continue;
    last = t;
    if (db_->data_version() == reader_version_) continue;
    if (!models_ready_ || db_->meta("active_spec") != active_spec()) {
      // A first index, or the app finished a migration: start over.
      loading_ = true;
      const bool again = load_reader();
      loading_ = false;
      models_ready_ = again;
      models_failed_ = !again;
    } else {
      catch_up_reader();
    }
    refresh_counts();
    post(MV_ADDON_EVENT_AI_STATUS);
  }
}

bool engine::load_reader() {
  if (deps_.prepare) deps_.prepare();
  reader_version_ = db_->data_version();
  load_assets();
  const std::string active = db_->meta("active_spec");
  if (active.empty() || !deps_.open_clip_text || !deps_.qualities) return false;
  settings s;
  {
    std::lock_guard lock(settings_m_);
    s = settings_;
  }
  // People and transcripts need no model: they go in first, so a search by
  // name, date, place or words said answers while the tower is still loading
  // (docs/plans/mobile.md §9, "Readiness"), or when it cannot load at all.
  std::uint32_t quality = 0;
  for (std::uint32_t q : deps_.qualities()) {
    if (!deps_.clip_spec_key || deps_.clip_spec_key(q) == active) {
      quality = q;
      break;
    }
  }
  // People: names and faces only (search, the query language). The reader
  // clusters nothing, so the threshold and width it is opened with are unused.
  std::unique_ptr<faces_db> people;
  if (s.faces) {
    if (auto f = faces_db::open_read_only(join(data_dir_, "faces.db"), 0.40f, 128, options_.immutable)) people = std::move(*f);
  }
  reader_speech_spec_ = deps_.speech_spec_key && quality != 0 ? deps_.speech_spec_key(quality) : std::string();
  {
    std::lock_guard lock(models_m_);
    faces_ = std::move(people);
    speech_ = {};
    speech_.spec_key = reader_speech_spec_;
  }
  load_speech(reader_speech_spec_);  // "": no Whisper here, so no transcript answers
  catalogue_ready_ = true;

  // The tower whose vectors are in the index answers; the reader never
  // changes which (the app decides, and a migration it finishes shows up as
  // a new active_spec).
  loaded_clip answer;
  for (std::uint32_t q : deps_.qualities()) {
    if (deps_.clip_spec_key && deps_.clip_spec_key(q) != active) continue;
    auto c = deps_.open_clip_text(q);
    if (c && c->meta.spec_key == active) {
      answer = std::move(*c);
      break;
    }
  }
  if (!answer.model) return false;
  answer.generic.clear();
  for (const std::string& p : answer.meta.generic_prompts) {
    if (auto v = answer.model->embed_text(p)) answer.generic.push_back(std::move(*v));
  }
  loaded_sound sound;
  if (deps_.open_sound_text) {
    if (auto so = deps_.open_sound_text()) {
      sound = std::move(*so);
      sound.generic.clear();
      for (const std::string& g : sound.generic_prompts) {
        if (auto v = sound.model->embed_text(g)) sound.generic.push_back(std::move(*v));
      }
    }
  }
  loaded_clip old;
  begin_answer_swap();
  {
    std::lock_guard lock(models_m_);
    old = std::move(answer_);
    build_ = answer;  // what status reads; a reader builds nothing
    answer_ = std::move(answer);
    sound_ = std::move(sound);
    publish_pieces_locked();
  }
  reader_frame_ = 0;
  store_.reset(answer_.meta.dim);
  (void)db_->each_frame(active, [&](const frame_out& f) {
    store_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
    reader_frame_ = f.id;
  });
  reader_sound_ = 0;
  sounds_.reset(sound_.model ? sound_.dim : 0);
  if (sound_.model) {
    (void)db_->each_frame(sound_.spec_key, [&](const frame_out& f) {
      sounds_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
      reader_sound_ = f.id;
    });
  }
  load_docs(true);  // #354 D3: the passage vectors, with the ai-docs piece
  load_labels();    // the label bar answers here as it does in the app
  end_answer_swap();
  old = {};
  return true;
}

void engine::catch_up_reader() {
  reader_version_ = db_->data_version();
  // Assets that went or changed (mtime, size) lost their frames in the app:
  // drop them here before appending what was committed since.
  std::unordered_map<std::int64_t, asset_meta> before;
  {
    std::lock_guard lock(assets_m_);
    before = assets_;
  }
  load_assets();
  std::vector<std::int64_t> gone;
  {
    std::lock_guard lock(assets_m_);
    for (const auto& [id, m] : before) {
      auto it = assets_.find(id);
      if (it == assets_.end() || it->second.mtime != m.mtime) gone.push_back(id);
    }
  }
  const std::string active = active_spec();
  std::string sound_spec;
  {
    std::lock_guard lock(models_m_);
    sound_spec = sound_.model ? sound_.spec_key : std::string();
    if (faces_) {
      if (auto f = faces_db::open_read_only(join(data_dir_, "faces.db"), 0.40f, 128, options_.immutable)) faces_ = std::move(*f);
    }
  }
  begin_answer_swap();
  store_.remove_assets(gone);
  sounds_.remove_assets(gone);
  meanings_.remove_assets(gone);
  (void)db_->each_frame(active, [&](const frame_out& f) {
    store_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
    reader_frame_ = f.id;
  }, reader_frame_);
  if (!sound_spec.empty()) {
    (void)db_->each_frame(sound_spec, [&](const frame_out& f) {
      sounds_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
      reader_sound_ = f.id;
    }, reader_sound_);
  }
  {
    std::string docs_spec;
    {
      std::lock_guard lock(models_m_);
      if (docs_.model) docs_spec = docs_.spec_key;
    }
    if (!docs_spec.empty()) {
      (void)db_->each_passage_vec(docs_spec, [&](const frame_out& f) {
        meanings_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
        reader_meaning_ = f.id;
      }, reader_meaning_);
    }
  }
  load_speech(reader_speech_spec_);
  load_cues();
  end_answer_swap();
}

void engine::scan_all(bool watched) {
  std::set<std::int64_t> skip;
  if (!watched) {
    std::lock_guard lock(status_m_);
    skip = watched_roots_;
  }
  for (const root_row& r : db_->roots()) {
    if (stopping_) return;
    // A share keeps its 15-minute walk: its server can stop telling without an error.
    if (skip.count(r.id) && !network_roots_.count(r.id)) continue;
    if (r.enabled && !held(r.id)) scan_root(r);  // a held root waits for Resume (issue #299)
  }
}

// ---- the host's watch (docs/plans/index-watcher.md) ---------------------------------------

void engine::sync_watch(bool retry, bool fresh) {
  if (options_.read_only || !host_.has_watch_tree()) return;
  std::vector<root_row> roots;
  if (fresh) {
    roots = db_->roots();
  } else {
    // Idle: refresh_counts read them this pass already.
    std::lock_guard lock(status_m_);
    roots = roots_cache_;
  }
  std::vector<std::int64_t> ids;
  std::vector<std::string> paths;
  for (const root_row& r : roots) {
    // A held root is not walked, so not watched either: Resume walks it whole.
    if (!r.enabled || held(r.id) || is_photos_key(r.path)) continue;
    ids.push_back(r.id);
    paths.push_back(r.path);
  }
  bool missing = false;
  {
    std::lock_guard lock(status_m_);
    for (std::int64_t id : ids) missing = missing || watched_roots_.count(id) == 0;
  }
  if (ids == watch_ids_ && paths == watch_paths_ && !(retry && missing)) return;
  std::set<std::int64_t> on;
  if (ids.empty()) {
    if (watching_) (void)host_.watch_tree({}, nullptr, nullptr);
    watching_ = false;
  } else {
    const auto ok = host_.watch_tree(paths, &engine::on_tree_change, this);
    watching_ = true;  // even on an error: stop() still says "none"
    if (ok) {
      for (std::size_t i = 0; i < ids.size() && i < ok.value().size(); ++i) {
        if (ok.value()[i]) on.insert(ids[i]);
      }
    }
  }
  network_roots_.clear();
  if (host_.api()->volume_of) {
    for (std::size_t i = 0; i < ids.size(); ++i) {
      mv_addon_volume v{};
      if (host_.api()->volume_of(host_.api()->host, paths[i].c_str(), &v) == MV_OK && v.network) {
        network_roots_.insert(ids[i]);
      }
    }
  }
  watch_ids_ = std::move(ids);
  watch_paths_ = std::move(paths);
  bool moved = false;
  {
    std::lock_guard lock(status_m_);
    moved = on != watched_roots_;
    watched_roots_ = std::move(on);
  }
  if (moved) post(MV_ADDON_EVENT_AI_ROOTS);
}

void MV_CALL engine::on_tree_change(void* user, std::uint32_t, const char* dir, std::uint32_t flags) {
  // The host's watcher thread: note it and go (the control thread walks it).
  auto* self = static_cast<engine*>(user);
  if (!self || !dir) return;
  const double t = now_s();
  {
    std::lock_guard lock(self->control_m_);
    if (self->dirty_dirs_.empty()) self->dirty_first_ = t;
    self->dirty_last_ = t;
    self->dirty_dirs_[dir] |= flags;
  }
  self->control_cv_.notify_all();
}

void engine::scan_changes(const std::map<std::string, std::uint32_t>& changes) {
  // More folders than this in one root is a copy across the tree: one walk
  // of the root is cheaper than a walk and a stat each. Names that may have
  // been folders (MV_ADDON_TREE_SUBTREE, mostly files deleted) cost a stat
  // and no walk, so many more of them are taken one by one.
  constexpr std::size_t kWholeRootAt = 64;
  constexpr std::size_t kWholeRootAtNames = 4096;
  std::vector<std::string> keys;
  keys.reserve(watch_paths_.size());
  for (const std::string& p : watch_paths_) keys.push_back(path_key(p));
  std::map<std::int64_t, std::map<std::string, std::uint32_t>> by_root;
  for (const auto& [dir, flags] : changes) {
    // The innermost watched root it is in (a root inside another is its own).
    const std::string key = path_key(dir);
    std::size_t best = keys.size();
    for (std::size_t i = 0; i < keys.size(); ++i) {
      if ((key == keys[i] || under(key, keys[i])) && (best == keys.size() || keys[i].size() > keys[best].size())) {
        best = i;
      }
    }
    if (best != keys.size()) by_root[watch_ids_[best]][dir] |= flags;
  }
  for (const root_row& r : db_->roots()) {
    if (stopping_) return;
    const auto it = by_root.find(r.id);
    if (it == by_root.end() || !r.enabled || held(r.id)) continue;
    {
      std::lock_guard lock(control_m_);
      scanning_roots_.insert(r.id);
    }
    post(MV_ADDON_EVENT_AI_ROOTS);  // "Checking for changes…"
    std::size_t folders = 0;
    bool whole = it->second.size() > kWholeRootAtNames;
    for (const auto& [dir, flags] : it->second) {
      whole = whole || (flags & MV_ADDON_TREE_OVERFLOW) != 0;
      if ((flags & MV_ADDON_TREE_SUBTREE) == 0) ++folders;
    }
    whole = whole || folders > kWholeRootAt;
    if (whole) {
      scan_root(r);
    } else {
      scan_dirs(r, it->second);
    }
  }
}

bool engine::see_batch(const root_row& root, std::vector<index_db::seen_file>& batch, std::int64_t gen,
                       std::vector<std::int64_t>& changed) {
  if (batch.empty()) return true;
  auto r = db_->see_assets(root.id, batch, gen);
  if (!r) {
    batch.clear();
    return false;
  }
  std::vector<std::int64_t> motion;  // #407: a Live Photo's movie changed under its still
  {
  std::lock_guard lock(assets_m_);
  for (std::size_t i = 0; i < batch.size(); ++i) {
    const index_db::upsert& u = (*r)[i];
    if (u.changed) changed.push_back(u.id);
    if (u.motion_changed && !u.changed) motion.push_back(u.id);
    if (u.added && photos_note_new_ && root.id == photos_root_) photos_new_.insert(u.id);  // control thread
    asset_meta& m = assets_[u.id];
    if (u.changed || u.added) {
      m.tags = false;  // read again by the backfill (the index set tags = 0)
      m.taken_at.reset();  // dated by mtime until then (#404)
      m.exposure = query::exposure_facts{};  // #405: no values until read again
      tags_pending_ = true;
      pixel_stats_pending_ = true;  // #832: measured again (or first) once the picture pass is idle
    }
    m.path = batch[i].path;
    std::string key = path_key(m.path);
    if (key != m.key) {
      if (!m.key.empty()) unindex_key_locked(u.id, m.key);
      asset_by_key_[key] = u.id;
      m.key = std::move(key);
    }
    m.dir_key = dir_of(m.key);
    m.kind = batch[i].kind;
    m.root = root.id;
    m.mtime = batch[i].mtime;
    m.cloud = batch[i].cloud;
    set_motion_locked(u.id, m, batch[i].motion, batch[i].motion_cloud);
  }
  }
  batch.clear();
  motion_changed(motion);
  return true;
}

void engine::motion_changed(const std::vector<std::int64_t>& ids) {
  if (ids.empty()) return;
  // The index dropped the motion rows; the still's own vector comes back from
  // its row, so only the movie's moments leave the matrix.
  store_.remove_assets(ids);
  std::string active;
  {
    std::lock_guard lock(models_m_);
    active = answer_.meta.spec_key;
    if (faces_) {
      // The still's faces stay (people, pins, corrections); its movie's go,
      // and the People pass looks at the asset again.
      for (std::int64_t id : ids) {
        (void)faces_->forget_moments(id);
        faces_scanned_.erase(id);
      }
    }
  }
  if (!active.empty()) {
    for (std::int64_t id : ids) {
      (void)db_->each_frame_of(id, active, [&](const frame_out& f) {
        if (f.pts_ms < 0) store_.add(id, f.pts_ms, f.generic, f.scale, f.emb);
      });
    }
  }
}

void engine::scan_root(const root_row& root) {
  if (is_photos_key(root.path)) {
    scan_photos(root);
    return;
  }
  {
    std::lock_guard lock(status_m_);
    active_root_ = root.path;
  }
  const std::int64_t gen = db_->next_generation();
  // One value for the whole walk: a toggle mid-walk is the next walk's (on)
  // or drop_audio's (off).
  // #354: documents while they are shown and this folder indexes them; off,
  // a walk no longer sees them, so end_scan drops them and their text.
  const walk_kinds kinds{audio_files_.load(), document_files_.load() && docs_level(root.docs) >= 1};
  std::vector<index_db::seen_file> batch;
  std::vector<std::int64_t> changed;
  bool failed = false;
  std::uint64_t listed = 0;  // every file the walk saw, of any kind
  const expected walked = walk_dir(root, root.path, root.recursive ? 64 : 0, kinds, gen, batch, changed, failed, &listed);
  if (!walked && walked.error() != status::cancelled) {
    // An unreachable root (a share offline, a card pulled) keeps its index:
    // deleting rows because a drive is absent would throw work away. Settings
    // says so on the folder's row (roots_json "error") instead of "Up to date".
    // A walk that failed part way is the same, and what it did find is kept,
    // and indexed now: its new and changed files go to the workers as after
    // any walk (nothing is gone, and the root is not marked as checked).
    (void)see_batch(root, batch, gen, changed);
    {
      std::lock_guard lock(status_m_);
      root_errors_.insert(root.id);
    }
    after_scan(root, {}, changed, false);
    post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
    return;
  }
  bool was_error = false;
  {
    std::lock_guard lock(status_m_);
    was_error = root_errors_.erase(root.id) != 0;
  }
  if (was_error) post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
  if (stopping_ || !walked) return;
  if (!see_batch(root, batch, gen, changed)) failed = true;
  if (failed) return;
  // A walk that found nothing at all where this root had files is more often a
  // share that left its empty mount point behind than a folder emptied on
  // purpose: the rows wait, and the folder's row says it cannot be read.
  if (listed == 0) {
    if (const auto unseen = db_->unseen_assets(root.id, gen); unseen && !unseen->empty()) {
      {
        std::lock_guard lock(status_m_);
        root_errors_.insert(root.id);
      }
      post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
      return;
    }
  }
  keep_unlistable(root, gen);
  end_root_scan(root, gen, changed);
}

expected engine::walk_dir(const root_row& root, const std::string& dir, int depth, walk_kinds kinds,
                          std::int64_t gen, std::vector<index_db::seen_file>& batch,
                          std::vector<std::int64_t>& changed, bool& failed, std::uint64_t* listed) {
  const auto flush = [&] {
    if (!see_batch(root, batch, gen, changed)) failed = true;
  };
  // Live Photo / RAW+JPEG: one row per pair, on the still (docs/design/17 step 6).
  // The host's own pairing decides, per directory.
  std::map<std::string, std::vector<host::entry>> by_dir;
  const expected walked = host_.walk(dir, depth, [&](const host::entry& e) {
    if (stopping_) return false;
    if (listed) ++*listed;
    const std::string key = path_key(e.path);
    const int k = media_kind_of_name(e.path);
    // #355: audio only while the setting is on; off, it costs nothing past the name.
    if (housekeeping(key) || k == 0 || (k == 3 && !kinds.audio) || (k == 4 && !kinds.documents)) return true;
    by_dir[key_parent(key)].push_back(e);
    return true;
  });
  // A walk that failed part way (a share dropping) still listed what it
  // listed: those files are real, so they count. The failure comes back at
  // the end, and what the walk did not reach is not taken for gone.
  if (!walked && walked.error() == status::cancelled) return walked;
  if (stopping_) return err(status::cancelled);
  for (auto& [parent, files] : by_dir) {
    std::vector<std::string> names;
    names.reserve(files.size());
    for (const host::entry& e : files) {
      const std::size_t slash = e.path.find_last_of("/\\");
      names.push_back(slash == std::string::npos ? e.path : e.path.substr(slash + 1));
    }
    std::vector<std::uint32_t> partner(names.size(), UINT32_MAX), kind(names.size(), 0);
    if (host_.api()->pair_names) {
      std::vector<const char*> raw;
      for (const std::string& n : names) raw.push_back(n.c_str());
      (void)host_.api()->pair_names(host_.api()->host, raw.data(), static_cast<uint32_t>(raw.size()),
                                    partner.data(), kind.data());
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
      const int k = media_kind_of_name(names[i]);
      if (k == 3) {
        // #355: an audio file never pairs; its cover art is its picture.
        batch.push_back(index_db::seen_file{files[i].path, files[i].mtime, files[i].size, asset_kind::audio,
                                            files[i].cloud_only});
        if (batch.size() >= 512) flush();
        continue;
      }
      if (k == 4) {
        // #354: a document never pairs; its words are read by their own pass.
        batch.push_back(index_db::seen_file{files[i].path, files[i].mtime, files[i].size, asset_kind::document,
                                            files[i].cloud_only});
        if (batch.size() >= 512) flush();
        continue;
      }
      if (partner[i] != UINT32_MAX) {
        const int other = media_kind_of_name(names[partner[i]]);
        // Keep the still: drop a Live Photo's clip, and a RAW's JPEG twin's RAW.
        if (kind[i] == 2 && k == 2 && other == 1) continue;
        if (kind[i] == 1) {
          const std::string ext = extension_of(names[i]);
          const bool is_jpeg_like = ext == "jpg" || ext == "jpeg" || ext == "heic" || ext == "heif" || ext == "hif";
          if (!is_jpeg_like) continue;
        }
      }
      // An online-only file is listed (so it is counted, and fetched with the
      // opt-in) but no track reads it: reading it would download it.
      batch.push_back(index_db::seen_file{files[i].path, files[i].mtime, files[i].size,
                                          k == 2 ? asset_kind::video : asset_kind::photo, files[i].cloud_only});
      // #407: a Live Photo still keeps its movie, sampled onto the still's id.
      if (partner[i] != UINT32_MAX && kind[i] == 2 && k == 1 && media_kind_of_name(names[partner[i]]) == 2) {
        const host::entry& mov = files[partner[i]];
        index_db::seen_file& still = batch.back();
        still.motion = mov.path;
        still.motion_mtime = mov.mtime;
        still.motion_size = mov.size;
        still.motion_cloud = mov.cloud_only;
      }
      if (batch.size() >= 512) flush();
    }
  }
  return walked;
}

void engine::scan_dirs(const root_row& root, const std::map<std::string, std::uint32_t>& dirs) {
  {
    std::lock_guard lock(status_m_);
    active_root_ = root.path;
  }
  const std::int64_t gen = db_->next_generation();
  const walk_kinds kinds{audio_files_.load(), document_files_.load() && docs_level(root.docs) >= 1};
  const std::string root_key = path_key(root.path);
  std::vector<index_db::seen_file> batch;
  std::vector<std::int64_t> changed;
  std::vector<std::string> plain, trees;  // walked: their unseen rows are gone
  bool failed = false;
  bool root_checked = false;
  // Cut short (the root stopped answering, the index could not take a batch):
  // what was found is kept and indexed now, nothing is gone, and the root is
  // not marked as checked; the next walk does the rest.
  const auto partial = [&] {
    if (!failed) (void)see_batch(root, batch, gen, changed);
    after_scan(root, {}, changed, false);
  };
  for (const auto& [dir, flags] : dirs) {
    if (stopping_) return;
    if (failed) return partial();
    const std::string key = path_key(dir);
    if (key != root_key && !under(key, root_key)) continue;
    // A root that is only its own folder: what happens below it is not ours
    // (a name in it that changed is in the root's own listing, also reported).
    if (!root.recursive && key != root_key) continue;
    const bool deep = (flags & MV_ADDON_TREE_SUBTREE) != 0;
    const auto st = host_.stat(dir);
    if (!st) {
      // Gone, or the whole root is (a card pulled): only when the root still
      // answers is it gone, and everything that was under it with it.
      if (!root_checked) {
        const auto rs = host_.stat(root.path);
        if (!rs || !rs->is_directory) return partial();  // the backstop's walk says "unreadable"
        root_checked = true;
      }
      trees.push_back(dir);
      continue;
    }
    // A file: the name was reported because it might have been a folder; its
    // folder is reported (and walked) as well.
    if (!st->is_directory) continue;
    const int depth = deep && root.recursive ? 64 : 0;
    const expected walked = walk_dir(root, dir, depth, kinds, gen, batch, changed, failed);
    if (!walked) {
      if (walked.error() == status::cancelled) return;
      continue;  // not walked: nothing under it is taken for gone
    }
    (depth > 0 ? trees : plain).push_back(dir);
  }
  if (stopping_) return;
  if (failed || !see_batch(root, batch, gen, changed)) {
    failed = true;
    return partial();
  }
  if (!trees.empty()) keep_unlistable(root, gen, &trees);
  auto gone = db_->end_scan_dirs(root.id, gen, plain, trees);
  after_scan(root, gone ? *gone : std::vector<std::int64_t>{}, changed);
}

// The Photos library (issue #72): PhotoKit's enumeration in place of the
// folder walk. Live Photos and bursts are already one asset each there.
void engine::scan_photos(const root_row& root) {
  photos_root_ = root.id;
  const photos_access access = photos_ ? photos_->access() : photos_access::unsupported;
  const bool was_readable = photos_readable_.exchange(readable(access));
  if (!was_readable && readable(access)) pixel_stats_pending_ = true;  // #832: the library's photos may be measured again
  if (!readable(access)) {
    // Access off (or never granted): keep the rows, like an unreachable
    // drive, and leave the root out of the work until it comes back.
    if (was_readable) {
      std::lock_guard lock(work_m_);
      queue_.clear();
      queue_exhausted_ = false;
    }
    post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
    return;
  }
  // (Re)attached each scan: a no-op once observing, and the first scan after
  // access is granted starts it.
  photos_->observe([this] {
    photos_changed_ = true;
    control_cv_.notify_all();
  });
  if (!was_readable) {
    // Once per launch (and when access comes back): what was only in iCloud
    // may be on this Mac now. Each unavailable asset is asked whether it is
    // local now (a PhotoKit lookup, milliseconds; a still that is still in
    // iCloud answers without a decode), and only those that are go back to
    // pending. The rest keep their state and their stand-in rows (a clip's
    // poster): nothing is re-read or re-embedded for nothing. Not on every
    // change either, which would ask about every iCloud-only asset each time
    // a photo is favourited.
    std::vector<std::int64_t> again;
    for (const asset_row& a : db_->unavailable_assets(root.id)) {
      if (stopping_) return;
      if (photos_local(a)) again.push_back(a.id);
    }
    if (!again.empty() && db_->requeue_unavailable(again)) forget_vectors(again);
  } else if (!photos_new_.empty()) {
    // An asset that arrived this session only in iCloud (a photo taken on
    // the phone): when Photos then brings it down, its date and size stay
    // the same and the walk below would not re-queue it. Only these are
    // asked at each change, so the thousands of old iCloud-only assets cost
    // nothing (docs/plans/index-watcher.md).
    std::vector<std::int64_t> again;
    for (const asset_row& a : db_->unavailable_assets(root.id)) {
      if (stopping_) return;
      if (photos_new_.count(a.id) && photos_local(a)) again.push_back(a.id);
    }
    if (!again.empty() && db_->requeue_unavailable(again)) forget_vectors(again);
  }
  {
    std::lock_guard lock(status_m_);
    active_root_ = root.path;
  }
  const std::int64_t gen = db_->next_generation();
  std::vector<index_db::seen_file> batch;
  std::vector<std::int64_t> changed;
  bool failed = false;
  // The library's first walk adds everything; only later walks add news.
  photos_note_new_ = db_->assets_in_root(root.id) > 0;
  std::uint64_t listed = 0;  // what the enumeration saw
  // #832: what Photos says of each asset now (a favourite, an album), written
  // after the walk where it changed; the tag backfill writes new assets'.
  std::vector<std::pair<std::string, std::uint32_t>> flags_seen;
  const expected walked = photos_->enumerate([&](const photos_item& it) {
    if (stopping_ || failed) return false;
    ++listed;
    batch.push_back(index_db::seen_file{photos_key(it.id), it.mtime, it.size, it.kind});
    {
      std::lock_guard lock(photos_tags_m_);
      photos_tags_[batch.back().path] =
          photos_tag{it.has_location, it.lat, it.lon, it.created, it.width, it.height, it.name, it.flags};
    }
    flags_seen.emplace_back(batch.back().path, it.flags);
    if (batch.size() >= 512 && !see_batch(root, batch, gen, changed)) failed = true;
    return !failed;
  });
  if (stopping_) return;
  if (!walked || failed || !see_batch(root, batch, gen, changed)) {
    // Keep what is indexed, and index what the enumeration did find (as a
    // folder walk that failed part way does): nothing is gone.
    if (walked && !failed) failed = true;  // the last batch did not go in
    if (!walked && !failed) (void)see_batch(root, batch, gen, changed);
    after_scan(root, {}, changed, false);
    return;
  }
  // An enumeration that saw nothing where this library had assets is more
  // often a library that is not there (its drive unmounted, the System Photo
  // Library being switched) than one emptied on purpose: the rows wait, and
  // the library's row says it cannot be read, as a folder's does. Otherwise
  // every asset would be dropped, and embedded again when it came back.
  if (listed == 0) {
    if (const auto unseen = db_->unseen_assets(root.id, gen); unseen && !unseen->empty()) {
      {
        std::lock_guard lock(status_m_);
        root_errors_.insert(root.id);
      }
      after_scan(root, {}, changed, false);
      post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
      return;
    }
  }
  {
    std::lock_guard lock(status_m_);
    if (root_errors_.erase(root.id) != 0) post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(root.id));
  }
  // #832: a favourite or an album added in Photos changes no modification
  // date the walk would see; the flags are written where they moved. A
  // failure leaves the old flags until the next walk.
  (void)db_->update_photos_flags(flags_seen);
  end_root_scan(root, gen, changed);
}

bool engine::photos_local(const asset_row& a) const {
  if (!photos_) return false;
  const std::string_view id = photos_id(a.path);
  if (a.kind == asset_kind::video) return photos_->video_file(id).has_value();
  return photos_->still(id, kPhotosProbeEdge).has_value();
}

// #355: "audio_files" off. Every audio asset goes, as removing Sound from a
// folder drops its audio rows; a walk with the setting off would delete them
// too (end_scan), but not until the next one.
void engine::drop_audio() {
  auto gone = db_->remove_kind(asset_kind::audio);
  if (!gone || gone->empty()) return;
  {
    std::lock_guard lock(assets_m_);
    for (std::int64_t id : *gone) erase_asset_locked(id);
  }
  forget_vectors(*gone);
  refresh_counts();
  post(MV_ADDON_EVENT_AI_ROOTS);
  post(MV_ADDON_EVENT_AI_STATUS);
}

// #354: "document_files" off. Every document goes with its passages (their
// text) at once, as drop_audio does for audio files.
void engine::drop_documents() {
  auto gone = db_->remove_kind(asset_kind::document);
  if (!gone || gone->empty()) return;
  {
    std::lock_guard lock(assets_m_);
    for (std::int64_t id : *gone) erase_asset_locked(id);
  }
  forget_vectors(*gone);
  text_counts_due_ = true;
  refresh_counts();
  post(MV_ADDON_EVENT_AI_ROOTS);
  post(MV_ADDON_EVENT_AI_STATUS);
}

std::uint32_t engine::docs_level(std::uint32_t root_docs) const noexcept {
  return root_docs == MV_AI_DOCS_DEFAULT ? doc_index_.load() : root_docs - 1;
}

track_filter engine::docs_filter(std::uint32_t media, std::int64_t skip, const std::vector<std::int64_t>& held) const {
  track_filter f{false, 0, media, skip, held};
  f.docs_min = 1;
  f.default_docs = doc_index_.load();
  return f;
}

track_filter engine::pages_filter(std::uint32_t media, std::int64_t skip, const std::vector<std::int64_t>& held) const {
  track_filter f = docs_filter(media, skip, held);
  f.docs_min = 2;
  return f;
}

// #354 D2: documents now below Words and pages lose their page pictures; the
// matrix holds nothing else of a document, so they leave it whole.
void engine::drop_pages() {
  auto gone = db_->drop_pages(doc_index_.load());
  if (!gone || gone->empty()) return;
  store_.remove_assets(*gone);
  text_counts_due_ = true;
  refresh_counts();
  post(MV_ADDON_EVENT_AI_STATUS);
}

void engine::forget_vectors(const std::vector<std::int64_t>& ids) {
  if (ids.empty()) return;
  store_.remove_assets(ids);
  sounds_.remove_assets(ids);
  meanings_.remove_assets(ids);
  {
    // Their People pass too: an unavailable asset was marked scanned so the
    // faces track would not ask for it again, and now there is something to scan.
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (std::int64_t id : ids) {
        (void)faces_->forget_asset(id);
        faces_scanned_.erase(id);
      }
    }
  }
  const std::set<std::int64_t> drop(ids.begin(), ids.end());
  {
    std::lock_guard lock(speech_m_);
    speech_rows_.erase(std::remove_if(speech_rows_.begin(), speech_rows_.end(),
                                      [&](const speech_row& r) { return drop.count(r.asset) != 0; }),
                       speech_rows_.end());
    forget_speech_locked(&drop);
    cue_rows_.erase(std::remove_if(cue_rows_.begin(), cue_rows_.end(),
                                   [&](const cue_row& r) { return drop.count(r.asset) != 0; }),
                    cue_rows_.end());
  }
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  work_cv_.notify_all();
}

// A folder refused to the walk is skipped, and the walk is complete without
// it, but its files are not gone (a share remounted as another user refuses
// folders it used to show; their embeddings took hours). Before the rows a
// walk did not see are deleted, each one's folder is asked: the nearest folder
// that still exists must list. Only unseen rows cost anything here, and only
// one listing per folder. `trees`: a walk of only these folders, deep; without
// it, of the whole root. Either way the folders it started from have listed.
void engine::keep_unlistable(const root_row& root, std::int64_t gen, const std::vector<std::string>* trees) {
  auto unseen = db_->unseen_assets(root.id, gen, trees);
  if (!unseen || unseen->empty()) return;
  std::map<std::string, bool> readable;  // folder -> can a listing of it be believed
  if (trees) {
    for (const std::string& t : *trees) readable[t] = true;
  } else {
    readable[root.path] = true;
  }
  const auto can_read = [&](const std::string& start) {
    if (const auto it = readable.find(start); it != readable.end()) return it->second;
    std::string dir = start;
    bool ok = false;
    for (;;) {
      if (const auto known = readable.find(dir); known != readable.end()) {
        ok = known->second;
        break;
      }
      // A file where the folder was says the folder is gone, as no name at all does.
      if (const auto st = host_.stat(dir); st && st->is_directory) {
        ok = static_cast<bool>(host_.walk(dir, 0, [](const host::entry&) { return true; }));
        readable.emplace(dir, ok);
        break;
      }
      const std::size_t slash = dir.find_last_of("/\\");
      if (dir.size() <= root.path.size() || slash == std::string::npos) break;  // not even the root answers
      dir.resize(slash);
    }
    readable.emplace(start, ok);
    return ok;
  };
  std::vector<std::int64_t> keep;
  for (const auto& [id, path] : *unseen) {
    if (stopping_) return;
    const std::size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos && !can_read(path.substr(0, slash))) keep.push_back(id);
  }
  if (!keep.empty()) (void)db_->mark_seen(keep, gen);
}

void engine::end_root_scan(const root_row& root, std::int64_t gen, const std::vector<std::int64_t>& changed) {
  auto gone = db_->end_scan(root.id, gen);
  after_scan(root, gone ? *gone : std::vector<std::int64_t>{}, changed);
}

void engine::after_scan(const root_row& root, const std::vector<std::int64_t>& gone,
                        const std::vector<std::int64_t>& changed, bool walked_whole) {
  if (!gone.empty()) {
    std::lock_guard lock(assets_m_);
    for (std::int64_t id : gone) erase_asset_locked(id);
    store_.remove_assets(gone);
    sounds_.remove_assets(gone);
    meanings_.remove_assets(gone);
  }
  if (!gone.empty()) {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (std::int64_t id : gone) {
        (void)faces_->forget_asset(id);
        faces_scanned_.erase(id);
      }
    }
  }
  if (!gone.empty() || !changed.empty()) {
    std::set<std::int64_t> drop(changed.begin(), changed.end());
    drop.insert(gone.begin(), gone.end());
    std::lock_guard lock(speech_m_);
    speech_rows_.erase(std::remove_if(speech_rows_.begin(), speech_rows_.end(),
                                      [&](const speech_row& r) { return drop.count(r.asset) != 0; }),
                       speech_rows_.end());
    forget_speech_locked(&drop);
    cue_rows_.erase(std::remove_if(cue_rows_.begin(), cue_rows_.end(),
                                   [&](const cue_row& r) { return drop.count(r.asset) != 0; }),
                    cue_rows_.end());
  }
  store_.remove_assets(changed);
  sounds_.remove_assets(changed);
  meanings_.remove_assets(changed);
  for (std::int64_t id : changed) {
    std::lock_guard lock(models_m_);
    if (faces_) {
      (void)faces_->forget_asset(id);
      faces_scanned_.erase(id);
    }
  }
  if (walked_whole) (void)db_->touch_root(root.id, unix_now());
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  {
    std::lock_guard lock(status_m_);
    active_root_.clear();
  }
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_ROOTS);
}

// ---- pixels and files: a file or a Photos library asset -----------------------------------------

result<rgb_frame> engine::still_of(const std::string& path, std::uint32_t edge) const {
  if (!is_photos_key(path)) return host_.decode_still(path, edge);
  if (!photos_) return err(status::unsupported_format);
  return photos_->still(photos_id(path), edge);
}

result<std::string> engine::file_of(const std::string& path) const {
  if (!is_photos_key(path)) return path;
  if (!photos_) return err(status::unsupported_format);
  {
    // A clip the iCloud fetch downloaded: its file, until every track is done.
    std::lock_guard lock(fetch_m_);
    for (const fetched_clip& f : fetched_) {
      if (f.key == path) return f.file;
    }
  }
  return photos_->video_file(photos_id(path));
}

result<rgb_frame> engine::frame_of(const std::string& path, std::int64_t pts_ms, std::uint32_t edge) const {
  if (pts_ms < 0) return still_of(path, edge);
  auto file = file_of(path);
  if (!file) {
    // An iCloud-only clip: its poster is what was indexed.
    if (is_photos_key(path) && file.error() == status::io) return still_of(path, edge);
    return err(file.error());
  }
  return host_.video_frame(*file, pts_ms, edge);
}

// ---- the iCloud fetch (2026-10-05) -------------------------------------------------------
//
// The opt-in "Download iCloud videos to index them" (docs/design/17 "Photos
// library source"; docs/design/12 2026-10-05). A clip only iCloud has was
// indexed by its poster alone. With the option on, this thread downloads such
// clips a couple ahead of the workers (kFetchAhead) into <data>/cache/icloud,
// puts each back to pending at the front of the queue (claim), and deletes the
// file once pictures, sound, speech and People are done with it. Only on
// power, on an unmetered network, with 10 GB free, and never while paused.
// A file left by a crash is deleted at the next start; its clip, still
// pending, is found unavailable again and fetched again.

std::vector<std::int64_t> engine::fetched_ids() const {
  std::lock_guard lock(fetch_m_);
  std::vector<std::int64_t> ids;
  ids.reserve(fetched_.size());
  for (const fetched_clip& f : fetched_) ids.push_back(f.id);
  return ids;
}

mv_ai_icloud_fetch engine::fetch_gate() const {
  {
    std::lock_guard lock(settings_m_);
    if (!settings_.icloud_videos) return MV_AI_ICLOUD_OFF;
  }
  if (!photos_ || photos_root_ == 0 || !photos_readable_) return MV_AI_ICLOUD_OFF;
  if (paused_ || index_full_ || clearing_ || transferring_) return MV_AI_ICLOUD_PAUSED;
  if (power_state().on_battery) return MV_AI_ICLOUD_WAIT_POWER;
  if (!photos_->network_unmetered()) return MV_AI_ICLOUD_WAIT_NETWORK;
  std::error_code ec;
  const auto space = std::filesystem::space(fs_path(data_dir_), ec);
  if (!ec && space.available < kFetchMinFreeBytes) return MV_AI_ICLOUD_LOW_DISK;
  return MV_AI_ICLOUD_DOWNLOADING;
}

bool engine::fetch_wanted(std::int64_t asset) {
  {
    std::lock_guard lock(work_m_);
    if (in_flight_.count(asset)) return true;
  }
  {
    // Deleted in Photos, or the library removed, since it was fetched.
    std::lock_guard lock(assets_m_);
    if (!assets_.count(asset)) return false;
  }
  std::string spec, sound_spec, speech_spec;
  bool faces_on = false;
  {
    std::lock_guard lock(models_m_);
    spec = build_.meta.spec_key;
    if (sound_.model) sound_spec = sound_.spec_key;
    if (speech_.model) speech_spec = speech_.spec_key;
    faces_on = faces_ != nullptr;
    if (faces_on && !faces_scanned_.count(asset)) return true;
  }
  const std::uint32_t media = default_media();
  const std::int64_t skip = skip_root();
  const std::int64_t ids[] = {asset};
  const auto wants = [&](const std::string& track_spec, const track_filter& f, const std::string& after = {}) {
    return !track_spec.empty() && !db_->pending_among(track_spec, ids, kMaxTries, f, after).empty();
  };
  // No picture tower yet (a model load): keep the file for when it comes.
  if (spec.empty()) return true;
  return wants(spec, track_filter{true, MV_AI_MEDIA_PICTURES, media, skip, {}}) ||
         wants(sound_spec, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, {}}) ||
         wants(speech_spec, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, {}}) ||
         wants(host_.has_cues() ? std::string(kCueSpec) : std::string(),
               track_filter{false, MV_AI_MEDIA_BOTH, media, skip, {}}) ||
         wants(text_spec(), track_filter{true, 0, media, skip, {}}) ||
         wants(text_moments_spec(), track_filter{false, MV_AI_MEDIA_PICTURES, media, skip, {}}, spec);
}

void engine::fetch_reap(bool all) {
  std::vector<std::int64_t> done;
  for (std::int64_t id : fetched_ids()) {
    if (all || !fetch_wanted(id)) done.push_back(id);
  }
  if (done.empty()) return;
  std::vector<std::string> files;
  std::vector<fetched_clip> given_back;
  {
    std::lock_guard lock(fetch_m_);
    for (auto it = fetched_.begin(); it != fetched_.end();) {
      if (std::find(done.begin(), done.end(), it->id) != done.end()) {
        if (it->in_place) {
          given_back.push_back(std::move(*it));
        } else {
          files.push_back(std::move(it->file));
        }
        it = fetched_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const std::string& f : files) {
    std::error_code ec;
    std::filesystem::remove(fs_path(f), ec);
  }
  if (given_back.empty()) return;
  // Online-only again, as the user left it; marked so no track reads it.
  for (const fetched_clip& c : given_back) {
    if (cloud_) (void)cloud_->dehydrate(c.file);
    (void)db_->set_cloud(c.id, true);
    std::lock_guard lock(assets_m_);
    if (auto it = assets_.find(c.id); it != assets_.end()) it->second.cloud = true;
  }
  note_hydrated();
}

// ---- cloud files (2026-10-05) ---------------------------------------------------------
//
// The opt-in "cloud_files" (docs/plans/document-search.md slice 0): a file
// OneDrive or iCloud Drive keeps online-only in an indexed folder is listed
// but never read. With the option on, the fetch thread brings one down in
// place (at most kFetchAhead on disk, counting iCloud clips), clears its mark
// so every track takes it first (claim, fetched_ids), and fetch_reap makes it
// online-only again once no track wants it. Only on power, on an unmetered
// network, with the floor of free space plus the file, and never while paused.

mv_ai_icloud_fetch engine::cloud_gate() const {
  {
    std::lock_guard lock(settings_m_);
    if (!settings_.cloud_files) return MV_AI_ICLOUD_OFF;
  }
  if (!cloud_) return MV_AI_ICLOUD_OFF;
  if (paused_ || index_full_ || clearing_ || transferring_) return MV_AI_ICLOUD_PAUSED;
  if (power_state().on_battery) return MV_AI_ICLOUD_WAIT_POWER;
  if (!cloud_->network_unmetered()) return MV_AI_ICLOUD_WAIT_NETWORK;
  return MV_AI_ICLOUD_DOWNLOADING;
}

void engine::note_hydrated() const {
  std::string ids;
  {
    std::lock_guard lock(fetch_m_);
    for (const fetched_clip& f : fetched_) {
      if (f.in_place) ids += std::to_string(f.id) + "\n";  // row ids only, never a path (rule 6)
    }
  }
  const std::string dir = join(data_dir_, "cache");
  const std::string file = join(dir, "cloud-fetched");
  std::error_code ec;
  if (ids.empty()) {
    std::filesystem::remove(fs_path(file), ec);
    return;
  }
  std::filesystem::create_directories(fs_path(dir), ec);
  const std::string tmp = file + ".tmp";
  {
    std::ofstream out(fs_path(tmp), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << ids;
  }
  std::filesystem::rename(fs_path(tmp), fs_path(file), ec);
}

void engine::give_back_crashed() {
  const std::string file = join(join(data_dir_, "cache"), "cloud-fetched");
  std::ifstream in(fs_path(file), std::ios::binary);
  if (!in) return;
  std::string line;
  while (std::getline(in, line)) {
    char* end = nullptr;
    const long long id = std::strtoll(line.c_str(), &end, 10);
    if (end == line.c_str() || id <= 0) continue;
    auto a = db_->asset_by_id(id);
    if (!a) continue;
    if (cloud_) (void)cloud_->dehydrate(a->path);
    // Marked again: a half-indexed file is fetched again, a done one is left.
    (void)db_->set_cloud(id, true);
    std::lock_guard lock(assets_m_);
    if (auto it = assets_.find(id); it != assets_.end()) it->second.cloud = true;
  }
  in.close();
  std::error_code ec;
  std::filesystem::remove(fs_path(file), ec);
}

bool engine::fetch_cloud_one(std::vector<asset_row>& candidates, std::size_t& next) {
  const auto fetched_already = [&](std::int64_t id) {
    std::lock_guard lock(fetch_m_);
    return std::any_of(fetched_.begin(), fetched_.end(), [&](const fetched_clip& f) { return f.id == id; });
  };
  std::optional<asset_row> pick;
  for (int pass = 0; pass < 2 && !pick; ++pass) {
    while (next < candidates.size()) {
      const asset_row& a = candidates[next++];
      if (!cloud_skip_.count(a.id) && !fetched_already(a.id) && !held(a.root_id)) {
        pick = a;
        break;
      }
    }
    if (!pick) {
      const std::vector<std::int64_t> skip(cloud_skip_.begin(), cloud_skip_.end());
      candidates = db_->cloud_assets(64, skip);
      next = 0;
      if (candidates.empty()) break;
    }
  }
  if (!pick) {
    cloud_state_ = db_->cloud_count() == 0 ? MV_AI_ICLOUD_DONE : MV_AI_ICLOUD_RETRY_LATER;
    return false;
  }
  {
    // The provider puts the bytes on the file's own drive.
    std::error_code ec;
    const auto space = std::filesystem::space(fs_path(pick->path).parent_path(), ec);
    if (!ec && space.available < kFetchMinFreeBytes + pick->size) {
      cloud_state_ = MV_AI_ICLOUD_LOW_DISK;
      return false;
    }
  }
  cloud_state_ = MV_AI_ICLOUD_DOWNLOADING;
  cloud_progress_ = 0;
  {
    // Noted before the download: a crash part-way still gives it back.
    std::lock_guard lock(fetch_m_);
    fetched_.push_back(fetched_clip{pick->id, pick->path, pick->path, true});
  }
  note_hydrated();
  const expected got = cloud_->hydrate(pick->path, [this](double p) {
    cloud_progress_ = static_cast<float>(p);
    return !stopping_ && cloud_gate() == MV_AI_ICLOUD_DOWNLOADING;
  });
  cloud_progress_ = 0;
  if (!got || !db_->set_cloud(pick->id, false)) {
    {
      std::lock_guard lock(fetch_m_);
      fetched_.erase(std::remove_if(fetched_.begin(), fetched_.end(),
                                    [&](const fetched_clip& f) { return f.id == pick->id; }),
                     fetched_.end());
    }
    note_hydrated();
    // Whatever arrived goes back; a refusal is not asked again this run.
    (void)cloud_->dehydrate(pick->path);
    if (got || got.error() != status::cancelled) cloud_skip_.insert(pick->id);
    return false;
  }
  {
    std::lock_guard lock(assets_m_);
    if (auto it = assets_.find(pick->id); it != assets_.end()) it->second.cloud = false;
  }
  ++cloud_fetched_count_;
  {
    // The queue is rebuilt with it first (claim takes fetched_ids first).
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  work_cv_.notify_all();
  return true;
}

void engine::fetch_loop() {
  if (options_.background_threads) platform::enter_background();
  const std::string dir = join(join(data_dir_, "cache"), "icloud");
  {
    std::error_code ec;
    std::filesystem::remove_all(fs_path(dir), ec);  // a crash's leftovers
  }
  give_back_crashed();
  std::vector<asset_row> candidates, cloud_candidates;
  std::size_t next = 0, cloud_next = 0;
  while (!stopping_) {
    fetch_reap(false);
    mv_ai_icloud_fetch gate = fetch_gate();
    const std::int64_t root = photos_root_.load();
    std::size_t on_disk = 0;
    {
      std::lock_guard lock(fetch_m_);
      on_disk = fetched_.size();
    }
    // Left: the clips still only indexed by their poster, plus those on disk
    // and not yet done (they are pending again, no longer unavailable).
    icloud_left_ = gate == MV_AI_ICLOUD_OFF || root == 0 ? 0 : db_->unavailable_video_count(root) + on_disk;
    bool fetched_one = false;
    if (gate == MV_AI_ICLOUD_DOWNLOADING) {
      if (on_disk >= kFetchAhead || !models_ready_ || loading_) {
        gate = MV_AI_ICLOUD_WAIT_INDEXER;
      } else {
        // The next clip: newest first, skipping those iCloud did not answer for.
        std::optional<asset_row> pick;
        for (int pass = 0; pass < 2 && !pick; ++pass) {
          while (next < candidates.size()) {
            const asset_row& a = candidates[next++];
            if (!fetch_skip_.count(a.id) && !held(a.root_id)) {
              pick = a;
              break;
            }
          }
          if (!pick) {
            candidates = db_->unavailable_videos(root, 64 + fetch_skip_.size());
            next = 0;
            if (candidates.empty()) break;
          }
        }
        if (!pick) {
          gate = icloud_left_ == 0 ? MV_AI_ICLOUD_DONE : MV_AI_ICLOUD_RETRY_LATER;
        } else {
          fetch_state_ = MV_AI_ICLOUD_DOWNLOADING;
          fetch_progress_ = 0;
          {
            std::error_code ec;
            std::filesystem::create_directories(fs_path(dir), ec);
          }
          // The file is named by the index's row id, never the asset's
          // identifier (rule 6: identifiers are paths).
          auto file = photos_->fetch_video(photos_id(pick->path), join(dir, std::to_string(pick->id)),
                                           [this](double p) {
                                             fetch_progress_ = static_cast<float>(p);
                                             return !stopping_ && fetch_gate() == MV_AI_ICLOUD_DOWNLOADING;
                                           });
          fetch_progress_ = 0;
          if (file) {
            {
              std::lock_guard lock(fetch_m_);
              fetched_.push_back(fetched_clip{pick->id, pick->path, *file});
            }
            const std::int64_t ids[] = {pick->id};
            if (db_->requeue_unavailable(ids)) {
              ++fetched_count_;
              fetched_one = true;
              // Its poster row goes; the queue is rebuilt with it first.
              forget_vectors(std::vector<std::int64_t>(std::begin(ids), std::end(ids)));
            } else {
              fetch_skip_.insert(pick->id);
              std::string drop;
              {
                std::lock_guard lock(fetch_m_);
                drop = std::move(fetched_.back().file);
                fetched_.pop_back();
              }
              std::error_code ec;
              std::filesystem::remove(fs_path(drop), ec);
            }
          } else if (file.error() == status::permission_denied) {
            photos_readable_ = false;
          } else if (file.error() != status::cancelled) {
            // Gone, not a clip, or iCloud would not answer: not again this run.
            fetch_skip_.insert(pick->id);
          }
          gate = fetch_gate();
          if (gate == MV_AI_ICLOUD_DOWNLOADING) {
            std::lock_guard lock(fetch_m_);
            if (fetched_.size() >= kFetchAhead) gate = MV_AI_ICLOUD_WAIT_INDEXER;
          }
        }
      }
    }
    fetch_state_ = gate;
    // Cloud files: the same thread, the same files-on-disk limit.
    bool cloud_one = false;
    mv_ai_icloud_fetch cloud = cloud_gate();
    if (cloud == MV_AI_ICLOUD_DOWNLOADING) {
      std::size_t held = 0;
      {
        std::lock_guard lock(fetch_m_);
        held = fetched_.size();
      }
      if (held >= kFetchAhead || !models_ready_ || loading_) {
        cloud_state_ = MV_AI_ICLOUD_WAIT_INDEXER;
      } else {
        cloud_one = fetch_cloud_one(cloud_candidates, cloud_next);
        if (cloud_one) cloud_state_ = MV_AI_ICLOUD_DOWNLOADING;
      }
    } else {
      cloud_state_ = cloud;
    }
    if (fetched_one || cloud_one) continue;  // the next one at once, while this one indexes
    std::unique_lock lock(fetch_m_);
    // With both options off and nothing on disk there is nothing to watch:
    // sleep until a setting changes (set_setting wakes it), not once a second
    // (idle cost; Windows runs this thread for OneDrive since 2026-10-05).
    bool quiet = fetched_.empty();
    {
      std::lock_guard sl(settings_m_);
      quiet = quiet && !settings_.icloud_videos && !settings_.cloud_files;
    }
    fetch_cv_.wait_for(lock, std::chrono::milliseconds(quiet ? 30000 : 1000),
                       [this] { return stopping_.load() || fetch_wake_.exchange(false); });
  }
  fetch_reap(true);
  fetch_state_ = MV_AI_ICLOUD_OFF;
}

// ---- workers --------------------------------------------------------------------------------

mv_ai_yield engine::yield_reason() const {
  if (host_.should_yield()) return MV_AI_YIELD_VIEWER;
  int threshold;
  {
    std::lock_guard lock(settings_m_);
    threshold = settings_.battery_percent;
  }
  const platform::power p = power_state();
  if (!p.on_battery) {
    // Back on AC: "Index anyway" was for that spell on battery only.
    battery_override_ = false;
    return MV_AI_YIELD_NONE;
  }
  if (p.percent < threshold && !battery_override_) return MV_AI_YIELD_BATTERY;
  return MV_AI_YIELD_NONE;
}

platform::power engine::power_state() const {
  return deps_.power ? deps_.power() : platform::power_state();
}

namespace {
thread_local int g_busy_depth = 0;
}

bool engine::wait_turn(bool needs_models) {
  while (!stopping_) {
    if (clearing_ || transferring_) {
      // A worker inside a job parks here and stops counting as busy, so Clear
      // need not wait for a job that is itself waiting for Clear. It stays
      // parked until the wipe is over (the rows it would write to are going),
      // then gives the job up: its assets may be gone.
      std::unique_lock lock(work_m_);
      const bool abandon = g_busy_depth > 0;
      if (abandon) {
        if (busy_workers_ > 0) --busy_workers_;
        g_busy_depth = 0;
        work_cv_.notify_all();
      }
      while (!stopping_ && (clearing_ || transferring_)) {
        work_cv_.wait_for(lock, std::chrono::milliseconds(200));
      }
      if (stopping_ || abandon) return false;  // the worker thread stays
      continue;
    }
    const bool models_wait = needs_models && (!models_ready_ || loading_ || upgrading());
    if (models_wait || paused_ || index_full_) {
      std::unique_lock lock(work_m_);
      work_cv_.wait_for(lock, std::chrono::milliseconds(200));
      continue;
    }
    const mv_ai_yield y = yield_reason();
    yield_now_ = y;
    if (y == MV_AI_YIELD_NONE) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return false;
}

std::uint32_t engine::default_media() const {
  std::uint32_t v;
  {
    std::lock_guard lock(settings_m_);
    v = settings_.video_index;
  }
  if (v != MV_AI_MEDIA_DEFAULT) return v;
  // Unset: pictures, and sound too once the ai-audio piece is installed
  // (installing it is the choice to index what clips sound like) unless the
  // tier leaves sound off until asked (#482: Intel, where CLAP costs most).
  if (quiet_sounds_) return MV_AI_MEDIA_PICTURES;
  std::lock_guard lock(pieces_m_);
  return pieces_.sound_ready ? MV_AI_MEDIA_BOTH : MV_AI_MEDIA_PICTURES;
}

bool engine::claim(std::vector<work_item>& out, track& t, bool models_ok) {
  out.clear();
  t = track::picture;
  if (!models_ok) {
    // #354: while the towers load (or move to an accelerator, minutes on a
    // Mac's Neural Engine) only the document pass runs: it reads words and
    // needs no model. Taken straight from the index, past the shared queue,
    // which keeps its order for when the towers are in.
    // D3: so does the meaning pass, whose text model is its own and on CPU,
    // and (D4) the scanned pages' pass, which needs the OS reader alone.
    if (!document_files_.load()) return false;
    const track_filter f = docs_filter(default_media(), skip_root(), held_list());
    std::vector<work_item> docs = db_->pending(kDocTextSpec, 8, kMaxTries, f);
    track which = track::docs;
    if (docs.empty()) {
      // #354 D4: a document's scanned pages, then (D3) its meaning, which
      // waits for them (meaning_after).
      const std::string scans_spec = scan_spec();
      if (!scans_spec.empty()) docs = db_->pending(scans_spec, 8, kMaxTries, f, kDocTextSpec);
      which = track::scan;
      if (docs.empty()) {
        std::string meaning_spec;
        {
          std::lock_guard ml(models_m_);
          if (docs_.model) meaning_spec = docs_.spec_key;
        }
        if (meaning_spec.empty()) return false;
        docs = db_->pending(meaning_spec, 8, kMaxTries, f, meaning_after());
        which = track::meaning;
      }
    }
    std::lock_guard lock(work_m_);
    for (const work_item& w : docs) {
      if (in_flight_.count(w.asset.id)) continue;
      in_flight_.insert(w.asset.id);
      out.push_back(w);
      t = which;
      ++busy_workers_;
      return true;
    }
    return false;
  }
  std::string spec, sound_spec, speech_spec;
  bool faces_on = false;
  const std::uint32_t media = default_media();
  {
    std::lock_guard lock(models_m_);
    spec = build_.meta.spec_key;
    faces_on = faces_ != nullptr;
    if (sound_.model) sound_spec = sound_.spec_key;
    if (speech_.model) speech_spec = speech_.spec_key;
  }
  if (spec.empty()) return false;
  // #406: cues need the host's read_cues (an older host has none).
  const std::string cue_spec = host_.has_cues() ? std::string(kCueSpec) : std::string();
  // #403: text in photos, while the OS can read it and the setting is on, and
  // on the moments a clip's picture pass kept, once it has.
  const std::string ocr_spec = text_spec();
  const std::string moments_spec = text_moments_spec();
  // #354: documents while they are shown.
  const std::string docs_spec = document_files_.load() ? std::string(kDocTextSpec) : std::string();
  // #354 D2: their page pictures, once their words are read (pending's
  // `after`), at Words and pages.
  const std::string pages_spec = document_files_.load() ? doc_page_spec(spec) : std::string();
  // #354 D3: their passages' meaning, once their words (and scanned pages,
  // D4) are read, with ai-docs.
  std::string meaning_spec;
  if (document_files_.load()) {
    std::lock_guard ml(models_m_);
    if (docs_.model) meaning_spec = docs_.spec_key;
  }
  // #354 D4: their scanned pages, once their words are read, by the OS reader.
  const std::string scans_spec = scan_spec();
  std::lock_guard lock(work_m_);
  {
    // A folder opened (note_folder_opened): it goes first from now on.
    std::lock_guard pl(prefer_m_);
    if (prefer_due_) {
      prefer_due_ = false;
      prefer_dir_key_ = std::move(prefer_next_);
      prefer_next_.clear();
      queue_.clear();  // re-ordered below
      queue_exhausted_ = false;
    }
  }
  if (queue_.empty() && !queue_exhausted_) {
    // Pictures first (fast, and what most searches need), then what clips
    // sound like, then what is said in them, then the People pass.
    const auto take = [&](const std::string& track_spec, track which, const track_filter& f,
                          const std::string& after = {}, std::size_t limit = 256) {
      if (!queue_.empty() || track_spec.empty()) return;
      for (work_item& w : db_->pending(track_spec, limit, kMaxTries, f, after)) {
        if (!in_flight_.count(w.asset.id)) queue_.push_back(job{std::move(w), which});
      }
    };
    const std::int64_t skip = skip_root();
    const std::vector<std::int64_t> held_now = held_list();
    {
      // Clips the iCloud fetch downloaded go first: their files wait on disk
      // until every track is done with them (fetch_reap).
      const std::vector<std::int64_t> fetched = fetched_ids();
      if (!fetched.empty()) {
        const auto among = [&](const std::string& track_spec, track which, const track_filter& f,
                               const std::string& after = {}) {
          if (track_spec.empty()) return;
          for (work_item& w : db_->pending_among(track_spec, fetched, kMaxTries, f, after)) {
            if (!in_flight_.count(w.asset.id)) queue_.push_back(job{std::move(w), which});
          }
        };
        among(spec, track::picture, track_filter{true, MV_AI_MEDIA_PICTURES, media, skip, held_now});
        among(cue_spec, track::cues, track_filter{false, MV_AI_MEDIA_BOTH, media, skip, held_now});
        among(ocr_spec, track::text, track_filter{true, 0, media, skip, held_now});
        among(moments_spec, track::text, track_filter{false, MV_AI_MEDIA_PICTURES, media, skip, held_now}, spec);
        among(docs_spec, track::docs, docs_filter(media, skip, held_now));
        among(sound_spec, track::sound, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, held_now});
        among(speech_spec, track::speech, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, held_now});
        if (queue_.empty() && faces_on) {
          std::lock_guard ml(models_m_);
          std::lock_guard al(assets_m_);
          for (std::int64_t id : fetched) {
            const auto it = assets_.find(id);
            if (it == assets_.end() || faces_scanned_.count(id) || in_flight_.count(id)) continue;
            if (it->second.kind == asset_kind::audio || it->second.kind == asset_kind::document) continue;
            if (std::find(held_now.begin(), held_now.end(), it->second.root) != held_now.end()) continue;
            work_item w;
            w.asset.id = id;
            w.asset.path = it->second.path;
            w.asset.kind = it->second.kind;
            w.asset.root_id = it->second.root;
            queue_.push_back(job{std::move(w), track::faces});
          }
        }
      }
    }
    take(spec, track::picture, track_filter{true, MV_AI_MEDIA_PICTURES, media, skip, held_now});
    // #354: documents' words after the pictures: cheap, and what a search for
    // a document needs first.
    take(docs_spec, track::docs, docs_filter(media, skip, held_now));
    take(pages_spec, track::pages, pages_filter(media, skip, held_now), kDocTextSpec);
    take(meaning_spec, track::meaning, docs_filter(media, skip, held_now), meaning_after());
    // #406: a clip's own text, after its pictures (they never wait on it).
    take(cue_spec, track::cues, track_filter{false, MV_AI_MEDIA_BOTH, media, skip, held_now});
    // #403: the text in photos, after their pictures and the clips' own text.
    take(ocr_spec, track::text, track_filter{true, 0, media, skip, held_now});
    take(moments_spec, track::text, track_filter{false, MV_AI_MEDIA_PICTURES, media, skip, held_now}, spec);
    take(sound_spec, track::sound, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, held_now});
    take(speech_spec, track::speech, track_filter{false, MV_AI_MEDIA_SOUND, media, skip, held_now});
    if (queue_.empty() && faces_on) {
      std::lock_guard ml(models_m_);
      std::lock_guard al(assets_m_);
      const std::int64_t skip_faces = skip_root();
      for (const auto& [id, m] : assets_) {
        if (faces_scanned_.count(id) || in_flight_.count(id)) continue;
        if (m.kind == asset_kind::audio) continue;  // #355: cover art holds no People
        if (m.kind == asset_kind::document) continue;  // #354: People are not looked for in a document's pages
        if (skip_faces != 0 && m.root == skip_faces) continue;
        if (std::find(held_now.begin(), held_now.end(), m.root) != held_now.end()) continue;
        if (m.cloud) continue;  // online-only: the fetch brings it down first
        work_item w;
        w.asset.id = id;
        w.asset.path = m.path;
        w.asset.kind = m.kind;
        w.asset.root_id = m.root;
        queue_.push_back(job{std::move(w), track::faces});
        if (queue_.size() >= 64) break;
      }
    }
    // #354 D4: scanned pages last of all, one document at a time: each claim
    // reads a few of its pages and returns (process_scan), and with nothing
    // else queued the next claim looks at every other pass first. A 100-page
    // scan never stands in front of a photo for more than one chunk.
    take(scans_spec, track::scan, docs_filter(media, skip, held_now), kDocTextSpec, 1);
    if (queue_.empty()) {
      queue_exhausted_ = true;
      return false;
    }
    // The folder on screen first (docs/design/17: searchable as results commit).
    if (!prefer_dir_key_.empty()) {
      std::lock_guard al(assets_m_);
      std::stable_partition(queue_.begin(), queue_.end(), [&](const job& j) {
        auto it = assets_.find(j.w.asset.id);
        return it != assets_.end() &&
               (it->second.dir_key == prefer_dir_key_ || under(it->second.dir_key, prefer_dir_key_));
      });
    }
  }
  if (queue_.empty()) return false;
  t = queue_.front().t;
  // An audio file's picture is a still (its cover art, #355): it batches with photos.
  const bool photo = queue_.front().w.asset.kind != asset_kind::video;
  const std::size_t batch = photo && (t == track::picture || t == track::faces || t == track::text) ? kPhotoBatch : 1;
  while (!queue_.empty() && out.size() < batch) {
    const job& j = queue_.front();
    if ((j.w.asset.kind != asset_kind::video) != photo || j.t != t) break;
    if (in_flight_.count(j.w.asset.id)) {  // another track of this asset is running
      queue_.pop_front();
      continue;
    }
    in_flight_.insert(j.w.asset.id);
    out.push_back(j.w);
    queue_.pop_front();
  }
  if (out.empty()) return false;
  ++busy_workers_;
  return true;
}

void engine::worker_loop(unsigned) {
  if (options_.background_threads) platform::enter_background();
  while (!stopping_) {
    // The models' wait applies to every pass but the documents' words and meaning (#354).
    if (!wait_turn(false)) break;
    const bool models_ok = models_ready_ && !loading_ && !upgrading();
    std::vector<work_item> items;
    track t = track::picture;
    if (!claim(items, t, models_ok)) {
      std::unique_lock lock(work_m_);
      work_cv_.wait_for(lock, std::chrono::milliseconds(500));
      continue;
    }
    ++g_busy_depth;
    loaded_clip clip;
    loaded_sound sound;
    loaded_speech speech;
    loaded_docs docs;
    {
      std::lock_guard lock(models_m_);
      clip = build_;
      sound = sound_;
      speech = speech_;
      docs = docs_;
    }
    const bool faces_only = t == track::faces;
    if (t == track::cues) {
      process_cues(items.front());
      text_counts_due_ = true;  // done, failed or partial: the counts moved
    } else if (t == track::text) {
      process_text(items);
      text_counts_due_ = true;
    } else if (t == track::docs) {
      process_document(items.front());
      text_counts_due_ = true;
    } else if (t == track::pages) {
      if (clip.model) process_pages(items.front(), clip);
      text_counts_due_ = true;
    } else if (t == track::meaning) {
      if (docs.model) process_meaning(items.front(), docs);
      text_counts_due_ = true;
    } else if (t == track::scan) {
      process_scan(items.front());
      text_counts_due_ = true;
    } else if (t == track::sound) {
      if (sound.model) process_sound(items.front(), sound);
    } else if (t == track::speech) {
      if (speech.model) process_speech(items.front(), speech);
    } else if (clip.model) {
      if (items.front().asset.kind == asset_kind::video) {
        process_video(items.front(), clip, faces_only);
      } else {
        process_photos(items, clip, faces_only);
      }
    }
    {
      std::lock_guard lock(work_m_);
      for (const work_item& w : items) in_flight_.erase(w.asset.id);
      if (g_busy_depth > 0) {
        if (busy_workers_ > 0) --busy_workers_;
        g_busy_depth = 0;
      }
      // Another track of this asset (its speech after its sound) was passed
      // over while this ran: look again.
      queue_exhausted_ = false;
    }
    work_cv_.notify_all();
  }
  yield_now_ = MV_AI_YIELD_NONE;
}

// ---- audio (2026-09-27) ----------------------------------------------------------

void engine::process_sound(const work_item& item, const loaded_sound& sound) {
  const mv_host_api* api = host_.api();
  if (!api->audio_open) return;
  void* handle = nullptr;
  std::int64_t duration = 0;
  auto file = file_of(item.asset.path);
  if (!file) {
    if (file.error() == status::permission_denied) {
      photos_readable_ = false;
      return;
    }
    if (file.error() == status::io && is_photos_key(item.asset.path)) {
      (void)db_->mark_unavailable(item.asset.id, sound.spec_key);
    } else {
      (void)db_->fail(item.asset.id, sound.spec_key);
    }
    return;
  }
  if (api->audio_open(api->host, file->c_str(), 48000, item.resume_ms, &duration, &handle) != MV_OK) {
    // No soundtrack (or unreadable): nothing to index for sound. Done, not failed.
    (void)db_->commit_frames(item.asset.id, sound.spec_key, {}, work_state::done, 0, sound.dim);
    return;
  }
  struct closer {
    const mv_host_api* api;
    void* h;
    ~closer() { api->audio_close(api->host, h); }
  } const close_it{api, handle};
  if (duration > 0) (void)db_->set_duration(item.asset.id, duration);
  const std::size_t window = static_cast<std::size_t>(sound.window_ms) * 48;  // samples
  const std::size_t hop = static_cast<std::size_t>(sound.hop_ms) * 48;
  std::vector<float> buf;             // samples not yet a full window behind them
  std::int64_t buf_start = -1;        // time of buf[0]
  std::vector<float> chunk(48000 * 2);
  std::vector<float> last_kept;
  if (item.resume_ms > 0) {
    // Resumed: dedupe against the last committed window (as pictures do).
    std::vector<float> prev;
    if (sounds_.vector_of(item.asset.id, item.resume_ms, prev) && prev.size() == sound.dim) {
      last_kept = std::move(prev);
    }
  }
  bool eof = false;
  std::int64_t done_ms = item.resume_ms;
  // #832 S6: the clip's loudness, from the samples read anyway; kept only for
  // a read from the start to its real end (a resumed read saw part of it, and
  // a read error is no end: a quiet start would pass for a silent clip).
  double sum_sq = 0;
  float peak = 0;
  std::uint64_t samples = 0;
  bool read_failed = false;
  std::int64_t last_ms = -1;  // the last chunk's start on the timeline
  const auto record_loudness = [&] {
    if (item.resume_ms != 0 || samples == 0 || read_failed) return;
    // Up to the end the clip says it has, give or take the last chunk (2 s at most).
    if (duration > 0 && last_ms + 3000 < duration) return;
    const auto db = [](double v) { return v > 1e-6 ? static_cast<float>(20.0 * std::log10(v)) : -120.0f; };
    (void)db_->commit_clip_sound(item.asset.id, item.asset.mtime, static_cast<std::int64_t>(item.asset.size),
                                 db(peak), db(std::sqrt(sum_sq / static_cast<double>(samples))));
  };
  std::string active_sound = sound.spec_key;
  while (true) {
    // Fill four windows' worth (one batch), then embed.
    std::vector<std::pair<std::int64_t, std::vector<float>>> windows;
    while (windows.size() < 4) {
      while (buf.size() < window && !eof) {
        if (!wait_turn()) return;  // resumes at done_ms
        uint32_t got = 0;
        int64_t t0 = 0;
        if (api->audio_read(api->host, handle, chunk.data(), static_cast<uint32_t>(chunk.size()), &got, &t0) != MV_OK) {
          eof = true;
          read_failed = true;  // what was read is indexed; its loudness is not kept
          break;
        }
        if (got == 0) {
          eof = true;
          break;
        }
        if (buf_start < 0) buf_start = t0;
        last_ms = t0;
        for (uint32_t i = 0; i < got; ++i) {
          sum_sq += static_cast<double>(chunk[i]) * chunk[i];
          peak = std::max(peak, std::fabs(chunk[i]));
        }
        samples += got;
        buf.insert(buf.end(), chunk.begin(), chunk.begin() + got);
      }
      if (buf.empty() || (eof && buf.size() < window / 10 && !windows.empty())) break;
      const std::size_t n = std::min(window, buf.size());
      windows.push_back({buf_start, std::vector<float>(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n))});
      if (eof && buf.size() <= window) {
        buf.clear();
        break;
      }
      const std::size_t drop = std::min(hop, buf.size());
      buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(drop));
      buf_start += static_cast<std::int64_t>(drop / 48);
    }
    if (windows.empty()) break;
    std::vector<std::span<const float>> spans;
    for (const auto& w : windows) spans.emplace_back(w.second);
    std::vector<float> embs;
    if (!sound.model->embed_audio(spans, embs)) {
      (void)db_->fail(item.asset.id, sound.spec_key);
      return;
    }
    std::vector<frame_in> keep;
    for (std::size_t i = 0; i < windows.size(); ++i) {
      const std::span<const float> e(embs.data() + i * sound.dim, sound.dim);
      if (!last_kept.empty() && infer::dot(e, last_kept) >= sound.dedupe) continue;
      last_kept.assign(e.begin(), e.end());
      frame_in f;
      f.pts_ms = windows[i].first;
      f.flags = 0;
      f.emb = e;
      f.generic = max_dot(e, sound.generic);
      keep.push_back(f);
    }
    const bool finished = eof && buf.empty();
    done_ms = windows.back().first + static_cast<std::int64_t>(sound.hop_ms);
    if (!db_->commit_frames(item.asset.id, sound.spec_key, keep, finished ? work_state::done : work_state::partial,
                            done_ms, sound.dim)) {
      return;
    }
    for (const frame_in& f : keep) {
      std::vector<std::int8_t> q;
      float scale = 1;
      quantise(f.emb, q, scale);
      sounds_.add(item.asset.id, f.pts_ms, f.generic, scale, q);
    }
    {
      std::lock_guard lock(status_m_);
      units_done_ += static_cast<double>(windows.size()) * sound.hop_ms / 1000.0;
    }
    if (finished) {
      record_loudness();
      return;
    }
  }
  record_loudness();
  (void)db_->commit_frames(item.asset.id, sound.spec_key, {}, work_state::done, done_ms, sound.dim);
}

void engine::process_cues(const work_item& item) {
  // A clip's whole text is small; a cap keeps a hostile file small too
  // (docs/design/17 "Cues": the first two hours, 8,000 lines).
  constexpr std::int64_t kMaxMs = 2 * 3600 * 1000;
  constexpr std::uint32_t kMaxCues = 8000;
  constexpr std::size_t kBatch = 64;
  auto file = file_of(item.asset.path);
  if (!file) {
    if (file.error() == status::permission_denied) {
      photos_readable_ = false;
      return;
    }
    if (file.error() == status::io && is_photos_key(item.asset.path)) {
      (void)db_->mark_unavailable(item.asset.id, kCueSpec);
    } else {
      (void)db_->fail(item.asset.id, kCueSpec);
    }
    return;
  }
  // A resumed pass reads from the last committed cue's start and sends that
  // cue and any beside it again: the first commit replaces what it had.
  const bool resumed = item.state == work_state::partial;
  const std::int64_t from = resumed ? item.resume_ms : 0;
  std::int64_t replace_from = resumed ? from : -1;
  std::vector<cue_in> batch;
  bool stopping = false;
  const auto flush = [&](work_state state, std::int64_t resume) -> bool {
    if (!db_->commit_cues(item.asset.id, batch, state, resume, replace_from)) return false;
    {
      std::lock_guard lock(speech_m_);
      if (replace_from >= 0) {
        cue_rows_.erase(std::remove_if(cue_rows_.begin(), cue_rows_.end(),
                                       [&](const cue_row& r) {
                                         return r.asset == item.asset.id && r.kind != cue_kind::picture &&
                                                r.start_ms >= replace_from;
                                       }),
                        cue_rows_.end());
      }
      for (cue_in& c : batch) {
        std::vector<std::string> words = cue_words(c.text);
        cue_rows_.push_back(cue_row{item.asset.id, c.start_ms, c.kind, std::move(c.text), std::move(words)});
      }
    }
    replace_from = -1;
    batch.clear();
    return true;
  };
  bool write_failed = false;
  const expected read = host_.read_cues(*file, from, kMaxMs, kMaxCues, [&](const host::cue& c) {
    if (!wait_turn()) {
      stopping = true;
      return false;
    }
    batch.push_back(cue_in{c.start_ms, c.end_ms, c.kind == MV_ADDON_CUE_CHAPTER ? cue_kind::chapter : cue_kind::subtitle,
                           c.text});
    if (batch.size() >= kBatch && !flush(work_state::partial, batch.back().start_ms)) {
      write_failed = true;
      return false;
    }
    return true;
  });
  if (stopping) {
    // Shutting down: what was read commits; the rest resumes.
    if (!batch.empty()) (void)flush(work_state::partial, batch.back().start_ms);
    return;
  }
  if (write_failed) return;  // left partial or pending: tried again
  if (!read && read.error() != status::cancelled) {
    (void)db_->fail(item.asset.id, kCueSpec);
    return;
  }
  (void)flush(work_state::done, 0);
}

void engine::process_speech(const work_item& item, const loaded_speech& speech) {
  const mv_host_api* api = host_.api();
  if (!api->audio_open) return;
  void* handle = nullptr;
  std::int64_t duration = 0;
  auto file = file_of(item.asset.path);
  if (!file) {
    if (file.error() == status::permission_denied) {
      photos_readable_ = false;
      return;
    }
    if (file.error() == status::io && is_photos_key(item.asset.path)) {
      (void)db_->mark_unavailable(item.asset.id, speech.spec_key);
    } else {
      (void)db_->fail(item.asset.id, speech.spec_key);
    }
    return;
  }
  if (api->audio_open(api->host, file->c_str(), 16000, item.resume_ms, &duration, &handle) != MV_OK) {
    (void)db_->commit_speech(item.asset.id, speech.spec_key, {}, work_state::done, 0);
    return;
  }
  struct closer {
    const mv_host_api* api;
    void* h;
    ~closer() { api->audio_close(api->host, h); }
  } const close_it{api, handle};
  constexpr std::size_t kWindow = 16000 * 30;
  std::vector<float> buf;
  std::int64_t buf_start = -1;
  std::vector<float> chunk(16000 * 5);
  bool eof = false;
  while (true) {
    while (buf.size() < kWindow && !eof) {
      if (!wait_turn()) return;
      uint32_t got = 0;
      int64_t t0 = 0;
      if (api->audio_read(api->host, handle, chunk.data(), static_cast<uint32_t>(chunk.size()), &got, &t0) != MV_OK ||
          got == 0) {
        eof = true;
        break;
      }
      if (buf_start < 0) buf_start = t0;
      buf.insert(buf.end(), chunk.begin(), chunk.begin() + got);
    }
    if (buf.empty()) break;
    if (!wait_turn()) return;
    const std::size_t n = std::min(kWindow, buf.size());
    auto w = speech.model->transcribe(std::span<const float>(buf.data(), n), buf_start);
    if (!w) {
      (void)db_->fail(item.asset.id, speech.spec_key);
      return;
    }
    const std::size_t consumed = std::min(n, static_cast<std::size_t>(std::max<std::int64_t>(w->consumed_ms, 1000)) * 16);
    const bool finished = eof && consumed >= buf.size();
    std::vector<speech_in> rows;
    for (const infer::speech_segment& seg : w->segments) {
      rows.push_back(speech_in{seg.start_ms, seg.end_ms, seg.text});
    }
    const std::int64_t next_ms = buf_start + static_cast<std::int64_t>(consumed / 16);
    if (!db_->commit_speech(item.asset.id, speech.spec_key, rows, finished ? work_state::done : work_state::partial,
                            next_ms)) {
      return;
    }
    if (deps_.after_speech_commit) deps_.after_speech_commit();
    // One rule for what memory holds of a clip: exactly what
    // index_db::each_speech reads for it under the Whisper chosen now (not the
    // one this worker started with). Every committed window, with or without a
    // Whisper, marks the clip dirty; settling reads dirty clips outside the
    // locks and installs each one unless it was marked again meanwhile.
    note_speech_commit(item.asset.id);
    settle_speech();
    if (deps_.after_speech_settle) deps_.after_speech_settle();
    {
      std::lock_guard lock(status_m_);
      units_done_ += static_cast<double>(consumed) / 16000.0;
    }
    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(consumed));
    buf_start = next_ms;
    if (finished) return;
  }
  (void)db_->commit_speech(item.asset.id, speech.spec_key, {}, work_state::done, buf_start < 0 ? 0 : buf_start);
}

void engine::faces_of(std::int64_t asset, const std::string& path, std::int64_t pts_ms, const rgb_frame& img) {
  std::shared_ptr<face_analyzer> model;
  {
    std::lock_guard lock(models_m_);
    model = faces_model_;
  }
  if (!model || img.width == 0) return;
  auto found = model->analyze(img);
  if (!found) return;
  if (pts_ms < 0) faces_from_hints(*model, path, img, *found);
  if (found->empty()) return;
  std::lock_guard lock(models_m_);
  if (faces_) {
    // Not one event per frame: each makes every chrome read the people again
    // (a full people_json at 36 k faces). The control loop posts it once a tick.
    if (faces_->add(asset, path, pts_ms, *found)) people_changed_ = true;
  }
}

namespace {

rgb_frame crop_of(const rgb_frame& img, const pixel_rect& c) {
  rgb_frame out;
  out.width = c.w;
  out.height = c.h;
  out.rgb.resize(static_cast<std::size_t>(c.w) * c.h * 3);
  for (std::uint32_t row = 0; row < c.h; ++row) {
    const std::size_t from = (static_cast<std::size_t>(c.y + row) * img.width + c.x) * 3;
    std::memcpy(out.rgb.data() + static_cast<std::size_t>(row) * c.w * 3, img.rgb.data() + from,
                static_cast<std::size_t>(c.w) * 3);
  }
  return out;
}

}  // namespace

void engine::faces_from_hints(face_analyzer& model, const std::string& path, const rgb_frame& shown,
                              std::vector<face_in>& found) const {
  // The pass keeps the clearest dozen (pack.cpp); so do hints.
  constexpr std::size_t kMaxFaces = 12;
  // A crop smaller than this holds too little for the detector.
  constexpr std::uint32_t kMinCrop = 48;
  if (found.size() >= kMaxFaces || is_photos_key(path) || !host_.has_face_hints()) return;
  auto hints = host_.face_hints(path);
  if (!hints || hints->empty()) return;
  const std::vector<face_rect> missed = unfound_hints(*hints, found);
  if (missed.empty()) return;
  // The faces it missed are small in People's picture: cut them from the
  // photo at its own size, unless that picture already is the photo.
  std::optional<rgb_frame> larger;
  if (std::max(shown.width, shown.height) >= 1024) {
    auto big = still_of(path, kHintEdge);
    if (big && big->width > shown.width) larger = std::move(*big);
  }
  const rgb_frame& from = larger ? *larger : shown;
  for (const face_rect& hint : missed) {
    if (found.size() >= kMaxFaces) break;
    const pixel_rect c = hint_crop(hint, from.width, from.height);
    if (c.w < kMinCrop || c.h < kMinCrop) continue;
    auto got = model.analyze(crop_of(from, c));
    if (!got || got->empty()) continue;
    for (face_in& f : *got) face_from_crop(f, c, from.width, from.height);
    const int i = hint_match(*got, hint);
    if (i < 0) continue;
    face_in& f = (*got)[static_cast<std::size_t>(i)];
    // Two YuNet boxes of one face: the full-frame pass had it after all.
    const bool known = std::any_of(found.begin(), found.end(),
                                   [&](const face_in& g) { return face_iou(rect_of(g), rect_of(f)) >= 0.4f; });
    if (!known) found.push_back(std::move(f));
  }
}

void engine::process_photos(std::vector<work_item>& items, const loaded_clip& clip, bool faces_only) {
  bool faces_on = false;
  std::string face_spec;
  {
    std::lock_guard lock(models_m_);
    faces_on = faces_model_ != nullptr;
    if (faces_model_) face_spec = faces_model_->spec_key();
  }
  const std::uint32_t edge = faces_on ? 1024u : std::max<std::uint32_t>(448u, clip.meta.input_edge * 2);
  // One read for the picture and text passes: a photo still owed its text
  // is decoded once at kTextEdge, read here, and fitted to `edge` for the
  // picture and People models. A library on a hard disk was read twice,
  // once per pass, and the disk (not the GPU) set the pace.
  text_reader* reader = nullptr;
  std::string text_spec_now;
  std::unordered_set<std::int64_t> text_owed;
  if (!faces_only) {
    text_spec_now = text_spec();
    if (!text_spec_now.empty()) {
      std::lock_guard lock(models_m_);
      reader = text_.get();  // set once, never replaced (engine.h)
    }
    if (reader) {
      std::vector<std::int64_t> ids;
      for (const work_item& w : items) {
        if (w.asset.kind == asset_kind::photo) ids.push_back(w.asset.id);
      }
      // The text pass's own filter (claim), so this reads what it would.
      const track_filter f{true, 0, default_media(), skip_root(), held_list()};
      for (const work_item& w : db_->pending_among(text_spec_now, ids, kMaxTries, f)) text_owed.insert(w.asset.id);
    }
  }
  // #407: each still's Live Photo movie ("" none).
  std::unordered_map<std::int64_t, std::pair<std::string, bool>> motion;
  {
    std::lock_guard lock(assets_m_);
    for (const work_item& w : items) {
      if (auto it = assets_.find(w.asset.id); it != assets_.end() && !it->second.motion.empty()) {
        motion[w.asset.id] = {it->second.motion, it->second.motion_cloud};
      }
    }
  }
  std::vector<rgb_frame> imgs;
  std::vector<const work_item*> ok;
  for (const work_item& w : items) {
    // Only its movie owed, and no faces to look for: the still is not read.
    if (!faces_only && !faces_on && w.state == work_state::partial && motion.count(w.asset.id)) {
      imgs.emplace_back();
      ok.push_back(&w);
      continue;
    }
    const bool with_text = text_owed.count(w.asset.id) != 0;
    auto img = still_of(w.asset.path, with_text ? std::max(edge, kTextEdge) : edge);
    if (img && with_text) {
      read_photo_text(w, *img, *reader, text_spec_now);
      fit_long_edge(*img, edge);
    }
    if (!img && w.asset.kind == asset_kind::audio && !faces_only &&
        (img.error() == status::not_found || img.error() == status::unsupported_format)) {
      // #355: no cover art (or none that decodes). Its tags still find it:
      // done, with no picture.
      if (db_->commit_frames(w.asset.id, clip.meta.spec_key, {}, work_state::done, 0, clip.meta.dim)) {
        std::lock_guard lock(status_m_);
        units_done_ += 1;
      }
      continue;
    }
    if (!img) {
      // Photos access went away mid-run: leave it pending; the next scan
      // takes the library out of the work until access is back.
      if (img.error() == status::permission_denied) {
        photos_readable_ = false;
        continue;
      }
      if (!faces_only) {
        // Only in iCloud (Optimize Mac Storage): nothing local to read.
        if (img.error() == status::io && is_photos_key(w.asset.path)) {
          (void)db_->mark_unavailable(w.asset.id, clip.meta.spec_key);
        } else {
          (void)db_->fail(w.asset.id, clip.meta.spec_key);
        }
      }
      std::lock_guard lock(models_m_);
      if (faces_ && faces_on) {
        (void)faces_->mark_scanned(w.asset.id, face_spec);
        faces_scanned_.insert(w.asset.id);
      }
      continue;
    }
    imgs.push_back(std::move(*img));
    ok.push_back(&w);
  }
  if (!text_owed.empty()) text_counts_due_ = true;  // read, failed or not: the text counts moved
  if (imgs.empty()) return;
  // #832 (Clear-out): a still's pixel statistics from the decode already in
  // hand (at least kStatsEdge here), so no photo is read twice for them.
  if (!faces_only) {
    std::vector<pixel_stats_row> stats;
    for (std::size_t i = 0; i < ok.size(); ++i) {
      if (ok[i]->asset.kind != asset_kind::photo || imgs[i].width == 0) continue;
      stats.push_back(stats_row(ok[i]->asset, measure_pixels(imgs[i])));
    }
    (void)db_->commit_pixel_stats(stats);
  }
  if (!faces_only) {
    // A still whose movie alone is owed (#407: partial) is in the index already.
    std::vector<infer::rgb_view> views;
    std::vector<std::size_t> embed_idx;
    for (std::size_t i = 0; i < ok.size(); ++i) {
      if (ok[i]->state == work_state::partial && motion.count(ok[i]->asset.id)) continue;
      views.push_back(infer::rgb_view{imgs[i].rgb.data(), imgs[i].width, imgs[i].height});
      embed_idx.push_back(i);
    }
    std::vector<float> embs;
    if (!views.empty() && !clip.model->embed_images(views, embs)) {
      for (const work_item* w : ok) (void)db_->fail(w->asset.id, clip.meta.spec_key);
      return;
    }
    std::string active;
    {
      std::lock_guard lock(models_m_);
      active = answer_.meta.spec_key;
    }
    std::vector<std::vector<float>> seeds(ok.size());
    for (std::size_t j = 0; j < embed_idx.size(); ++j) {
      const std::size_t i = embed_idx[j];
      const std::span<const float> e(embs.data() + j * clip.meta.dim, clip.meta.dim);
      frame_in f;
      f.emb = e;
      f.generic = max_dot(e, clip.generic);
      // A Live Photo's still commits first; the asset is done with its movie.
      const bool owes_motion = motion.count(ok[i]->asset.id) != 0;
      if (!db_->commit_frames(ok[i]->asset.id, clip.meta.spec_key, std::span<const frame_in>(&f, 1),
                              owes_motion ? work_state::partial : work_state::done, 0, clip.meta.dim)) {
        continue;
      }
      seeds[i].assign(e.begin(), e.end());
      if (clip.meta.spec_key == active) {
        std::vector<std::int8_t> q;
        float scale = 1;
        quantise(e, q, scale);
        store_.add(ok[i]->asset.id, -1, f.generic, scale, q);
      }
      std::lock_guard lock(status_m_);
      units_done_ += 1;
      frames_done_ += 1;
    }
    for (std::size_t i = 0; i < ok.size(); ++i) {
      const auto m = motion.find(ok[i]->asset.id);
      if (m == motion.end()) continue;
      if (seeds[i].empty()) (void)store_.vector_of(ok[i]->asset.id, -1, seeds[i]);
      if (!index_motion(*ok[i], m->second.first, m->second.second, clip, faces_on, std::move(seeds[i]))) return;
    }
  }
  if (faces_on) {
    for (std::size_t i = 0; i < ok.size(); ++i) {
      if (ok[i]->asset.kind == asset_kind::audio) continue;  // #355: cover art holds no People
      faces_of(ok[i]->asset.id, ok[i]->asset.path, -1, imgs[i]);
      // #407: the People pass on its own looks at the movie's stored moments.
      if (faces_only) {
        if (const auto m = motion.find(ok[i]->asset.id); m != motion.end()) {
          if (!faces_on_moments(ok[i]->asset.id, m->second.first, stored_moments(ok[i]->asset.id), 768)) return;
        }
      }
      std::lock_guard lock(models_m_);
      if (faces_) {
        (void)faces_->mark_scanned(ok[i]->asset.id, face_spec);
        faces_scanned_.insert(ok[i]->asset.id);
      }
    }
  }
}

std::vector<std::int64_t> engine::stored_moments(std::int64_t asset) {
  std::string build, answer;
  {
    std::lock_guard lock(models_m_);
    build = build_.meta.spec_key;
    answer = answer_.meta.spec_key;
  }
  std::vector<std::int64_t> out;
  if (!build.empty()) out = db_->moment_times(asset, build);
  if (out.empty() && !answer.empty() && answer != build) out = db_->moment_times(asset, answer);
  return out;
}

bool engine::faces_on_moments(std::int64_t asset, const std::string& media, const std::vector<std::int64_t>& moments,
                              std::uint32_t edge) {
  for (std::int64_t ms : moments) {
    if (!wait_turn()) return false;
    // The host's frame fetch at that moment: decoded again, never stored.
    auto img = frame_of(media, ms, edge);
    if (img) faces_of(asset, media, ms, *img);
  }
  return true;
}

bool engine::index_motion(const work_item& item, const std::string& motion, bool motion_cloud, const loaded_clip& clip,
                          bool faces_on, std::vector<float> seed) {
  const auto done = [&] {
    (void)db_->commit_frames(item.asset.id, clip.meta.spec_key, {}, work_state::done, 0, clip.meta.dim);
  };
  // An online-only movie follows the cloud-file rule: read only with "Index
  // online-only files" on and the fetch's gate open; the still stands alone
  // otherwise (a later walk that finds it local re-queues the motion).
  bool hydrated = false;
  if (motion_cloud) {
    if (!cloud_ || cloud_gate() != MV_AI_ICLOUD_DOWNLOADING || !cloud_->hydrate(motion, nullptr)) {
      done();
      return true;
    }
    hydrated = true;
  }
  struct give_back {
    engine* e;
    const std::string& path;
    bool on;
    ~give_back() {
      if (on && e->cloud_) (void)e->cloud_->dehydrate(path);
    }
  } const back{this, motion, hydrated};
  mv_addon_sampler_options o{};
  o.struct_size = sizeof(o);
  o.min_gap_ms = 500;
  o.max_gap_ms = 2000;
  o.max_long_edge = faces_on ? 768u : std::max<std::uint32_t>(448u, clip.meta.input_edge * 2);
  auto sampler = host_.open_sampler(motion, o);
  if (!sampler) {
    done();  // the movie will not open: the still answers alone
    return true;
  }
  const mv_addon_video_info info = (*sampler)->info();
  if (info.duration_ms > 0) (void)db_->set_duration(item.asset.id, info.duration_ms);
  // A Live Photo is a few seconds: a handful of frames. A long "movie" beside
  // a still is capped rather than indexed as a clip under the photo.
  constexpr std::size_t kMaxMotionFrames = 32;
  std::vector<rgb_frame> frames;
  while (frames.size() < kMaxMotionFrames) {
    if (!wait_turn()) return false;
    auto f = (*sampler)->next();
    if (!f || (f->flags & MV_ADDON_FRAME_END)) break;
    frames.push_back(std::move(*f));
  }
  std::vector<float> embs;
  if (!frames.empty()) {
    std::vector<infer::rgb_view> views;
    for (const rgb_frame& f : frames) views.push_back(infer::rgb_view{f.rgb.data(), f.width, f.height});
    if (!clip.model->embed_images(views, embs)) {
      done();
      return true;
    }
  }
  std::vector<float> last_kept = std::move(seed);
  std::vector<frame_in> keep;
  std::vector<std::size_t> kept_idx;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const std::span<const float> e(embs.data() + i * clip.meta.dim, clip.meta.dim);
    // The same 0.97 dedupe, seeded with the still: a movie frame that looks
    // like it adds nothing the still does not answer.
    if (last_kept.size() == clip.meta.dim && infer::dot(e, last_kept) >= clip.meta.dedupe) continue;
    last_kept.assign(e.begin(), e.end());
    frame_in f;
    f.pts_ms = frames[i].pts_ms;
    f.pts_tb = frames[i].pts_tb;
    f.tb_num = frames[i].tb_num;
    f.tb_den = frames[i].tb_den;
    f.flags = frames[i].flags;
    f.emb = e;
    f.generic = max_dot(e, clip.generic);
    keep.push_back(f);
    kept_idx.push_back(i);
  }
  for (std::size_t i : kept_idx) (void)host_.moment_thumbnail(motion, frames[i].pts_ms, &frames[i]);
  if (faces_on) {
    for (std::size_t i : kept_idx) faces_of(item.asset.id, motion, frames[i].pts_ms, frames[i]);
  }
  if (!db_->commit_frames(item.asset.id, clip.meta.spec_key, keep, work_state::done, 0, clip.meta.dim)) return true;
  std::string active;
  {
    std::lock_guard lock(models_m_);
    active = answer_.meta.spec_key;
  }
  if (clip.meta.spec_key == active) {
    for (const frame_in& f : keep) {
      std::vector<std::int8_t> q;
      float scale = 1;
      quantise(f.emb, q, scale);
      store_.add(item.asset.id, f.pts_ms, f.generic, scale, q);
    }
  }
  std::lock_guard lock(status_m_);
  frames_done_ += keep.size();
  return true;
}

void engine::index_poster(const work_item& item, const loaded_clip& clip, std::uint32_t edge) {
  auto img = still_of(item.asset.path, edge);
  if (!img) {
    (void)db_->mark_unavailable(item.asset.id, clip.meta.spec_key);
    return;
  }
  const infer::rgb_view view{img->rgb.data(), img->width, img->height};
  std::vector<float> e;
  if (!clip.model->embed_images(std::span<const infer::rgb_view>(&view, 1), e) || e.size() != clip.meta.dim) {
    (void)db_->fail(item.asset.id, clip.meta.spec_key);
    return;
  }
  frame_in f;
  f.pts_ms = 0;
  f.emb = e;
  f.generic = max_dot(e, clip.generic);
  if (!db_->mark_unavailable(item.asset.id, clip.meta.spec_key, std::span<const frame_in>(&f, 1), clip.meta.dim)) return;
  std::string active;
  {
    std::lock_guard lock(models_m_);
    active = answer_.meta.spec_key;
  }
  if (clip.meta.spec_key == active) {
    std::vector<std::int8_t> q;
    float scale = 1;
    quantise(e, q, scale);
    store_.add(item.asset.id, 0, f.generic, scale, q);
  }
  std::lock_guard lock(status_m_);
  units_done_ += 1;
  frames_done_ += 1;
}

void engine::process_video(const work_item& item, const loaded_clip& clip, bool faces_only) {
  bool faces_on = false;
  std::string face_spec;
  {
    std::lock_guard lock(models_m_);
    faces_on = faces_model_ != nullptr;
    if (faces_model_) face_spec = faces_model_->spec_key();
  }
  mv_addon_sampler_options o{};
  o.struct_size = sizeof(o);
  o.min_gap_ms = faces_only ? 2000 : 500;
  o.max_gap_ms = faces_only ? 10000 : 2000;
  if (!faces_only && deps_.clip_gaps) {
    // The tier's sampling (#482): denser on Maxxed, sparser on Potato.
    const auto [min_gap, max_gap] = deps_.clip_gaps();
    if (min_gap > 0) o.min_gap_ms = min_gap;
    if (max_gap > 0) o.max_gap_ms = std::max(max_gap, o.min_gap_ms);
  }
  o.max_long_edge = faces_on ? 768u : std::max<std::uint32_t>(448u, clip.meta.input_edge * 2);
  o.start_ms = faces_only ? 0 : item.resume_ms;
  // Nothing to scan for faces: said so, or the faces track would claim the
  // clip again on its next pass, forever (an unavailable clip is asked again
  // through forget_vectors once its original is here).
  const auto no_faces = [&] {
    std::lock_guard lock(models_m_);
    if (faces_ && faces_on) {
      (void)faces_->mark_scanned(item.asset.id, face_spec);
      faces_scanned_.insert(item.asset.id);
    }
  };
  auto file = file_of(item.asset.path);
  if (!file) {
    if (file.error() == status::permission_denied) {
      photos_readable_ = false;  // left pending: the next scan skips the library
      return;
    }
    if (file.error() == status::io && is_photos_key(item.asset.path)) {
      // An iCloud-only clip: its poster, which Photos keeps on this Mac, is
      // searchable until the original arrives (requeue_unavailable).
      if (!faces_only) index_poster(item, clip, o.max_long_edge);
      no_faces();
      return;
    }
    if (!faces_only) (void)db_->fail(item.asset.id, clip.meta.spec_key);
    no_faces();
    return;
  }
  // #407: the People pass on its own decodes the moments the picture pass
  // kept (a face sharp on one indexed frame is seen), not a coarser grid of
  // its own. Only a clip with no picture rows falls back to the 2 s / 10 s grid.
  if (faces_only) {
    const std::vector<std::int64_t> moments = stored_moments(item.asset.id);
    if (!moments.empty()) {
      if (!faces_on_moments(item.asset.id, item.asset.path, moments, o.max_long_edge)) return;  // stopping: resumes
      no_faces();  // scanned: every stored moment was looked at
      return;
    }
  }
  auto sampler = host_.open_sampler(*file, o);
  if (!sampler) {
    if (!faces_only) (void)db_->fail(item.asset.id, clip.meta.spec_key);
    no_faces();
    return;
  }
  const mv_addon_video_info info = (*sampler)->info();
  if (info.duration_ms > 0) (void)db_->set_duration(item.asset.id, info.duration_ms);
  std::vector<float> last_kept;
  if (item.resume_ms > 0 && !faces_only) {
    // A resumed clip dedupes against what it already committed, not against
    // nothing: otherwise its first new frame repeats the last stored moment.
    // Only when the loaded vectors are this model's (not mid-migration).
    bool same_space = false;
    {
      std::lock_guard lock(models_m_);
      same_space = answer_.meta.spec_key == clip.meta.spec_key;
    }
    std::vector<float> prev;
    if (same_space && store_.vector_of(item.asset.id, item.resume_ms, prev) && prev.size() == clip.meta.dim) {
      last_kept = std::move(prev);
    }
  }
  std::vector<rgb_frame> batch;
  std::int64_t done_ms = item.resume_ms;
  bool ok = true;
  const auto flush = [&](work_state state) -> bool {
    std::vector<frame_in> keep;
    std::vector<float> embs;
    if (!batch.empty() && !faces_only) {
      std::vector<infer::rgb_view> views;
      for (const rgb_frame& f : batch) views.push_back(infer::rgb_view{f.rgb.data(), f.width, f.height});
      if (!clip.model->embed_images(views, embs)) return false;
    }
    std::vector<std::size_t> kept_idx;
    for (std::size_t i = 0; i < batch.size(); ++i) {
      if (faces_only) {
        kept_idx.push_back(i);
        continue;
      }
      const std::span<const float> e(embs.data() + i * clip.meta.dim, clip.meta.dim);
      // docs/design/17 step 3: a static shot collapses to a few rows.
      if (!last_kept.empty() && infer::dot(e, last_kept) >= clip.meta.dedupe) continue;
      last_kept.assign(e.begin(), e.end());
      frame_in f;
      f.pts_ms = batch[i].pts_ms;
      f.pts_tb = batch[i].pts_tb;
      f.tb_num = batch[i].tb_num;
      f.tb_den = batch[i].tb_den;
      f.flags = batch[i].flags;
      f.emb = e;
      f.generic = max_dot(e, clip.generic);
      keep.push_back(f);
      kept_idx.push_back(i);
    }
    // The tile a result shows: the moment in the viewer's JPEG-512 cache.
    if (!faces_only) {
      for (std::size_t i : kept_idx) (void)host_.moment_thumbnail(*file, batch[i].pts_ms, &batch[i]);
    }
    if (faces_on) {
      for (std::size_t i : kept_idx) faces_of(item.asset.id, item.asset.path, batch[i].pts_ms, batch[i]);
    }
    const std::int64_t prev = done_ms;
    if (!batch.empty()) done_ms = batch.back().pts_ms + 1;
    if (!faces_only) {
      if (!db_->commit_frames(item.asset.id, clip.meta.spec_key, keep, state, done_ms, clip.meta.dim)) return false;
      std::string active;
      {
        std::lock_guard lock(models_m_);
        active = answer_.meta.spec_key;
      }
      if (clip.meta.spec_key == active) {
        for (const frame_in& f : keep) {
          std::vector<std::int8_t> q;
          float scale = 1;
          quantise(f.emb, q, scale);
          store_.add(item.asset.id, f.pts_ms, f.generic, scale, q);
        }
      }
    }
    {
      std::lock_guard lock(status_m_);
      units_done_ += static_cast<double>(std::max<std::int64_t>(0, done_ms - prev)) / 1000.0;
      frames_done_ += keep.size();
    }
    batch.clear();
    return true;
  };
  while (true) {
    if (!wait_turn()) {
      // Shutting down mid-clip: what is embedded commits; the rest resumes.
      if (!faces_only) ok = flush(work_state::partial);
      return;
    }
    auto f = (*sampler)->next();
    if (!f) {
      ok = false;
      break;
    }
    if (f->flags & MV_ADDON_FRAME_END) break;
    batch.push_back(std::move(*f));
    if (batch.size() >= kFrameBatch && !flush(work_state::partial)) {
      ok = false;
      break;
    }
  }
  if (ok) ok = flush(work_state::done);
  if (!ok && !faces_only) (void)db_->fail(item.asset.id, clip.meta.spec_key);
  if (faces_on) {
    std::lock_guard lock(models_m_);
    if (faces_) {
      (void)faces_->mark_scanned(item.asset.id, face_spec);
      faces_scanned_.insert(item.asset.id);
    }
  }
}

bool engine::wait_idle(int ms) {
  const auto until = clock::now() + std::chrono::milliseconds(ms);
  while (clock::now() < until) {
    bool idle = false;
    {
      std::lock_guard lock(work_m_);
      // The reload flag before loading_: the control thread sets loading_
      // before it clears the flag, so one of the two reads true.
      const bool reloading = reload_models_.load() || loading_.load();
      if (models_ready_ && !reloading && queue_exhausted_ && busy_workers_ == 0 && in_flight_.empty()) {
        std::lock_guard cl(control_m_);
        idle = !rescan_all_ && rescan_roots_.empty() && dirty_dirs_.empty() && !scanning_ &&
               (options_.read_only || !tags_pending_.load());  // #291: the tag backfill too
      }
    }
    if (idle) {
      // The status line refreshes once a second; a caller that waited for
      // the work wants the counts that describe it.
      refresh_counts();
      return true;
    }
    if (models_failed_) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

std::string engine::active_spec() const {
  std::lock_guard lock(models_m_);
  return answer_.meta.spec_key;
}

// ---- roots ------------------------------------------------------------------------------------

std::string engine::roots_json() {
  const std::vector<root_row> roots = db_->roots();
  const std::string spec = counting_spec();
  std::set<std::int64_t> walking;
  bool walking_all = false;
  if (!options_.read_only) {  // a reader walks nothing (its rescan_all_ is never taken)
    std::lock_guard lock(control_m_);
    walking = scanning_roots_;
    walking.insert(rescan_roots_.begin(), rescan_roots_.end());
    walking_all = walking.count(0) != 0 || rescan_all_;
  }
  // A folder's share of the index on disk, by its picture rows: the file is
  // one SQLite database, so this is an estimate, not a per-folder file size.
  std::uint64_t total_bytes = 0;
  std::uint64_t total_frames = 0;
  {
    std::lock_guard lock(status_m_);
    total_bytes = status_.index_bytes;
    total_frames = counts_.frames;
  }
  json::writer w;
  w.begin_array();
  for (const root_row& r : roots) {
    w.begin_object();
    w.key("id").integer(r.id);
    w.key("path").string(r.path);
    const bool photos = is_photos_key(r.path);
    w.key("kind").string(photos ? "photos" : "folder");
    if (photos) {
      w.key("access").string(access_name(photos_library_access()));
      w.key("unavailable").integer(static_cast<std::int64_t>(spec.empty() ? 0 : db_->unavailable_in_root(r.id, spec)));
    }
    w.key("recursive").boolean(r.recursive);
    w.key("enabled").boolean(r.enabled);
    w.key("media").integer(r.media);
    w.key("assets").integer(static_cast<std::int64_t>(db_->assets_in_root(r.id)));
    // #355: the audio files among them (0 while "audio_files" is off).
    if (!photos) w.key("audio").integer(static_cast<std::int64_t>(db_->kind_in_root(r.id, asset_kind::audio)));
    // #354: its documents, counted apart from "assets" (0 while they are not indexed).
    if (!photos) {
      w.key("docs").integer(r.docs);
      w.key("documents").integer(static_cast<std::int64_t>(db_->kind_in_root(r.id, asset_kind::document)));
      w.key("documents_done").integer(static_cast<std::int64_t>(db_->done_in_root(r.id, kDocTextSpec)));
    }
    w.key("done").integer(static_cast<std::int64_t>(spec.empty() ? 0 : db_->done_in_root(r.id, spec)));
    const std::uint64_t frames = spec.empty() ? 0 : db_->frames_in_root(r.id, spec);
    w.key("frames").integer(static_cast<std::int64_t>(frames));
    const double share = total_frames == 0 ? 0.0 : static_cast<double>(std::min(frames, total_frames)) /
                                                       static_cast<double>(total_frames);
    w.key("bytes").integer(static_cast<std::int64_t>(share * static_cast<double>(total_bytes)));
    w.key("scanning").boolean(r.enabled && (walking_all || walking.count(r.id) != 0));
    w.key("held").boolean(held(r.id));  // waits for Resume (issue #299)
    w.key("last_scan").integer(r.last_scan_at);
    if (!photos) w.key("cloud_only").integer(static_cast<std::int64_t>(db_->cloud_in_root(r.id)));
    bool unreadable = false;
    bool watched = false;
    {
      std::lock_guard lock(status_m_);
      unreadable = root_errors_.count(r.id) != 0;
      watched = watched_roots_.count(r.id) != 0;
    }
    // docs/plans/index-watcher.md: new files are noticed as they land, or
    // only by the 15-minute walk (no watch: an older host, a drive that
    // refused it).
    if (!photos) w.key("watching").boolean(watched);
    if (unreadable) w.key("error").string("unreadable");
    w.end_object();
  }
  w.end_array();
  return w.take();
}

result<std::int64_t> engine::index_folder(const std::string& dir, bool recursive) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (dir.empty() || is_photos_key(dir)) return err(status::invalid_arg);
  if (importing_elsewhere()) return err(status::busy);
  const std::string key = path_key(dir);
  const std::vector<root_row> roots = db_->roots();
  for (const root_row& r : roots) {
    const std::string rk = path_key(r.path);
    if ((rk == key && (r.recursive || !recursive)) || (r.recursive && under(key, rk))) {
      if (!r.enabled) (void)db_->set_root_enabled(r.id, true);
      (void)unhold(r.id);  // Index this folder again: it resumes (issue #299)
      return r.id;
    }
  }
  MV_TRY(std::int64_t id, db_->add_root(dir, recursive));
  if (recursive) {
    // A tree root swallows the roots beneath it.
    for (const root_row& r : roots) {
      if (r.id != id && under(path_key(r.path), key)) (void)db_->merge_root(r.id, id);
    }
    std::lock_guard lock(assets_m_);
    for (auto& [aid, m] : assets_) {
      if (under(m.key, key)) m.root = id;
    }
  }
  {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(id);
  }
  control_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return id;
}

photos_access engine::photos_library_access() const {
  return photos_ ? photos_->access() : photos_access::unsupported;
}

result<std::int64_t> engine::index_photos_library() {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  const photos_access access = photos_library_access();
  if (access == photos_access::unsupported) return err(status::unsupported_format);
  if (!readable(access)) return err(status::permission_denied);
  if (importing_elsewhere()) return err(status::busy);  // as index_folder: not while an import runs
  MV_TRY(std::int64_t id, db_->add_root(std::string(kPhotosRoot), true));
  photos_root_ = id;
  {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(id);
  }
  control_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return id;
}

expected engine::root_set_enabled(std::int64_t id, bool enabled) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  MV_TRY_VOID(db_->set_root_enabled(id, enabled));
  if (enabled) (void)unhold(id);
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  if (enabled) {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(id);
  }
  control_cv_.notify_all();
  work_cv_.notify_all();
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return {};
}

expected engine::root_set_media(std::int64_t id, std::uint32_t media) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  if (media > MV_AI_MEDIA_BOTH) return err(status::invalid_arg);
  MV_TRY_VOID(db_->set_root_media(id, media));
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  work_cv_.notify_all();
  refresh_counts();
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return {};
}

expected engine::root_set_documents(std::int64_t id, std::uint32_t docs) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  if (docs > MV_AI_DOCS_PAGES) return err(status::invalid_arg);
  MV_TRY_VOID(db_->set_root_docs(id, docs));
  // D2: a folder below Words and pages loses its page pictures (drop_pages).
  if (docs != MV_AI_DOCS_PAGES) drop_pages_ = true;
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  {
    // A walk: Off leaves the folder's documents unseen, so they go with their
    // text (end_scan); on lists them. The search leaves an Off folder's
    // documents out from now (roots_cache_), before the walk.
    std::lock_guard lock(status_m_);
    for (root_row& r : roots_cache_) {
      if (r.id == id) r.docs = docs;
    }
  }
  {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(id);
  }
  control_cv_.notify_all();
  work_cv_.notify_all();
  text_counts_due_ = true;
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return {};
}

expected engine::root_rescan(std::int64_t id) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  (void)unhold(id);  // asking for a walk is asking for the work (issue #299)
  request_models();  // ... and for the towers Settings left closed
  {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(id);
  }
  control_cv_.notify_all();
  // The row says "Checking for changes…" at once (roots_json "scanning"),
  // and again when the walk ends, even if it found nothing (owner report,
  // 2026-10-05: Rescan looked like it did nothing).
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  return {};
}

expected engine::root_remove(std::int64_t id) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  std::vector<std::int64_t> gone;
  {
    std::lock_guard lock(assets_m_);
    for (auto it = assets_.begin(); it != assets_.end();) {
      if (it->second.root == id) {
        gone.push_back(it->first);
        unindex_key_locked(it->first, it->second.key);
        it = assets_.erase(it);
      } else {
        ++it;
      }
    }
  }
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  MV_TRY_VOID(db_->remove_root(id));
  {
    std::lock_guard lock(held_m_);
    held_roots_.erase(id);
  }
  if (photos_root_ == id) {
    photos_root_ = 0;
    photos_readable_ = false;
    if (photos_) photos_->observe(nullptr);
  }
  store_.remove_assets(gone);
  sounds_.remove_assets(gone);
  meanings_.remove_assets(gone);
  {
    const std::set<std::int64_t> drop(gone.begin(), gone.end());
    std::lock_guard lock(speech_m_);
    speech_rows_.erase(std::remove_if(speech_rows_.begin(), speech_rows_.end(),
                                      [&](const speech_row& r) { return drop.count(r.asset) != 0; }),
                       speech_rows_.end());
    forget_speech_locked(&drop);
    cue_rows_.erase(std::remove_if(cue_rows_.begin(), cue_rows_.end(),
                                   [&](const cue_row& r) { return drop.count(r.asset) != 0; }),
                    cue_rows_.end());
  }
  {
    std::lock_guard lock(models_m_);
    {
      std::lock_guard q(unknown_m_);
      unknown_.reset();
      unknown_gen_ = 0;
    }
    if (faces_) {
      for (std::int64_t a : gone) {
        (void)faces_->forget_asset(a);
        faces_scanned_.erase(a);
      }
    }
  }
  refresh_counts();
  post(MV_ADDON_EVENT_AI_ROOTS, static_cast<std::uint64_t>(id));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

std::uint32_t engine::folder_coverage(const std::string& dir) const {
  const std::string key = path_key(dir);
  std::lock_guard lock(status_m_);
  for (const root_row& r : roots_cache_) {
    const std::string rk = path_key(r.path);
    if (rk == key || (r.recursive && under(key, rk))) {
      auto it = root_counts_.find(r.id);
      const bool complete = it != root_counts_.end() && it->second.first > 0 &&
                            it->second.second >= it->second.first && r.last_scan_at != 0;
      return complete ? 2u : 1u;
    }
  }
  return 0;
}

void engine::note_folder_opened(const std::string& dir) {
  if (options_.read_only) return;
  const std::string key = path_key(dir);
  std::int64_t root = 0;
  {
    std::lock_guard lock(status_m_);
    for (const root_row& r : roots_cache_) {
      const std::string rk = path_key(r.path);
      if (rk == key || (r.recursive && under(key, rk))) root = r.id;
    }
  }
  {
    // Not work_m_: a host calls this on its UI thread, and claim holds
    // work_m_ across the database and the People lock. The next claim takes
    // it (workers ask at least every 500 ms).
    std::lock_guard lock(prefer_m_);
    prefer_next_ = key;
    prefer_due_ = true;
  }
  work_cv_.notify_all();
  if (root != 0) {
    std::lock_guard lock(control_m_);
    rescan_roots_.insert(root);
  }
  control_cv_.notify_all();
}

expected engine::clear_index() {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  // Off the UI thread now, so a second Clear can arrive while one runs.
  if (clearing_.exchange(true)) return err(status::busy);
  work_cv_.notify_all();
  bool idle = false;
  for (int i = 0; i < 1500; ++i) {  // ~30 s: workers abandon in-job waits
    {
      std::lock_guard lock(work_m_);
      if (busy_workers_ == 0) {
        idle = true;
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (!idle) {
    clearing_ = false;
    work_cv_.notify_all();
    return err(status::busy);
  }
  expected r = db_->clear();
  photos_root_ = 0;  // the roots went too
  photos_readable_ = false;
  if (photos_) photos_->observe(nullptr);
  {
    std::lock_guard lock(assets_m_);
    assets_.clear();
    asset_by_key_.clear();
  }
  store_.clear();
  sounds_.reset(sounds_.dim());
  meanings_.reset(meanings_.dim());
  {
    std::lock_guard lock(speech_m_);
    speech_rows_.clear();
    forget_speech_locked(nullptr);
    cue_rows_.clear();
  }
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    in_flight_.clear();
    queue_exhausted_ = false;
  }
  {
    // The people index hangs off the assets that just went.
    std::lock_guard lock(models_m_);
    {
      std::lock_guard q(unknown_m_);
      unknown_.reset();
      unknown_gen_ = 0;
    }
    if (faces_) {
      faces_.reset();
      faces_db::destroy(join(data_dir_, "faces.db"));
      if (faces_model_) {
        if (auto db = faces_db::open(join(data_dir_, "faces.db"), faces_model_->tuning(), faces_model_->dim(),
                                     faces_model_->spec_key())) {
          faces_ = std::move(*db);
        }
      }
      faces_scanned_.clear();
    }
  }
  index_full_ = false;
  clearing_ = false;
  work_cv_.notify_all();
  control_cv_.notify_all();
  refresh_counts();
  post(MV_ADDON_EVENT_AI_ROOTS);
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return r;
}

// ---- sharing an index (docs/design/17 "Sharing an index") ---------------------------------------

namespace {

std::string machine_label() {
#if defined(_WIN32)
  std::string os = "Windows";
#elif defined(__APPLE__) && !TARGET_OS_OSX
  std::string os = "iOS";
#elif defined(__APPLE__)
  std::string os = "macOS";
#else
  std::string os = "Linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
  return os + " arm64";
#else
  return os + " x64";
#endif
}

}  // namespace

result<std::uint64_t> engine::export_index(const std::string& dest, std::vector<std::int64_t> roots,
                                           std::uint32_t flags) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader runs no jobs
  if (dest.empty()) return err(status::invalid_arg);
  // The control loop runs the job, and it sleeps while the towers are held.
  // Before transfer_m_: the order is control_m_ -> transfer_m_.
  request_models();
  std::lock_guard lock(transfer_m_);
  if (!transfer_queue_.empty() || (transfer_.running && !transfer_.done)) return err(status::busy);
  transfer_job job;
  job.id = next_transfer_++;
  job.file = dest;
  job.roots = std::move(roots);
  job.flags = flags & (MV_AI_TRANSFER_PEOPLE | MV_AI_TRANSFER_THUMBS | MV_AI_TRANSFER_DOCUMENTS);
  transfer_ = transfer_view{};
  transfer_.id = job.id;
  transfer_.running = true;
  transfer_queue_.push_back(std::move(job));
  control_cv_.notify_all();
  return transfer_.id;
}

result<std::uint64_t> engine::import_index(const std::string& file, const std::string& map_json,
                                           std::uint32_t flags) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (file.empty()) return err(status::invalid_arg);
  const auto doc = json::parse(map_json, 4);
  if (!doc || doc->k != json::kind::array) return err(status::invalid_arg);
  transfer_job job;
  for (const json::value& v : doc->a) {
    const auto id = v.integer("id");
    const std::string* path = v.str("path");
    if (!id || !path || path->empty()) return err(status::invalid_arg);
    job.map.emplace_back(*id, *path);
  }
  if (job.map.empty()) return err(status::invalid_arg);
  request_models();  // as export_index
  std::lock_guard lock(transfer_m_);
  if (!transfer_queue_.empty() || (transfer_.running && !transfer_.done)) return err(status::busy);
  job.id = next_transfer_++;
  job.import = true;
  job.file = file;
  job.flags = flags & (MV_AI_TRANSFER_PEOPLE | MV_AI_TRANSFER_THUMBS | MV_AI_TRANSFER_DOCUMENTS);
  transfer_ = transfer_view{};
  transfer_.id = job.id;
  transfer_.import = true;
  transfer_.running = true;
  transfer_queue_.push_back(std::move(job));
  control_cv_.notify_all();
  return transfer_.id;
}

std::string engine::transfer_json() const {
  std::lock_guard lock(transfer_m_);
  json::writer w;
  w.begin_object();
  w.key("id").integer(static_cast<std::int64_t>(transfer_.id));
  w.key("kind").string(transfer_.import ? "import" : "export");
  w.key("running").boolean(transfer_.running && !transfer_.done);
  w.key("done").boolean(transfer_.done);
  w.key("status").integer(transfer_.status);
  w.key("fraction").number(transfer_.fraction);
  w.key("outcome");
  if (transfer_.outcome.empty()) {
    w.null();
  } else {
    w.raw(transfer_.outcome);
  }
  w.end_object();
  return w.take();
}

void engine::transfer_cancel() noexcept { transfer_cancel_ = true; }

// ---- Phone access (docs/plans/mobile.md §5, §6) ----------------------------------------

namespace {

std::string random_id() {
  std::random_device rd;
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (int i = 0; i < 32; ++i) out.push_back(kHex[rd() & 15u]);
  return out;
}

}  // namespace

// Where each shared file of a built generation comes from, beside it, so a
// generation that waits for the share can still be delivered after a restart.
static bool write_shared_list(const std::string& file, const std::vector<catalog::shared_file>& list) {
  json::writer w;
  w.begin_array();
  for (const catalog::shared_file& f : list) {
    w.begin_object();
    w.key("source").string(f.source);
    w.key("rel").string(f.rel);
    w.key("size").integer(static_cast<std::int64_t>(f.size));
    w.end_object();
  }
  w.end_array();
  std::ofstream out(fs_path(file), std::ios::binary | std::ios::trunc);
  out << w.str();
  out.flush();
  return static_cast<bool>(out);
}

static double wall_now() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void engine::load_phone_state() {
  std::ifstream in(fs_path(join(data_dir_, "phone/state.json")), std::ios::binary);
  if (!in) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  const auto doc = json::parse(ss.str(), 4);
  if (!doc || doc->k != json::kind::object) return;
  std::lock_guard lock(phone_m_);
  if (const std::string* s = doc->str("library_id")) phone_.library_id = *s;
  if (const std::string* s = doc->str("destination")) phone_.destination = *s;
  phone_.generation = static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("generation").value_or(0)));
  phone_.high_water = std::max(phone_.generation,
                               static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("high_water").value_or(0))));
  phone_.epoch = static_cast<std::uint64_t>(std::max<std::int64_t>(1, doc->integer("epoch").value_or(1)));
  if (const std::string* s = doc->str("fingerprint")) phone_.fingerprint = *s;
  phone_.published_unix = doc->integer("published").value_or(0);
  phone_.assets = static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("assets").value_or(0)));
  phone_.auto_on = doc->boolean("auto").value_or(true);
  phone_.waiting = static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("waiting").value_or(0)));
  phone_.waiting_assets = static_cast<std::uint64_t>(std::max<std::int64_t>(0, doc->integer("waiting_assets").value_or(0)));
  phone_.waiting_created = doc->integer("waiting_created").value_or(0);
  if (const std::string* s = doc->str("stamp")) phone_.stamp = *s;
  if (const std::string* s = doc->str("waiting_stamp")) phone_.waiting_stamp = *s;
  if (const std::string* s = doc->str("share_device")) phone_.share_device = *s;
  phone_.thumbs_left = doc->boolean("thumbs_left").value_or(false);
  if (const json::value* v = doc->find("last_attempt"); v && v->k == json::kind::number) phone_.last_attempt = v->d;
  if (const json::value* list = doc->find("kept_roots"); list && list->k == json::kind::array) {
    for (const json::value& v : list->a) {
      catalog::root_map m;
      m.id = v.integer("id").value_or(0);
      if (const std::string* x = v.str("path")) m.path = *x;
      if (const std::string* x = v.str("uuid")) m.uuid = *x;
      if (const std::string* x = v.str("share")) m.share = *x;
      if (const std::string* x = v.str("sub")) m.sub = *x;
      phone_.roots.push_back(std::move(m));
    }
  }
  if (const json::value* roots = doc->find("roots"); roots && roots->k == json::kind::object) {
    for (const auto& [key, v] : roots->o) {
      if (v.k == json::kind::string) phone_.root_ids[key] = v.s;
    }
  }
}

bool engine::save_phone_state() const {
  // One writer at a time, each writing what is current when it holds this: a
  // run that just ended and the next one may both save, and the older
  // snapshot must never land last (it could lower high_water).
  std::lock_guard saving(phone_save_m_);
  phone_view v;
  {
    std::lock_guard lock(phone_m_);
    v = phone_;
  }
  return write_phone_state(v);
}

// A run's last step: its state is on disk before anyone can see the run has
// ended, and the new state and the end appear together. Nothing of the run
// happens after `running` reads false, so whoever starts the next one may
// join this thread at once.
void engine::finish_phone(const std::function<void(phone_view&)>& change, const std::string& error) {
  std::lock_guard saving(phone_save_m_);
  phone_view v;
  {
    std::lock_guard lock(phone_m_);
    v = phone_;
  }
  change(v);
  (void)write_phone_state(v);
  std::lock_guard lock(phone_m_);
  change(phone_);
  phone_.running = false;
  phone_.phase.clear();
  phone_.error = error;
}

// The one way a publisher thread starts. The old thread is joined with no
// lock held: it may still take phone_m_ on its way out.
bool engine::start_phone_thread(const char* phase, const std::function<bool(const phone_view&)>& admit,
                                std::function<void()> body) {
  std::thread old;
  {
    std::lock_guard lock(phone_m_);
    if (phone_.running || phone_stopped_ || stopping_) return false;
    if (admit && !admit(phone_)) return false;
    phone_.running = true;
    phone_.fraction = 0;
    phone_.phase = phase;
    phone_.error.clear();
    phone_cancel_ = false;
    old = std::move(phone_thread_);
  }
  if (old.joinable()) old.join();  // it has ended: `running` was false
  // Made and stored under one hold of phone_m_: the new thread cannot end
  // (that takes phone_m_) before phone_thread_ owns it, so no other starter
  // can see it ended and find an empty slot to fill.
  std::lock_guard lock(phone_m_);
  if (phone_stopped_ || stopping_) {  // stop() came between: nothing starts now
    phone_.running = false;
    phone_.phase.clear();
    phone_.error = "cancelled";
    return false;
  }
  phone_thread_ = std::thread([this, run = std::move(body)] {
    if (options_.background_threads) platform::enter_background();  // §6: background only
    // Off the ABI's guard: nothing may leave this thread, or the app goes with it.
    try {
      run();
    } catch (...) {
      std::lock_guard done(phone_m_);
      phone_.running = false;
      phone_.phase.clear();
      phone_.error = "failed";
    }
    if (deps_.phone_thread_exit_hook) deps_.phone_thread_exit_hook();
  });
  if (deps_.phone_start_hook) deps_.phone_start_hook();  // tests: the thread exists, the slot is ours
  return true;
}

bool engine::write_phone_state(const phone_view& v) const {
  if (deps_.phone_save_hook) deps_.phone_save_hook();
  json::writer w;
  {
    w.begin_object();
    w.key("library_id").string(v.library_id);
    w.key("destination").string(v.destination);
    w.key("generation").integer(static_cast<std::int64_t>(v.generation));
    w.key("high_water").integer(static_cast<std::int64_t>(v.high_water));
    w.key("epoch").integer(static_cast<std::int64_t>(v.epoch));
    w.key("fingerprint").string(v.fingerprint);
    w.key("published").integer(v.published_unix);
    w.key("assets").integer(static_cast<std::int64_t>(v.assets));
    w.key("auto").boolean(v.auto_on);
    w.key("waiting").integer(static_cast<std::int64_t>(v.waiting));
    w.key("waiting_assets").integer(static_cast<std::int64_t>(v.waiting_assets));
    w.key("waiting_created").integer(v.waiting_created);
    w.key("stamp").string(v.stamp);
    w.key("waiting_stamp").string(v.waiting_stamp);
    w.key("thumbs_left").boolean(v.thumbs_left);
    w.key("share_device").string(v.share_device);
    w.key("last_attempt").number(v.last_attempt);
    w.key("kept_roots").begin_array();
    for (const catalog::root_map& m : v.roots) {
      w.begin_object();
      w.key("id").integer(m.id);
      w.key("path").string(m.path);
      w.key("uuid").string(m.uuid);
      w.key("share").string(m.share);
      w.key("sub").string(m.sub);
      w.end_object();
    }
    w.end_array();
    w.key("roots").begin_object();
    for (const auto& [key, uuid] : v.root_ids) w.key(key).string(uuid);
    w.end_object();
    w.end_object();
  }
  const std::string dir = join(data_dir_, "phone");
  std::error_code ec;
  std::filesystem::create_directories(fs_path(dir), ec);
  const std::string tmp = join(dir, "state.json.tmp");
  {
    std::ofstream out(fs_path(tmp), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << w.str();
    out.flush();
    if (!out) return false;
  }
  std::filesystem::rename(fs_path(tmp), fs_path(join(dir, "state.json")), ec);
  return !ec;
}

expected engine::phone_publish(const std::string& destination) {
  if (options_.read_only) return err(status::unsupported_format);
  if (destination.empty()) return err(status::invalid_arg);
  if (stopping_.load()) return err(status::cancelled);  // quitting: nothing new starts
  const bool started = start_phone_thread(
      "building",
      [&](const phone_view&) {
        phone_.destination = destination;  // under phone_m_, held by the caller
        return true;
      },
      [this, destination] { run_phone_publish(destination, false); });
  if (!started && stopping_.load()) return err(status::cancelled);
  return started ? expected{} : err(status::busy);
}

void engine::phone_cancel() noexcept {
  phone_cancel_ = true;
  // The person said stop: neither the next poll nor the next quiet scan undoes it at once.
  phone_cancelled_at_ =
      std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string engine::phone_json() const {
  // Local search's folders, for Phone access's "indexed" line on a backup folder
  // (docs/plans/mobile.md §10b.1, B7). Taken first: status_m_ is never held with phone_m_.
  std::vector<std::string> search_roots;
  {
    std::lock_guard roots(status_m_);
    for (const auto& r : roots_cache_) {
      if (r.enabled && r.recursive) search_roots.push_back(r.path);
    }
  }
  json::writer w;
  std::lock_guard lock(phone_m_);
  w.begin_object();
  w.key("running").boolean(phone_.running);
  w.key("phase").string(phone_.phase);
  w.key("fraction").number(phone_.fraction);
  w.key("error").string(phone_.error);
  w.key("destination").string(phone_.destination);
  w.key("generation").integer(static_cast<std::int64_t>(phone_.generation));
  w.key("fingerprint").string(phone_.fingerprint);
  w.key("published").integer(phone_.published_unix);
  w.key("assets").integer(static_cast<std::int64_t>(phone_.assets));
  w.key("waiting").integer(static_cast<std::int64_t>(phone_.waiting));
  w.key("auto").boolean(phone_.auto_on);
  w.key("runs").integer(static_cast<std::int64_t>(phone_.runs));
  w.key("thumbs_made").integer(static_cast<std::int64_t>(phone_.thumbs_made));
  w.key("thumbs_left").boolean(phone_.thumbs_left);
  w.key("needs_bytes").integer(static_cast<std::int64_t>(phone_.needs_bytes));
  w.key("deliver_attempts").integer(static_cast<std::int64_t>(phone_.deliver_attempts));
  // What the app's Phone access needs (docs/plans/phone-in-the-app.md): who
  // this library is, and the newest generation built here, for the nearby copy.
  w.key("library_id").string(phone_.library_id);
  w.key("epoch").integer(static_cast<std::int64_t>(phone_.epoch));
  if (const std::uint64_t newest = std::max(phone_.waiting, phone_.generation); newest != 0) {
    w.key("gen_dir").string(data_dir_ + "/phone/gen/" + std::to_string(newest));
  }
  w.key("search_roots").begin_array();
  for (const auto& p : search_roots) w.string(p);
  w.end_array();
  w.end_object();
  return w.take();
}

void engine::phone_publish_auto() {
  // The control thread: starting a thread is all it does here.
  std::string destination;
  {
    std::lock_guard lock(phone_m_);
    destination = phone_.destination;
  }
  (void)start_phone_thread("building", {}, [this, destination] { run_phone_publish(destination, true); });
}

void engine::phone_deliver_waiting() {
  (void)start_phone_thread("sending", [](const phone_view& v) { return v.waiting != 0; },
                           [this] { run_phone_deliver(); });
}

std::string engine::phone_stamp(std::span<const std::int64_t> roots) const {
  // What a generation would carry: its folders' rows and the people in them,
  // never `seen`, so a walk that finds nothing moves nothing here. Runs when a
  // scan has just ended, never on a timer.
  // "" while People is on and its database is not open yet: not comparable.
  bool people = false;
  {
    std::lock_guard lock(settings_m_);
    people = settings_.faces;
  }
  std::string names;
  {
    std::lock_guard lock(models_m_);
    if (people && !faces_) return {};
    if (faces_) names = faces_->people_stamp(db_->asset_ids_in(roots));
  }
  // #833: the set the catalogue would carry (the setting, its level, marks
  // and scores all move it), as a hash: never a path in the stamp.
  std::uint64_t flagged = 1469598103934665603ull;
  {
    std::lock_guard lock(sensitive_m_);
    for (const std::string& p : sensitive_paths_) {
      for (const char c : p) flagged = (flagged ^ static_cast<unsigned char>(c)) * 1099511628211ull;
      flagged = (flagged ^ 0xFFu) * 1099511628211ull;
    }
  }
  return db_->content_stamp(db_->meta("active_spec"), roots) + "|" + names + "|s" + std::to_string(flagged);
}

std::vector<std::int64_t> engine::phone_carried_roots() {
  std::vector<catalog::root_map> kept;
  std::string device;
  {
    std::lock_guard lock(phone_m_);
    kept = phone_.roots;
    device = phone_.share_device;
  }
  std::vector<std::int64_t> out;
  for (const root_row& r : db_->roots()) {
    if (!r.enabled || is_photos_key(r.path)) continue;
    bool on = std::any_of(kept.begin(), kept.end(), [&](const catalog::root_map& m) { return m.id == r.id; });
    if (!on && !device.empty()) {
      // A folder added since: asked once, and not at all while its volume is away.
      const std::string key = device + '\n' + r.path;  // another share is another question
      const auto known = phone_root_on_share_.find(key);
      if (known != phone_root_on_share_.end()) {
        on = known->second;
      } else if (auto v = host_.volume_of(r.path)) {
        on = device == std::string_view(v->device_key);
        phone_root_on_share_[key] = on;
      }
    }
    if (on) out.push_back(r.id);
  }
  std::sort(out.begin(), out.end());
  return out;
}

// The control loop's tick. Nothing here waits, and it adds no wakeup: the loop
// runs anyway. While nothing changed it is a lock and a few comparisons.
void engine::phone_tick(bool walked) {
  if (options_.read_only) return;
  std::uint64_t waiting = 0;
  std::string published_stamp;
  bool thumbs_left = false;
  double last_attempt = 0;
  bool running = false;
  {
    std::lock_guard lock(phone_m_);
    if (!phone_.auto_on || phone_.destination.empty()) return;
    if (phone_.generation == 0 && phone_.waiting == 0) return;  // never turned on
    running = phone_.running;
    waiting = phone_.waiting;
    // What is on its way counts: a change is against the newest generation built.
    published_stamp = waiting != 0 ? phone_.waiting_stamp : phone_.stamp;
    thumbs_left = phone_.thumbs_left;
    last_attempt = phone_.last_attempt;
  }
  const double t = now_s();
  bool idle = false;
  {
    std::lock_guard wl(work_m_);
    // The tag pass too: it is what dates a photo (taken_at). A generation built
    // before it ends dates the rest by mtime, which for files copied in today
    // is today, and the next one is an hour away (2026-11-29, a 2020 HEIC
    // shown on the phone as taken that day).
    idle = queue_exhausted_ && busy_workers_ == 0 && !tags_pending_.load();
  }
  // Noted even while a publish runs: its stamp was taken before this scan.
  if (walked) phone_check_ = true;
  if (!idle) {
    phone_was_busy_ = true;
    phone_quiet_since_ = 0;
    return;
  }
  if (phone_was_busy_) {
    phone_was_busy_ = false;
    phone_check_ = true;
  }
  if (running) return;
  if (phone_recheck_.exchange(false)) phone_check_ = true;
  if (phone_check_) {
    const std::string stamp = phone_stamp(phone_carried_roots());
    if (!stamp.empty()) {
      phone_check_ = false;
      phone_changed_ = stamp != published_stamp;
      if (phone_changed_) phone_quiet_since_ = t;
    }
  }
  const double now_wall = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
  if (now_wall - phone_cancelled_at_.load() < deps_.phone_min_interval_s) return;
  // Anything newer goes first: what it builds is what should arrive.
  const bool quiet = !phone_changed_ || (phone_quiet_since_ != 0 && t - phone_quiet_since_ >= deps_.phone_quiet_s);
  if ((phone_changed_ || thumbs_left) && quiet && now_wall - last_attempt >= deps_.phone_min_interval_s &&
      !power_state().on_battery) {  // as indexing: background work waits for power
    phone_changed_ = false;
    phone_publish_auto();
    return;
  }
  if (waiting != 0 && t >= phone_next_poll_ && !power_state().on_battery) {
    phone_next_poll_ = t + deps_.phone_share_poll_s;
    phone_deliver_waiting();
  }
}

result<std::vector<std::string>> engine::stored_place_matches(const std::string& place) {
  const std::string want = text::fold(place);
  if (want.size() < 2) return std::vector<std::string>{};
  const bool prefix = want.size() >= 4;
  std::unordered_map<std::string, bool> known;
  std::vector<std::string> out;
  db_->each_place([&](const std::string& path, const std::string& label) {
    auto [it, fresh] = known.try_emplace(label, false);
    if (fresh) {
      // As Places rules: a whole name of the label, or the start of one from
      // four letters; a point at sea is no place to look for.
      const std::string folded = text::fold(label);
      if (!folded.starts_with("at sea")) {
        std::size_t i = 0;
        while (i <= folded.size() && !it->second) {
          std::size_t end = folded.find(',', i);
          if (end == std::string::npos) end = folded.size();
          std::size_t a = i, b = end;
          while (a < b && folded[a] == ' ') ++a;
          while (b > a && folded[b - 1] == ' ') --b;
          const std::string_view part(folded.data() + a, b - a);
          it->second = part == want || (prefix && part.starts_with(want));
          i = end + 1;
        }
      }
    }
    if (it->second) out.push_back(path);
  });
  return out;
}

// A JPEG-512 for the catalogue: the viewer's when it has one, otherwise made
// now and stored nowhere, so a publish does not fill the viewer's cache.
result<std::vector<std::uint8_t>> engine::phone_thumb(const catalog::thumb_want& w) {
  if (auto hit = host_.thumbnail_jpeg(w.path, -1)) return hit;
  // A clip's tile is its poster, as export_thumb; a document's its first page.
  const std::int64_t ms = w.kind == static_cast<int>(asset_kind::video)
                              ? std::min<std::int64_t>(std::max<std::int64_t>(w.duration_ms, 0) / 10, 3000)
                              : w.kind == static_cast<int>(asset_kind::document) ? 0 : -1;
  if (ms >= 0) {
    if (auto hit = host_.thumbnail_jpeg(w.path, ms)) return hit;
  }
  if (stopping_ || phone_cancel_) return err(status::cancelled);
  if (host_.has_thumbnail_make()) return host_.thumbnail_make(w.path, ms);
  transfer::thumb_want t;  // an older host: its cache is the only way
  t.path = w.path;
  t.video = w.kind == static_cast<int>(asset_kind::video);
  t.duration_ms = w.duration_ms;
  return export_thumb(t, phone_cancel_);
}

void engine::fill_phone_thumbs(catalog::thumb_store& store, const std::vector<std::int64_t>& roots,
                               const std::string& destination, bool& left) {
  left = false;
  auto wants = store.missing(join(data_dir_, "index.db"), roots, host_.has_jpeg_shrink());
  if (!wants || wants->empty()) return;
  const auto cancelled = [this] { return stopping_.load() || phone_cancel_.load(); };
  catalog::thumb_fill_io io;
  io.jpeg512 = [this](const catalog::thumb_want& w) { return phone_thumb(w); };
  if (host_.has_jpeg_shrink()) {
    io.tiny = [this](std::span<const std::uint8_t> jpeg) {
      return host_.jpeg_shrink(jpeg, catalog::kTinyEdge, catalog::kTinyQuality);
    };
  }
  // As Import yields: for as long as the viewer wants the machine.
  io.yield = [this, cancelled] {
    while (!cancelled() && host_.should_yield()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  };
  io.share_present = [&destination] {
    std::error_code ec;
    return std::filesystem::is_directory(fs_path(destination), ec);
  };
  const catalog::control c{cancelled, [this](double f) {
                             std::lock_guard lock(phone_m_);
                             phone_.phase = "thumbnails";
                             phone_.fraction = f;
                           },
                           {}};
  auto done = store.fill(*wants, io, c, deps_.phone_thumb_budget_s);
  if (done) {
    std::lock_guard lock(phone_m_);
    phone_.thumbs_made += done->made;
  }
  left = !done || !done->complete;
}

result<std::vector<std::uint8_t>> engine::phone_key(bool make) {
  if (deps_.key_store) {
    auto store = deps_.key_store();
    return catalog::publisher_key(store.get(), nullptr, make);
  }
  auto store = driftwire::secrets::os_store(catalog::kPublisherService);
  auto legacy = driftwire::secrets::os_store(catalog::kLegacyService);
  return catalog::publisher_key(store.get(), legacy.get(), make);
}

// The share's library.json is the app's (Phone access writes it when the
// person chooses the folder, and follows a key's move). Signed with this key,
// its id is the one to publish under while nothing has been, and its epoch
// only ever goes forward. Whether anything changed (saved).
bool engine::adopt_phone_library(const std::string& destination, std::span<const std::uint8_t> public_key) {
  auto lib = catalog::read_library(destination);
  if (!lib || lib->public_key != catalog::to_hex(public_key)) return false;
  bool changed = false;
  {
    std::lock_guard lock(phone_m_);
    const bool never_published = phone_.generation == 0 && phone_.waiting == 0;
    if (lib->library_id == phone_.library_id) {
      if (lib->epoch > phone_.epoch) {
        phone_.epoch = lib->epoch;
        changed = true;
      }
    } else if (never_published || phone_.library_id.empty()) {
      phone_.library_id = lib->library_id;
      phone_.epoch = lib->epoch;
      changed = true;
    }
  }
  if (changed) (void)save_phone_state();
  return changed;
}

void engine::run_phone_publish(const std::string& destination, bool automatic) {
  const auto finish = [&](const std::string& why) {
    std::lock_guard lock(phone_m_);
    phone_.running = false;
    phone_.phase.clear();
    phone_.error = why;
  };
  const auto set_progress = [this](const char* phase, double f) {
    std::lock_guard lock(phone_m_);
    phone_.phase = phase;
    phone_.fraction = f;
  };
  std::string library_id;
  std::map<std::string, std::string> ids;
  std::vector<catalog::root_map> kept_roots;
  {
    std::lock_guard lock(phone_m_);
    if (phone_.library_id.empty()) phone_.library_id = random_id();
    library_id = phone_.library_id;
    ids = phone_.root_ids;
    kept_roots = phone_.roots;
    phone_.last_attempt =
        std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    ++phone_.runs;
  }
  const std::string active = db_->meta("active_spec");
  if (active.empty()) return finish("no_index");

  // The private key lives only in the OS's store. A build that has none (a
  // development build without the entitlement) cannot publish: a key made for
  // one run would be a new publisher to every phone next time.
  // The key is the app's Phone access's (catalogue/publisher.h), shared with it.
  auto signing = phone_key(true);
  if (!signing) return finish("no_key_store");
  const std::vector<std::uint8_t> secret = std::move(*signing);
  const std::vector<std::uint8_t> public_key = catalog::public_of(secret);
  if (public_key.empty()) return finish("no_key_store");
  {
    std::lock_guard lock(phone_m_);
    phone_.fingerprint = catalog::fingerprint(public_key);
  }
  if (adopt_phone_library(destination, public_key)) {
    std::lock_guard lock(phone_m_);
    library_id = phone_.library_id;
  }

  // Away is not an error yet: the Mac is carried. A library that has reached
  // the share before builds from what it knew then, and waits.
  std::optional<mv_addon_volume> there;
  if (auto v = host_.volume_of(destination)) there = *v;
  auto published = there ? catalog::published_generation(destination, library_id, public_key)
                         : result<std::uint64_t>(err(status::io));
  if (!published && published.error() == status::permission_denied) return finish("other_library");
  const bool reachable = there && published;
  if (!reachable && kept_roots.empty()) return finish("unreachable");

  std::vector<catalog::root_map> roots;
  if (reachable) {
    // Only what the NAS holds: a folder on this Mac's own disk, or the Photos
    // library, is nothing a phone could ever open from the share.
    for (const root_row& r : db_->roots()) {
      if (!r.enabled || is_photos_key(r.path)) continue;
      auto v = host_.volume_of(r.path);
      if (!v || std::string_view(v->device_key) != std::string_view(there->device_key)) continue;
      catalog::root_map m;
      m.id = r.id;
      m.path = r.path;
      const std::string key = std::to_string(r.id);
      auto it = ids.find(key);
      if (it == ids.end()) it = ids.emplace(key, random_id()).first;
      m.uuid = it->second;
      // "dev://me@nas.local/Photos": the share's name and nothing about who mounted it.
      std::string_view device(v->device_key);
      while (!device.empty() && (device.back() == '/' || device.back() == '\\')) device.remove_suffix(1);
      const std::size_t slash = device.find_last_of("/\\");
      m.share = std::string(slash == std::string_view::npos ? device : device.substr(slash + 1));
      std::string sub = r.path.substr(std::min(r.path.size(), std::string_view(v->root_utf8).size()));
      std::replace(sub.begin(), sub.end(), '\\', '/');
      while (!sub.empty() && sub.front() == '/') sub.erase(sub.begin());
      m.sub = std::move(sub);
      roots.push_back(std::move(m));
    }
  } else {
    const auto rows = db_->roots();
    for (const catalog::root_map& m : kept_roots) {
      const bool still = std::any_of(rows.begin(), rows.end(), [&](const root_row& r) { return r.id == m.id && r.enabled; });
      if (still) roots.push_back(m);
    }
  }
  if (roots.empty()) return finish("no_folders");

  // Stamped before the snapshot: what lands during the build is seen as a
  // change by the next quiet scan, never lost.
  std::vector<std::int64_t> carried;
  for (const catalog::root_map& r : roots) carried.push_back(r.id);
  std::sort(carried.begin(), carried.end());
  const std::string stamp = phone_stamp(carried);  // "" (People still loading) never reads as "the same"
  bool nothing_new = false;
  {
    std::lock_guard lock(phone_m_);
    nothing_new = automatic && stamp == (phone_.waiting != 0 ? phone_.waiting_stamp : phone_.stamp);
  }

  const std::string local = join(data_dir_, "phone/gen");
  std::uint64_t made_before = 0;
  {
    std::lock_guard lock(phone_m_);
    made_before = phone_.thumbs_made;
  }
  std::unique_ptr<catalog::thumb_store> thumbs;
  if (auto opened = catalog::thumb_store::open(join(data_dir_, "phone/thumbs"))) thumbs = std::move(*opened);
  bool thumbs_left = false;
  if (thumbs) {
    std::vector<std::int64_t> root_ids;
    for (const catalog::root_map& r : roots) root_ids.push_back(r.id);
    if (reachable) {
      (void)thumbs->reconcile(destination);
      fill_phone_thumbs(*thumbs, root_ids, destination, thumbs_left);
    }
  }
  std::uint64_t made_after = 0;
  {
    std::lock_guard lock(phone_m_);
    made_after = phone_.thumbs_made;
    if (reachable) phone_.thumbs_left = thumbs_left;  // away, nothing was tried: what was left still is
  }
  // An hourly run for thumbnails that made none has nothing to tell a phone.
  if (nothing_new && made_after == made_before) return finish(reachable ? "" : "unreachable");
  if (stopping_ || phone_cancel_) {
    (void)save_phone_state();
    return finish("cancelled");
  }
  if (thumbs) {
    if (const expected sealed = thumbs->seal(); !sealed) return finish("failed");
  }

  std::uint64_t generation = 0;
  std::uint64_t epoch = 1;
  {
    std::lock_guard lock(phone_m_);
    phone_.root_ids = ids;
    phone_.roots = roots;
    if (there) phone_.share_device = there->device_key;
    generation = std::max(phone_.high_water, published ? *published : 0) + 1;
    phone_.high_water = generation;  // saved below, before the NAS sees it
    epoch = phone_.epoch;
  }
  const catalog::control building{
      [this] { return stopping_.load() || phone_cancel_.load(); },
      [&](double f) { set_progress("building", f); },
      [this] {
        for (int i = 0; i < 500 && !stopping_ && !phone_cancel_ && host_.should_yield(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      },
  };
  catalog::build_options b;
  b.index_db = join(data_dir_, "index.db");
  b.out_dir = join(local, std::to_string(generation));
  b.library_id = library_id;
  b.generation = generation;
  b.epoch = epoch;
  b.created_unix = static_cast<std::int64_t>(std::time(nullptr));
  b.active_spec = active;
  b.labels_file = join(data_dir_, "labels.f32");
  bool people = false;
  // The Whisper this Mac reads `said:` from first (load_speech), so a phone
  // prefers the same transcript wherever a clip has two.
  std::string speech_spec;
  {
    std::lock_guard lock(models_m_);
    if (speech_.model) speech_spec = speech_.spec_key;
  }
  {
    json::writer w;
    std::lock_guard lock(settings_m_);
    w.begin_object();
    w.key("speech_spec").string(speech_spec);
    w.key("audio_files").boolean(settings_.audio_files);
    w.key("document_files").boolean(settings_.document_files);
    w.key("tier").string(settings_.tier);
    people = settings_.faces;
    w.key("faces").boolean(people);
    // #833: the phone blurs what this Mac blurs (the set below), and only
    // while the setting is on here.
    w.key("sensitive").boolean(settings_.sensitive);
    w.end_object();
    b.settings_json = w.take();
  }
  b.sensitive_paths = sensitive_paths();
  if (host_.has_jpeg_sensitive_blur()) {
    b.blur_tile = [this](std::span<const std::uint8_t> jpeg) { return host_.jpeg_sensitive_blur(jpeg); };
  }
  b.roots = roots;
  b.thumbs = thumbs.get();
  if (people) b.faces_db = join(data_dir_, "faces.db");
  if (people && host_.has_jpeg_face_crop()) {
    // From the JPEG-512 the desktop cuts its own cover from (face_thumb): the
    // viewer's, else one made now and stored nowhere. At most 320 px (a 104 pt
    // People circle at 3x), never more than the tile holds.
    b.face_cover = [this](const std::string& path, std::int64_t ms,
                          const std::array<float, 4>& box) -> result<std::vector<std::uint8_t>> {
      auto tile = host_.thumbnail_jpeg(path, ms);
      if (!tile) {
        if (stopping_ || phone_cancel_) return err(status::cancelled);
        tile = host_.thumbnail_make(path, ms);
      }
      if (!tile) return err(tile.error());
      return host_.jpeg_face_crop(*tile, box, 320, 85);
    };
  }
  b.place_labels = [this](std::span<const std::pair<double, double>> points) -> result<std::vector<std::string>> {
    std::vector<mv_addon_route_point> at;
    at.reserve(points.size());
    for (const auto& p : points) at.push_back({p.first, p.second});
    return host_.place_labels(at);
  };
  b.model_spec = active;
  if (deps_.text_tower_files) b.model_files = deps_.text_tower_files(active);
  auto built = catalog::build(b, building);
  if (!built) return finish(built.error() == status::cancelled ? "cancelled" : "failed");
  if (!write_shared_list(b.out_dir + ".shared.json", built->shared)) return finish("failed");

  // Only the newest waits: a phone gains nothing from an older one.
  {
    std::error_code ec;
    const std::string keep = std::to_string(generation);
    for (std::filesystem::directory_iterator it(fs_path(local), ec), end; !ec && it != end; it.increment(ec)) {
      const auto name = it->path().filename();
      if (name != fs_path(keep) && name != fs_path(keep + ".shared.json") && name != fs_path(keep + ".redacted")) {
        std::error_code e2;
        std::filesystem::remove_all(it->path(), e2);
      }
    }
  }
  const auto waits = [&](phone_view& v) {
    v.waiting = generation;
    v.waiting_stamp = stamp;
    v.waiting_assets = built->assets;
    v.waiting_created = b.created_unix;
    v.destination = destination;
  };
  // With the share away the run ends here: saved, then waiting and ended in one
  // step, so nobody sees it waiting while a publish still says busy.
  if (!reachable) return finish_phone(waits, "unreachable");
  {
    std::lock_guard lock(phone_m_);
    waits(phone_);
  }
  // The library's identity reaches this disk before it can reach the NAS: a
  // quit during the first delivery must not leave a folder this library no
  // longer recognises as its own.
  if (!save_phone_state()) return finish("failed");

  thumbs.reset();  // no database stays open across the copy
  deliver_phone_generation(secret, public_key, library_id, finish, set_progress);
}

void engine::run_phone_deliver() {
  const auto finish = [&](const std::string& why) {
    std::lock_guard lock(phone_m_);
    phone_.running = false;
    phone_.phase.clear();
    if (!why.empty() || phone_.error.empty()) phone_.error = why;
  };
  const auto set_progress = [this](const char* phase, double f) {
    std::lock_guard lock(phone_m_);
    phone_.phase = phase;
    phone_.fraction = f;
  };
  std::string library_id, destination, last_error;
  bool was_seen = true;
  std::uint64_t last_free = 0;
  double retry_at = 0;
  {
    std::lock_guard lock(phone_m_);
    library_id = phone_.library_id;
    destination = phone_.destination;
    was_seen = phone_.share_seen;
    last_free = phone_.last_free;
    retry_at = phone_.retry_at;
    last_error = phone_.deliver_error;
  }
  // The cheap question first: nothing else happens while the share is away.
  std::error_code ec;
  if (!std::filesystem::is_directory(fs_path(destination), ec)) {
    {
      std::lock_guard lock(phone_m_);
      phone_.share_seen = false;
    }
    return finish("unreachable");
  }
  auto v = host_.volume_of(destination);
  if (!v) return finish("unreachable");
  // The share came back, or room appeared: what stopped the last try may be gone.
  static constexpr std::uint64_t kRoomWorthRetrying = 64u << 20;
  const bool fresh = !was_seen || v->free_bytes >= last_free + kRoomWorthRetrying;
  {
    std::lock_guard lock(phone_m_);
    phone_.share_seen = true;
    phone_.last_free = v->free_bytes;
    if (fresh) {
      phone_.retry_at = 0;
      phone_.retries = 0;
      retry_at = 0;
    }
  }
  if (wall_now() < retry_at) return finish(last_error);

  auto secret = phone_key(false);
  if (!secret) return finish("no_key_store");
  const std::vector<std::uint8_t> public_key = catalog::public_of(*secret);
  if (public_key.empty()) return finish("no_key_store");
  if (adopt_phone_library(destination, public_key)) {
    std::lock_guard lock(phone_m_);
    library_id = phone_.library_id;
  }
  deliver_phone_generation(*secret, public_key, library_id, finish, set_progress);
}

void engine::note_phone_delivery_failed(const std::string& why) {
  std::lock_guard lock(phone_m_);
  phone_.deliver_error = why;
  phone_.retries = std::min(phone_.retries + 1, 16);
  phone_.retry_at = wall_now() + std::min(deps_.phone_retry_base_s * std::pow(2.0, phone_.retries - 1), 3600.0);
}

std::uint64_t engine::phone_bytes_needed(const std::string& gen_dir, const std::vector<catalog::shared_file>& shared,
                                         const std::string& destination) const {
  std::uint64_t need = 0;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(fs_path(gen_dir), ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e;
    const auto n = it->file_size(e);
    if (!e) need += static_cast<std::uint64_t>(n);
  }
  for (const catalog::shared_file& f : shared) {
    std::error_code e;
    if (!std::filesystem::exists(fs_path(destination + "/.mediaviewer/" + f.rel), e)) need += f.size;
  }
  return need;
}

void engine::deliver_phone_generation(const std::vector<std::uint8_t>& secret, const std::vector<std::uint8_t>& public_key,
                                      const std::string& library_id, const std::function<void(const std::string&)>& finish,
                                      const std::function<void(const char*, double)>& set_progress) {
  std::uint64_t generation = 0, epoch = 1, assets = 0;
  std::int64_t created = 0;
  std::string stamp, destination;
  {
    std::lock_guard lock(phone_m_);
    generation = phone_.waiting;
    epoch = phone_.epoch;
    stamp = phone_.waiting_stamp;
    assets = phone_.waiting_assets;
    created = phone_.waiting_created;
    destination = phone_.destination;
    ++phone_.deliver_attempts;
  }
  const std::string local = join(data_dir_, "phone/gen");
  const std::string gen_dir = join(local, std::to_string(generation));
  catalog::deliver_options d;
  d.gen_dir = gen_dir;
  d.destination = destination;
  d.library_id = library_id;
  d.generation = generation;
  d.epoch = epoch;
  d.public_key = public_key;
  d.secret_key = secret;
  d.now_unix = static_cast<std::int64_t>(std::time(nullptr));
  d.shared = catalog::read_shared_list(gen_dir + ".shared.json");
  const auto out_of_room = [&]() {
    auto v = host_.volume_of(destination);
    if (!v) return false;
    const std::uint64_t need = phone_bytes_needed(gen_dir, d.shared, destination);
    // A dead run's part folder is ours and deliver() removes it first: its room counts.
    std::uint64_t dead = 0;
    std::error_code ec;
    const std::string gen_root = destination + "/.mediaviewer/gen";
    for (std::filesystem::directory_iterator it(fs_path(gen_root), ec), end; !ec && it != end; it.increment(ec)) {
      if (it->path().extension() != ".part") continue;
      std::error_code e;
      for (std::filesystem::recursive_directory_iterator f(it->path(), e), stop; !e && f != stop; f.increment(e)) {
        std::error_code e3;
        if (!f->is_regular_file(e3) || e3) continue;
        const auto size = f->file_size(e3);
        if (!e3) dead += static_cast<std::uint64_t>(size);  // on error it is uintmax_t(-1)
      }
    }
    const std::uint64_t room = v->free_bytes + dead;
    {
      std::lock_guard lock(phone_m_);
      phone_.needs_bytes = room < need ? need : 0;
      phone_.last_free = v->free_bytes;
    }
    return room < need;
  };
  if (out_of_room()) {
    note_phone_delivery_failed("no_space");
    return finish("no_space");
  }
  d.retention_file = join(data_dir_, "phone/unused.json");
  d.arrivals_file = join(data_dir_, "phone/arrivals.json");
  d.make_directories = [this](const std::string& dir) { return host_.make_directories(dir); };
  d.copy = [this](const std::string& from, const std::string& to) {
    return host_.copy_verified(from, to, [this] { return stopping_.load() || phone_cancel_.load(); });
  };
  const catalog::control sending{
      [this] { return stopping_.load() || phone_cancel_.load(); },
      [&](double f) { set_progress("sending", f); },
      [this] {
        for (int i = 0; i < 500 && !stopping_ && !phone_cancel_ && host_.should_yield(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      },
  };
  if (const expected sent = catalog::deliver(d, sending); !sent) {
    if (sent.error() == status::cancelled) return finish("cancelled");
    if (out_of_room()) {
      note_phone_delivery_failed("no_space");
      return finish("no_space");
    }
    if (sent.error() == status::not_found || sent.error() == status::invalid_arg) {
      // A pack on neither side, or the share is ahead of this number: this
      // generation can never land. The next run builds another.
      phone_recheck_ = true;  // the next tick compares, and a new build follows
      return finish_phone(
          [](phone_view& v) {
            v.waiting = 0;
            v.waiting_stamp.clear();
            v.stamp.clear();
          },
          "unreachable");
    }
    const std::string why = sent.error() == status::permission_denied ? "other_library" : "unreachable";
    note_phone_delivery_failed(why);
    return finish(why);
  }
  if (auto store = catalog::thumb_store::open(join(data_dir_, "phone/thumbs"))) (void)(*store)->delivered();
  // The share has it: saved, then the new generation and the end of the run
  // appear together, so a publish asked for the moment it shows is never busy.
  (void)finish;
  finish_phone(
      [&](phone_view& v) {
        v.generation = generation;
        v.published_unix = created;
        v.assets = assets;
        v.waiting = 0;
        v.stamp = stamp;
        v.waiting_stamp.clear();
        v.retries = 0;
        v.retry_at = 0;
        v.deliver_error.clear();
        v.needs_bytes = 0;
      },
      "");
}

void engine::set_transfer_progress(double f) {
  {
    std::lock_guard lock(transfer_m_);
    // At most every 2 %: the chrome polls status on the event.
    if (f < 1.0 && f - transfer_.fraction < 0.02) return;
    transfer_.fraction = std::clamp(f, 0.0, 1.0);
  }
  post(MV_ADDON_EVENT_AI_STATUS);
}

engine::spec_plan engine::plan_specs(const std::string& file_picture) {
  spec_plan p;
  const std::string active = db_->meta("active_spec");
  const bool fresh = active.empty() || db_->count(active).frames == 0;
  std::string build, sound, speech;
  {
    std::lock_guard lock(models_m_);
    build = build_.meta.spec_key;
    sound = sound_.spec_key;
    speech = speech_.spec_key;
  }
  if (!fresh) p.specs.insert(active);
  if (!build.empty()) p.specs.insert(build);
  if (!sound.empty()) p.specs.insert(sound);
  if (!speech.empty()) p.specs.insert(speech);
  if (file_picture.empty()) return p;
  if (p.specs.count(file_picture)) {
    p.picture = file_picture;
    return p;
  }
  // An empty index here takes the file's tower when the pack carries it: the
  // point of importing is not to embed the library again.
  if (fresh && deps_.qualities && deps_.clip_spec) {
    for (std::uint32_t q : deps_.qualities()) {
      if (deps_.clip_spec(q) == file_picture) {
        p.adopt = q;
        p.picture = file_picture;
        p.specs.insert(file_picture);
        return p;
      }
    }
  }
  // Still loading (a Core ML first compile takes minutes): nothing is known
  // yet, and the import itself runs after the load, where it is decided again.
  p.why_not = !build.empty() ? "model" : models_failed_ ? "no_models" : "loading";
  return p;
}

result<std::string> engine::inspect_export(const std::string& file) {
  MV_TRY(transfer::file_info f, transfer::inspect(file));
  const spec_plan plan = plan_specs(f.picture_spec);
  std::string model;
  if (deps_.qualities && deps_.clip_spec && deps_.model_name) {
    for (std::uint32_t q : deps_.qualities()) {
      if (deps_.clip_spec(q) == f.picture_spec) model = deps_.model_name(q);
    }
  }
  bool people_ready = false, people_match = false;
  {
    std::lock_guard lock(models_m_);
    people_ready = faces_ && faces_model_;
    people_match = people_ready && faces_model_->spec_key() == f.face_spec;
  }
  json::writer w;
  w.begin_object();
  w.key("version").integer(f.version);
  w.key("created").integer(f.created);
  w.key("from").string(f.from);
  w.key("model").string(model);
  w.key("picture_usable").boolean(!plan.picture.empty());
  w.key("adopt_quality").integer(plan.adopt);
  w.key("why_not").string(plan.why_not);
  w.key("people");
  if (f.faces) {
    w.begin_object();
    w.key("faces").integer(static_cast<std::int64_t>(f.face_count));
    w.key("people").integer(static_cast<std::int64_t>(f.people));
    w.key("ready").boolean(people_ready);
    w.key("match").boolean(people_match);
    w.end_object();
  } else {
    w.null();
  }
  w.key("thumbs").integer(static_cast<std::int64_t>(f.thumbs ? f.thumb_count : 0));
  // #354 D3 (v2): documents and their text; usable here while documents are
  // shown, their vectors while the same text model is loaded.
  w.key("documents");
  if (f.documents) {
    std::string docs_spec;
    {
      std::lock_guard lock(models_m_);
      docs_spec = docs_.spec_key;
    }
    w.begin_object();
    w.key("count").integer(static_cast<std::int64_t>(f.document_count));
    w.key("shown").boolean(document_files_.load());
    w.key("meaning_match").boolean(!f.docs_spec.empty() && f.docs_spec == docs_spec);
    w.end_object();
  } else {
    w.null();
  }
  w.key("roots").begin_array();
  for (const transfer::file_root& r : f.roots) {
    w.begin_object();
    w.key("id").integer(r.id);
    w.key("name").string(r.name);
    w.key("path").string(r.path);
    w.key("recursive").boolean(r.recursive);
    w.key("assets").integer(static_cast<std::int64_t>(r.assets));
    bool exists = false;
    if (!r.path.empty()) {
      const auto st = host_.stat(r.path);
      exists = st && st->is_directory;
    }
    w.key("exists").boolean(exists);
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

void engine::run_transfer(transfer_job job) {
  transfer_cancel_ = false;
  mv::status st = mv::status::ok;
  std::string outcome = job.import ? run_import(job, st) : run_export(job, st);
  {
    std::lock_guard lock(transfer_m_);
    if (transfer_.id == job.id) {
      transfer_.done = true;
      transfer_.running = false;
      transfer_.status = static_cast<std::int32_t>(st);
      transfer_.fraction = st == status::ok ? 1.0 : transfer_.fraction;
      transfer_.outcome = std::move(outcome);
    }
  }
  if (job.import) {
    post(MV_ADDON_EVENT_AI_ROOTS);
    post(MV_ADDON_EVENT_AI_PEOPLE);
  }
  post(MV_ADDON_EVENT_AI_STATUS);
}

std::string engine::run_export(const transfer_job& job, mv::status& st) {
  transfer::export_options o;
  o.index_db = db_->path();
  o.faces_db = join(data_dir_, "faces.db");
  o.roots = job.roots;
  o.faces = (job.flags & MV_AI_TRANSFER_PEOPLE) != 0;
  o.thumbs = (job.flags & MV_AI_TRANSFER_THUMBS) != 0;
  // #354 D3: documents (and so their text) only when ticked, and shown here.
  o.documents = (job.flags & MV_AI_TRANSFER_DOCUMENTS) != 0 && document_files_.load();
  o.from = machine_label();
  {
    std::lock_guard lock(models_m_);
    o.picture_spec = answer_.meta.spec_key;
    // People's vectors only travel with the model that made them.
    if (faces_ && faces_model_) o.face_spec = faces_model_->spec_key();
    if (docs_.model) o.docs_spec = docs_.spec_key;
  }
  if (o.picture_spec.empty()) o.picture_spec = db_->meta("active_spec");
  if (o.face_spec.empty()) o.faces = false;
  if (o.thumbs && host_.has_thumbnail_bytes()) {
    o.thumb = [this](const transfer::thumb_want& w) { return export_thumb(w, transfer_cancel_); };
  }
  transfer::control c{&transfer_cancel_, [this](double f) { set_transfer_progress(f); }};
  auto r = transfer::write(job.file, o, c);
  if (!r) {
    st = r.error();
    return {};
  }
  json::writer w;
  w.begin_object();
  w.key("roots").integer(static_cast<std::int64_t>(r->roots));
  w.key("assets").integer(static_cast<std::int64_t>(r->assets));
  w.key("frames").integer(static_cast<std::int64_t>(r->frames));
  w.key("speech").integer(static_cast<std::int64_t>(r->speech));
  w.key("passages").integer(static_cast<std::int64_t>(r->passages));
  w.key("passage_vecs").integer(static_cast<std::int64_t>(r->passage_vecs));
  w.key("documents_included").boolean(o.documents);
  w.key("faces").integer(static_cast<std::int64_t>(r->faces));
  w.key("people").integer(static_cast<std::int64_t>(r->people));
  w.key("people_included").boolean(o.faces);
  w.key("thumbs").integer(static_cast<std::int64_t>(r->thumbs));
  w.key("thumbs_missing").integer(static_cast<std::int64_t>(r->thumbs_missing));
  w.key("bytes").integer(static_cast<std::int64_t>(r->bytes));
  w.end_object();
  return w.take();
}

result<std::vector<std::uint8_t>> engine::export_thumb(const transfer::thumb_want& w, const std::atomic<bool>& cancel) {
  if (auto hit = host_.thumbnail_jpeg(w.path, w.pts_ms)) return hit;
  // Never made here (the file or moment was never on screen): made now, as
  // the viewer and a result tile would, between the viewer's busy spells.
  for (int i = 0; i < 500 && !stopping_ && !cancel && host_.should_yield(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (stopping_ || cancel) return err(status::cancelled);
  if (w.pts_ms < 0 && !w.video) {
    if (auto made = host_.thumbnail(w.path); !made) return err(made.error());
    return host_.thumbnail_jpeg(w.path, -1);
  }
  // A clip's own tile is its poster: the frame the viewer's poster lands near
  // (10 % in, at most 3 s), kept as a moment row. The viewer's poster row is
  // the viewer's to make.
  const std::int64_t ms =
      w.pts_ms >= 0 ? w.pts_ms : std::min<std::int64_t>(std::max<std::int64_t>(w.duration_ms, 0) / 10, 3000);
  if (w.pts_ms < 0) {
    if (auto hit = host_.thumbnail_jpeg(w.path, ms)) return hit;
  }
  MV_TRY(rgb_frame f, host_.video_frame(w.path, ms, 512));
  if (auto made = host_.moment_thumbnail(w.path, ms, &f); !made) return err(made.error());
  return host_.thumbnail_jpeg(w.path, ms);
}

std::string engine::run_import(const transfer_job& job, mv::status& st) {
  auto info = transfer::inspect(job.file);
  if (!info) {
    st = info.error();
    return {};
  }
  // Indexing waits, as for Clear: in-flight work lands first, and nothing
  // claims an asset while its rows change underneath.
  transferring_ = true;
  for (int i = 0; i < 300; ++i) {
    {
      std::lock_guard lock(work_m_);
      if (busy_workers_ == 0) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const spec_plan plan = plan_specs(info->picture_spec);
  std::vector<transfer::root_target> targets;
  for (const auto& [file_root, dir] : job.map) {
    const auto r = std::find_if(info->roots.begin(), info->roots.end(),
                                [&](const transfer::file_root& x) { return x.id == file_root; });
    if (r == info->roots.end()) continue;
    // The folder here joins (or is) a remembered root, like "Index this folder".
    auto local = index_folder(dir, r->recursive);
    if (!local) continue;
    if (r->media != 0) (void)db_->set_root_media(*local, r->media);
    targets.push_back(transfer::root_target{file_root, dir, *local});
  }
  if (targets.empty()) {
    transferring_ = false;
    work_cv_.notify_all();
    st = status::invalid_arg;
    return {};
  }
  transfer::control c{&transfer_cancel_, [this](double f) { set_transfer_progress(f); }};
  std::vector<transfer::imported_asset> assets;
  transfer::import_counts n;
  // #354 D3: documents (text, page pictures, meaning) when ticked and shown here.
  std::set<std::string> specs = plan.specs;
  if ((job.flags & MV_AI_TRANSFER_DOCUMENTS) && document_files_.load()) {
    specs.insert(kDocTextSpec);
    std::lock_guard lock(models_m_);
    if (!build_.meta.spec_key.empty()) specs.insert(doc_page_spec(build_.meta.spec_key));
    if (!plan.picture.empty()) specs.insert(doc_page_spec(plan.picture));
    if (docs_.model) specs.insert(docs_.spec_key);
  }
  expected r = db_->with_connection([&](sqlite3* db) {
    return transfer::import_index(db, job.file, targets, specs, assets, n, c);
  });
  std::string people_why;
  bool adopted = false;
  if (r) {
    if (plan.adopt != 0 && n.frames > 0) {
      // This index was empty: it takes the file's Quality, and its vectors
      // answer from now on (no migration, nothing embedded again).
      {
        std::lock_guard lock(settings_m_);
        settings_.quality = plan.adopt;
      }
      save_settings();
      (void)db_->set_meta("active_spec", plan.picture);
      // Workers wait for the new tower (the next loop's load): the old one
      // would embed the imported assets again under its own spec.
      loading_ = true;
      reload_models_ = true;
      adopted = true;
    } else if (!plan.picture.empty() && n.frames > 0) {
      const std::string active = db_->meta("active_spec");
      std::string answering;
      {
        std::lock_guard lock(models_m_);
        answering = answer_.meta.spec_key;
      }
      // An empty index whose tower is the file's: the file's vectors are it.
      if (active.empty() || (active != plan.picture && db_->count(active).frames == 0)) {
        (void)db_->set_meta("active_spec", plan.picture);
        if (answering != plan.picture) {
          loading_ = true;
          reload_models_ = true;
        }
      }
    }
    if ((job.flags & MV_AI_TRANSFER_PEOPLE) && info->faces) {
      bool on;
      {
        std::lock_guard lock(settings_m_);
        on = settings_.faces;
      }
      bool open;
      {
        std::lock_guard lock(models_m_);
        open = faces_ && faces_model_;
      }
      if (!open) {
        // Importing People turns People on (the checkbox said so).
        settings s;
        {
          std::lock_guard lock(settings_m_);
          settings_.faces = true;
          s = settings_;
        }
        if (!on) save_settings();
        faces_parts people = open_faces_parts(s);
        std::lock_guard lock(models_m_);
        if (people.model) {
          faces_model_ = std::move(people.model);
          faces_ = std::move(people.db);
          faces_scanned_ = std::move(people.scanned);
          publish_pieces_locked();
        }
      }
      std::lock_guard lock(models_m_);
      if (!faces_ || !faces_model_) {
        people_why = "no_piece";
      } else if (faces_model_->spec_key() != info->face_spec) {
        people_why = "model";
      } else {
        const std::string spec = faces_model_->spec_key();
        (void)faces_->import_with([&](sqlite3* fdb) {
          return transfer::import_faces(fdb, job.file, spec, assets, n, c);
        });
        faces_scanned_.clear();
        for (std::int64_t a : faces_->scanned_assets(spec)) faces_scanned_.insert(a);
      }
    }
    if ((job.flags & MV_AI_TRANSFER_THUMBS) && info->thumbs && host_.has_thumbnail_bytes()) {
      transfer::thumb_io io;
      io.stat = [this](const std::string& path, std::int64_t& mtime, std::uint64_t& size) {
        auto s = host_.stat(path);
        if (!s || s->is_directory) return false;
        mtime = s->mtime;
        size = s->size;
        return true;
      };
      io.store = [this](const std::string& path, std::int64_t pts_ms, std::span<const std::uint8_t> jpeg) {
        return host_.store_thumbnail_jpeg(path, pts_ms, jpeg);
      };
      io.yield = [this] {
        for (int i = 0; i < 500 && !stopping_ && host_.should_yield(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      };
      if (const expected thumbs = transfer::import_thumbs(job.file, assets, io, n, c);
          !thumbs && thumbs.error() != status::cancelled) {
        n.thumbs_damaged = true;
      }
    }
  } else {
    st = r.error();
  }
  // Whatever committed, every in-memory view comes from the rows again, and
  // the folders are rescanned: a file that differs here is indexed again.
  reload_from_db();
  transferring_ = false;
  work_cv_.notify_all();
  {
    std::lock_guard lock(control_m_);
    for (const transfer::root_target& t : targets) rescan_roots_.insert(t.local_root);
  }
  if (!r) return {};
  json::writer w;
  w.begin_object();
  w.key("assets").integer(static_cast<std::int64_t>(n.assets));
  w.key("added").integer(static_cast<std::int64_t>(n.added));
  w.key("replaced").integer(static_cast<std::int64_t>(n.replaced));
  w.key("kept").integer(static_cast<std::int64_t>(n.kept));
  w.key("frames").integer(static_cast<std::int64_t>(n.frames));
  w.key("speech").integer(static_cast<std::int64_t>(n.speech));
  w.key("passages").integer(static_cast<std::int64_t>(n.passages));
  w.key("passage_vecs").integer(static_cast<std::int64_t>(n.passage_vecs));
  w.key("skipped_rows").integer(static_cast<std::int64_t>(n.skipped_rows));
  w.key("picture_usable").boolean(!plan.picture.empty());
  w.key("why_not").string(plan.why_not);
  w.key("adopted_quality").integer(adopted ? plan.adopt : 0);
  w.key("faces").integer(static_cast<std::int64_t>(n.faces));
  w.key("people_new").integer(static_cast<std::int64_t>(n.people_new));
  w.key("people_joined").integer(static_cast<std::int64_t>(n.people_joined));
  w.key("people_why").string(people_why);
  w.key("thumbs").integer(static_cast<std::int64_t>(n.thumbs));
  w.key("thumbs_skipped").integer(static_cast<std::int64_t>(n.thumbs_skipped));
  w.key("thumbs_damaged").boolean(n.thumbs_damaged);
  w.end_object();
  return w.take();
}

void engine::reload_from_db() {
  {
    std::lock_guard lock(assets_m_);
    assets_.clear();
    asset_by_key_.clear();
    motion_by_key_.clear();
    for (asset_row& a : db_->all_assets()) {
      asset_meta m;
      m.key = path_key(a.path);
      m.dir_key = key_parent(m.key);
      m.path = std::move(a.path);
      m.kind = a.kind;
      m.root = a.root_id;
      m.mtime = a.mtime;
      m.cloud = a.cloud;
      asset_by_key_[m.key] = a.id;
      const std::int64_t id = a.id;
      auto& placed = assets_.emplace(id, std::move(m)).first->second;
      set_motion_locked(id, placed, a.motion, a.motion_cloud);
    }
  }
  // Their tags (and so their date taken) as the index holds them.
  (void)db_->each_tags([this](const asset_tags& t) { adopt_tags(t); });
  std::string active, sound_spec, speech_spec;
  std::uint32_t dim = 0, sound_dim = 0;
  {
    std::lock_guard lock(models_m_);
    active = answer_.meta.spec_key;
    dim = answer_.meta.dim;
    if (sound_.model) {
      sound_spec = sound_.spec_key;
      sound_dim = sound_.dim;
    }
    if (speech_.model) speech_spec = speech_.spec_key;
  }
  if (!active.empty()) {
    begin_answer_swap();
    load_vectors(active, dim);
    end_answer_swap();
    load_labels();  // the reset dropped them; labels.f32 has this tower's
  }
  if (!sound_spec.empty()) {
    sounds_.reset(sound_dim);
    (void)db_->each_frame(sound_spec, [&](const frame_out& f) {
      sounds_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
    });
  }
  if (!speech_spec.empty()) load_speech(speech_spec);
  {
    // #354 D3: passage vectors the import brought.
    std::string docs_spec;
    std::uint32_t docs_dim = 0;
    {
      std::lock_guard lock(models_m_);
      if (docs_.model) {
        docs_spec = docs_.spec_key;
        docs_dim = docs_.dim;
      }
    }
    if (!docs_spec.empty()) {
      meanings_.reset(docs_dim);
      (void)db_->each_passage_vec(docs_spec, [&](const frame_out& f) {
        meanings_.add(f.asset_id, f.pts_ms, f.generic, f.scale, f.emb);
      });
    }
  }
  load_cues();
  {
    std::lock_guard lock(work_m_);
    queue_.clear();
    queue_exhausted_ = false;
  }
  refresh_counts();
}

// ---- search ---------------------------------------------------------------------------------------

void engine::search_loop() {
  while (true) {
    search_job job;
    {
      std::unique_lock lock(search_m_);
      search_cv_.wait(lock, [this] { return stopping_.load() || !search_queue_.empty(); });
      if (stopping_) return;
      job = std::move(search_queue_.front());
      search_queue_.pop_front();
    }
    auto st = std::make_shared<search_state>();
    try {
      job.run(*st);
    } catch (...) {
      st->rows.clear();
    }
    st->done = true;
    std::size_t n = st->rows.size();
    {
      std::lock_guard lock(search_m_);
      searches_[job.id] = std::move(st);
      // Keep the last few: a chrome holds one or two at a time.
      while (searches_.size() > 24) searches_.erase(searches_.begin());
    }
    search_cv_.notify_all();
    post(MV_ADDON_EVENT_AI_SEARCH_DONE, job.id, static_cast<std::int64_t>(n));
  }
}

std::uint64_t engine::submit(std::function<void(search_state&)> run) {
  std::lock_guard lock(search_m_);
  const std::uint64_t id = next_search_++;
  search_queue_.push_back(search_job{id, std::move(run)});
  search_cv_.notify_all();
  return id;
}

bool engine::wait_search(std::uint64_t id, int ms) {
  std::unique_lock lock(search_m_);
  return search_cv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return searches_.count(id) != 0; });
}

std::shared_ptr<std::set<std::int64_t>> engine::scope_assets(const std::string& scope_dir, std::uint32_t scope,
                                                             std::uint32_t kinds, std::int64_t from_unix,
                                                             std::int64_t to_unix) const {
  const std::string key = scope_dir.empty() ? std::string() : path_key(scope_dir);
  if ((kinds & MV_AI_KIND_ALL) == 0) kinds |= MV_AI_KIND_ALL;
  // #355: no audio result while "audio_files" is off, from the moment it is
  // turned off (its rows go on the control thread after).
  if (!audio_files_.load()) kinds &= ~MV_AI_KIND_AUDIO;
  // #354: documents likewise, and none from a folder whose Documents choice
  // is Off (its rows go with the walk that follows the change).
  if (!document_files_.load()) kinds &= ~MV_AI_KIND_DOCUMENTS;
  std::set<std::int64_t> docs_off;
  if (kinds & MV_AI_KIND_DOCUMENTS) {
    std::lock_guard lock(status_m_);
    for (const root_row& r : roots_cache_) {
      if (docs_level(r.docs) == 0) docs_off.insert(r.id);
    }
  }
  // A snapshot of the qualifying assets, so the scan never takes assets_m_.
  auto allowed = std::make_shared<std::set<std::int64_t>>();
  {
    std::lock_guard lock(assets_m_);
    for (const auto& [id, m] : assets_) {
      if (!(kind_bit(m.kind) & kinds)) continue;
      if (m.kind == asset_kind::document && docs_off.count(m.root)) continue;
      // #404: the date taken when the tags gave one, else the file's time.
      const std::int64_t when = m.when();
      if (when < from_unix || when >= to_unix) continue;
      if (scope != MV_AI_SCOPE_ALL && !key.empty()) {
        if (scope == MV_AI_SCOPE_FOLDER && m.dir_key != key) continue;
        if (scope == MV_AI_SCOPE_TREE && m.dir_key != key && !under(m.dir_key, key)) continue;
      }
      allowed->insert(id);
    }
  }
  return allowed;
}

std::function<bool(std::int64_t)> engine::scope_filter(const std::string& scope_dir, std::uint32_t scope,
                                                       std::uint32_t kinds) const {
  auto allowed = scope_assets(scope_dir, scope, kinds);
  return [allowed](std::int64_t a) { return allowed->count(a) != 0; };
}

void engine::add_row(search_state& st, std::int64_t asset, std::int64_t pts_ms, float score, float rank,
                     std::uint32_t match, std::string snippet) const {
  st.moments[asset].push_back({pts_ms, score});
  if (auto it = st.row_of.find(asset); it != st.row_of.end()) {
    result_row& r = st.rows[it->second];
    ++r.more;
    r.match |= match;
    if (rank > r.rank) {  // a better moment of the same clip leads
      if ((r.pts_ms < 0) != (pts_ms < 0)) {
        // #407: a Live Photo's still and its movie's moment open different files.
        std::lock_guard lock(assets_m_);
        row_target_locked(asset, pts_ms, r.path, r.kind);
      }
      r.pts_ms = pts_ms;
      r.score = score;
      r.rank = rank;
      if (!snippet.empty()) r.snippet = std::move(snippet);
    } else if (r.snippet.empty() && !snippet.empty()) {
      r.snippet = std::move(snippet);
    }
    return;
  }
  if (st.rows.size() >= 1000) return;
  result_row r;
  r.asset = asset;
  r.pts_ms = pts_ms;
  r.score = score;
  r.rank = rank;
  r.match = match;
  r.snippet = std::move(snippet);
  {
    std::lock_guard lock(assets_m_);
    if (assets_.find(asset) == assets_.end()) return;
    row_target_locked(asset, pts_ms, r.path, r.kind);
  }
  st.row_of[asset] = st.rows.size();
  st.rows.push_back(std::move(r));
}

void engine::group(search_state& st, const std::vector<vector_store::hit>& hits, bool text,
                   float query_margin, std::uint32_t match, bool stands_out) const {
  if (hits.empty()) return;
  if (text) {
    // "Nothing found" (PR 20 calibration): a query that no top-ten row beats
    // the generic prompts by `query_margin` describes nothing in the index,
    // unless its best assets stand out from the rest (`stands_out`): a
    // one-word subject ("dog") sits close to "a photo." and misses the margin
    // while ranking correctly (2026-09-27, docs/design/17).
    float best = -1;
    for (std::size_t i = 0; i < hits.size() && i < 10; ++i) {
      best = std::max(best, hits[i].score - hits[i].generic);
    }
    if (best < query_margin && !stands_out) return;
  }
  for (const vector_store::hit& h : hits) {
    // Across models the cosines are not comparable; the margin over each
    // model's own generic prompts is (in units of the 0.1 a strong match gets).
    const float rank = text ? (h.score - h.generic) / 0.1f : h.score;
    add_row(st, h.asset, h.pts_ms, h.score, rank, match, {});
  }
}

void engine::finish(search_state& st) {
  // An exact tie (a photo and a clip's frame of the same look) goes by asset,
  // not by the order the vectors were loaded: the app's matrix grows in
  // commit order, a reader's loads from the database, and the two must rank
  // alike (docs/design/23).
  std::sort(st.rows.begin(), st.rows.end(), [](const result_row& a, const result_row& b) {
    if (a.rank != b.rank) return a.rank > b.rank;
    return a.asset != b.asset ? a.asset < b.asset : a.pts_ms < b.pts_ms;
  });
  st.row_of.clear();
  for (auto& [asset, list] : st.moments) std::sort(list.begin(), list.end());
}

void engine::newest_first(search_state& st, const std::set<std::int64_t>& allowed) {
  struct dated {
    std::int64_t when;
    std::string path;
    std::int64_t asset;
    bool photos;
  };
  std::vector<dated> rows;
  {
    std::lock_guard lock(assets_m_);
    rows.reserve(allowed.size());
    for (std::int64_t a : allowed) {
      if (auto it = assets_.find(a); it != assets_.end()) {
        rows.push_back({it->second.when(), it->second.path, a, !it->second.taken_at && is_photos_key(it->second.path)});
      }
    }
  }
  {
    // A Photos item whose tags are not read yet: its creationDate from the
    // last enumeration, never the index's mtime (the item's edit time).
    std::lock_guard lock(photos_tags_m_);
    for (dated& d : rows) {
      if (!d.photos) continue;
      if (auto p = photos_tags_.find(d.path); p != photos_tags_.end() && p->second.created != 0) {
        d.when = p->second.created;
      }
    }
  }
  std::sort(rows.begin(), rows.end(), [](const dated& a, const dated& b) {
    if (a.when != b.when) return a.when > b.when;
    return a.asset < b.asset;  // not the path: a phone's are not this machine's
  });
  // A result list holds at most 1,000 rows (add_row).
  if (rows.size() > 1000) rows.resize(1000);
  for (std::size_t i = 0; i < rows.size(); ++i) {
    add_row(st, rows[i].asset, -1, 0, static_cast<float>(rows.size() - i), 0, {});
  }
}

void engine::load_cues() {
  std::vector<cue_row> rows;
  (void)db_->each_cue([&](std::int64_t asset, const cue_in& c) {
    rows.push_back(cue_row{asset, c.start_ms, c.kind, c.text, cue_words(c.text)});
  });
  std::lock_guard lock(speech_m_);
  cue_rows_ = std::move(rows);
}

std::string engine::cue_snippet(const cue_row& r) {
  std::string text = r.text.size() > 150 ? r.text.substr(0, 147) + "..." : r.text;
  const char* source = r.kind == cue_kind::chapter ? "Chapter: " : r.kind == cue_kind::picture ? "In the picture: "
                                                                                                : "Subtitle: ";
  return source + text;
}

std::vector<std::string> engine::cue_words(std::string_view utf8) { return infer::speech_words(text::fold(utf8)); }

std::string engine::text_spec() const {
  {
    std::lock_guard lock(settings_m_);
    if (!settings_.read_text) return {};
  }
  std::lock_guard lock(models_m_);
  return text_ ? text_->spec_key() : std::string();
}

std::string engine::joined_text(const std::vector<std::string>& lines) {
  // A wall of text (a screenshot, a page) keeps its first 4,000 bytes.
  constexpr std::size_t kMaxBytes = 4000;
  // One row for the picture, its lines joined, so a phrase split over two
  // lines of a sign ("SUITED AND" / "BOOTED") is still one phrase.
  std::string joined;
  for (const std::string& l : lines) {
    if (l.empty()) continue;
    if (joined.size() + l.size() + 1 > kMaxBytes) break;
    if (!joined.empty()) joined.push_back(' ');
    joined += l;
  }
  return joined;
}

std::string engine::text_moments_spec() const {
  const std::string spec = text_spec();
  return spec.empty() ? spec : spec + kMomentsSuffix;
}

std::string engine::scan_spec() const {
  if (!document_files_.load()) return {};
  std::lock_guard lock(models_m_);
  return text_ ? text_->spec_key() + kScanSuffix : std::string();
}

std::string engine::meaning_after() const {
  // #354 D4: a scanned document's meaning waits for its pages to be read (a
  // text document's scan progress is done with its words, so it never waits).
  const std::string scans = scan_spec();
  return scans.empty() ? std::string(kDocTextSpec) : scans;
}

void engine::store_text(std::int64_t asset, std::int64_t replace_from, std::vector<cue_in>& rows) {
  text_counts_due_ = true;  // a commit just moved the text counts
  std::lock_guard lock(speech_m_);
  if (replace_from != -1) {
    cue_rows_.erase(std::remove_if(cue_rows_.begin(), cue_rows_.end(),
                                   [&](const cue_row& r) {
                                     return r.asset == asset && r.kind == cue_kind::picture &&
                                            r.start_ms >= replace_from;
                                   }),
                    cue_rows_.end());
  }
  for (cue_in& c : rows) {
    std::vector<std::string> words = cue_words(c.text);
    cue_rows_.push_back(cue_row{asset, c.start_ms, cue_kind::picture, std::move(c.text), std::move(words)});
  }
  rows.clear();
}

void engine::process_text(std::vector<work_item>& items) {
  text_reader* reader = nullptr;
  {
    std::lock_guard lock(models_m_);
    reader = text_.get();  // set once, never replaced (engine.h)
  }
  if (!reader) return;
  const std::string spec = reader->spec_key();
  // A photo whose picture is still owed is left to the picture pass, which
  // reads its text from the same decode (process_photos). claim queues text
  // only once no picture is pending, but a walk can add photos between those
  // two looks, and reading them here would read each photo twice.
  std::unordered_set<std::int64_t> picture_owed;
  {
    std::string picture_spec;
    {
      std::lock_guard lock(models_m_);
      picture_spec = build_.meta.spec_key;
    }
    std::vector<std::int64_t> ids;
    for (const work_item& w : items) {
      if (w.asset.kind == asset_kind::photo) ids.push_back(w.asset.id);
    }
    if (!picture_spec.empty() && !ids.empty()) {
      // claim's picture filter, so this skips only what the picture pass will take.
      const track_filter f{true, MV_AI_MEDIA_PICTURES, default_media(), skip_root(), held_list()};
      for (const work_item& w : db_->pending_among(picture_spec, ids, kMaxTries, f)) picture_owed.insert(w.asset.id);
    }
  }
  for (const work_item& w : items) {
    if (!wait_turn()) return;  // stopping: the rest stay pending
    if (w.asset.kind == asset_kind::video) {
      process_text_moments(w, *reader, spec + kMomentsSuffix);
      continue;
    }
    if (picture_owed.count(w.asset.id)) continue;  // still pending: the picture pass reads it
    auto img = still_of(w.asset.path, kTextEdge);
    if (!img) {
      if (img.error() == status::permission_denied) {
        photos_readable_ = false;
        continue;
      }
      if (img.error() == status::io && is_photos_key(w.asset.path)) {
        (void)db_->mark_unavailable(w.asset.id, spec);
      } else {
        (void)db_->fail(w.asset.id, spec);
      }
      continue;
    }
    read_photo_text(w, *img, *reader, spec);
  }
}

void engine::read_photo_text(const work_item& w, const rgb_frame& img, text_reader& reader, const std::string& spec) {
  auto lines = reader.read(img);
  if (!lines) {
    (void)db_->fail(w.asset.id, spec);
    return;
  }
  const std::string joined = joined_text(*lines);
  std::vector<cue_in> rows;
  if (!joined.empty()) rows.push_back(cue_in{-1, -1, cue_kind::picture, joined});
  // Read again (a new reader, a Live Photo's movie changed): the old row goes.
  if (!db_->commit_cues(w.asset.id, rows, work_state::done, 0, kAllCues, spec)) return;
  store_text(w.asset.id, kAllCues, rows);
}

void engine::process_text_moments(const work_item& item, text_reader& reader, const std::string& spec) {
  // The moments the picture pass kept (claim takes a clip only once it is
  // done): each decoded again at the text edge, read, and dropped.
  const std::vector<std::int64_t> moments = stored_moments(item.asset.id);
  auto file = file_of(item.asset.path);
  if (!file) {
    if (file.error() == status::permission_denied) {
      photos_readable_ = false;
      return;
    }
    if (file.error() == status::io && is_photos_key(item.asset.path)) {
      (void)db_->mark_unavailable(item.asset.id, spec);
    } else {
      (void)db_->fail(item.asset.id, spec);
    }
    return;
  }
  // A resumed clip goes on after the last moment it committed; a fresh one
  // first drops what an earlier read of it stored.
  const bool resumed = item.state == work_state::partial;
  std::int64_t replace_from = resumed ? -1 : 0;
  constexpr std::size_t kFlushEvery = 8;  // moments read between commits
  std::vector<cue_in> rows;
  std::string last;  // the previous moment's text: a sign held in shot is one row
  std::size_t read_since = 0, tried = 0, failed = 0;
  std::int64_t at = resumed ? item.resume_ms : -1;
  const auto flush = [&](work_state state) -> bool {
    if (!db_->commit_cues(item.asset.id, rows, state, std::max<std::int64_t>(at, 0), replace_from, spec)) return false;
    store_text(item.asset.id, replace_from, rows);
    replace_from = -1;
    read_since = 0;
    return true;
  };
  for (std::int64_t ms : moments) {
    if (resumed && ms <= item.resume_ms) continue;
    if (!wait_turn()) {
      if (read_since > 0) (void)flush(work_state::partial);  // the rest resumes
      return;
    }
    ++tried;
    auto img = host_.video_frame(*file, ms, kTextEdge);
    if (img) {
      if (auto lines = reader.read(*img)) {
        std::string joined = joined_text(*lines);
        if (!joined.empty() && joined != last) rows.push_back(cue_in{ms, ms, cue_kind::picture, joined});
        last = std::move(joined);
      } else {
        ++failed;
      }
    } else {
      ++failed;
    }
    at = ms;
    if (++read_since >= kFlushEvery && !flush(work_state::partial)) return;  // left partial: tried again
  }
  if (tried > 0 && failed == tried) {
    // Not one moment decoded or read: the clip, not a frame, is the problem.
    (void)db_->fail(item.asset.id, spec);
    return;
  }
  (void)flush(work_state::done);
}

namespace {

// #354 D4: a PDF page with no text layer, to the OS reader. A stamped page or
// Bates number on a scan is not a text layer: fewer than this many characters
// other than spaces is none. (A real page that short, a title alone, is read
// again by the OS; a search finds the document either way.)
constexpr std::size_t kTextLayerChars = 16;

bool no_text_layer(std::string_view text) {
  std::size_t n = 0;
  for (char c : text) {
    if (c != ' ' && c != '\r' && c != '\n' && c != '\t' && c != '\f' && ++n >= kTextLayerChars) return false;
  }
  return true;
}

}  // namespace

void engine::process_document(const work_item& item) {
  const std::string& path = item.asset.path;
  const bool pdf = extension_of(path) == "pdf";
  // #354 D4: a document read whole from its first page that has no page
  // without a text layer has nothing for the OS reader: its scan progress is
  // done with it, so the scan pass never opens it again.
  const std::string scans_spec = scan_spec();
  bool blank_seen = false;
  const auto nothing_scanned = [&] {
    if (!scans_spec.empty()) (void)db_->commit_passages(item.asset.id, scans_spec, {}, work_state::done, 0);
  };
  // A PDF resumes at the first page it had not committed; a DOCX is read
  // whole (its layout needs every page before the one asked for), so a
  // resumed one starts again and replaces what it had.
  const bool resumed = item.state == work_state::partial;
  const std::uint32_t first =
      pdf && resumed ? static_cast<std::uint32_t>(std::clamp<std::int64_t>(item.resume_ms, 0, UINT32_MAX)) : 0;
  std::int64_t replace_from = resumed ? std::int64_t{first} : -1;
  passage_builder built;
  std::vector<passage_in> rows;
  const auto commit = [&](work_state state, std::int64_t resume) -> bool {
    for (passage& p : built.take()) rows.push_back(passage_in{p.page, std::move(p.text), std::move(p.words)});
    const bool ok = static_cast<bool>(db_->commit_passages(item.asset.id, kDocTextSpec, rows, state, resume, replace_from));
    rows.clear();
    if (ok) replace_from = -1;
    return ok;
  };
  const auto failed = [&](mv::status why) {
    // Password-protected: locked, never retried. Anything else (broken, gone,
    // unreadable) fails and is tried again kMaxTries times at most.
    if (why == status::permission_denied) {
      (void)db_->mark_locked(item.asset.id, kDocTextSpec);
    } else {
      (void)db_->fail(item.asset.id, kDocTextSpec);
    }
  };
  if (pdf) {
    pdf_reader* reader = nullptr;
    {
      std::lock_guard lock(models_m_);
      reader = pdf_.get();  // set once, never replaced (engine.h)
    }
    if (!reader) {
      // No PDFium here (an older pack): set aside, read once one is (control_loop).
      (void)db_->mark_unavailable(item.asset.id, kDocTextSpec);
      return;
    }
    // Committed every few pages, so a stop resumes after the last of them.
    constexpr std::uint32_t kCommitEvery = 8;
    bool stopping = false, write_failed = false;
    std::uint32_t next = first;
    const auto read = reader->read(path, first, pdf_limits{}, [&](std::uint32_t page, std::string_view text) {
      if (!wait_turn(false)) {
        stopping = true;
        return false;
      }
      if (no_text_layer(text)) blank_seen = true;
      for (const std::string& para : pdf_paragraphs(text)) built.add(page, para, true);
      next = page + 1;
      if (built.full()) return false;  // the passage cap: what was read stands
      if (next % kCommitEvery == 0) {
        built.finish();
        if (!commit(work_state::partial, next)) {
          write_failed = true;
          return false;
        }
      }
      return true;
    });
    if (stopping) {
      built.finish();
      (void)commit(work_state::partial, next);  // the rest resumes
      return;
    }
    if (write_failed) return;  // left partial or pending: tried again
    if (!read && read.error() != status::cancelled) {
      failed(read.error());
      return;
    }
    built.finish();
    if (commit(work_state::done, read ? std::int64_t{read.value()} : std::int64_t{next}) && read && first == 0 &&
        !blank_seen) {
      nothing_scanned();
    }
    return;
  }
  if (!host_.has_document_text()) {
    (void)db_->mark_unavailable(item.asset.id, kDocTextSpec);  // an older host: read once one can
    return;
  }
  bool stopping = false;
  std::size_t seen = 0;
  std::uint32_t pages = 1;
  const expected read = host_.document_text(path, [&](const host::doc_line& l) {
    if ((++seen & 63) == 0 && !wait_turn(false)) {
      stopping = true;
      return false;
    }
    pages = std::max(pages, l.page_count);
    built.add(l.page, l.text, true);
    return !built.full();
  });
  if (stopping) return;  // still pending: read again from the start
  if (!read && read.error() != status::cancelled) {
    failed(read.error());
    return;
  }
  built.finish();
  if (commit(work_state::done, pages)) nothing_scanned();  // a DOCX's words are all its text
}

// #354 D2 limits (docs/design/17 "Documents"): every document's first pages
// as pictures, plus a page mostly covered by images (a scan, a photo, a
// full-page figure: PDFium's image objects over half the page), at most
// kMaxPicturePages of those (a 500-page scan is not 500 pictures).
constexpr std::uint32_t kFirstPages = 3;
constexpr float kPictureCover = 0.5f;
constexpr std::size_t kMaxPicturePages = 64;

void engine::process_pages(const work_item& item, const loaded_clip& clip) {
  const std::string& path = item.asset.path;
  const std::string progress = doc_page_spec(clip.meta.spec_key);
  // Which pages: from PDFium's look when it can tell (a PDF), else the first
  // few, the host saying where a document ends (invalid_arg past the end).
  std::vector<std::uint32_t> pages;
  bool known = false;
  if (extension_of(path) == "pdf") {
    pdf_reader* reader = nullptr;
    {
      std::lock_guard lock(models_m_);
      reader = pdf_.get();  // set once, never replaced (engine.h)
    }
    if (reader) {
      if (!wait_turn()) return;
      const auto look = reader->look(path, pdf_limits{}, kPictureCover);
      if (look) {
        known = true;
        for (std::uint32_t p = 0; p < std::min(look->pages, kFirstPages); ++p) pages.push_back(p);
        std::size_t extra = 0;
        for (std::uint32_t p : look->pictures) {
          if (p < kFirstPages) continue;
          if (++extra > kMaxPicturePages) break;
          pages.push_back(p);
        }
      } else if (look.error() == status::permission_denied) {
        (void)db_->mark_locked(item.asset.id, progress);
        return;
      } else if (look.error() != status::unsupported_format) {
        (void)db_->fail(item.asset.id, progress);
        return;
      }
    }
  }
  if (!known) {
    for (std::uint32_t p = 0; p < kFirstPages; ++p) pages.push_back(p);
  }
  // The same edge as a photo's picture pass: the tower's input, twice over.
  const std::uint32_t edge = std::max<std::uint32_t>(448u, clip.meta.input_edge * 2);
  std::vector<frame_in> keep;
  std::vector<float> embs;
  std::vector<std::int64_t> at;
  std::vector<rgb_frame> batch;
  const auto embed = [&]() -> bool {
    if (batch.empty()) return true;
    std::vector<infer::rgb_view> views;
    for (const rgb_frame& f : batch) views.push_back(infer::rgb_view{f.rgb.data(), f.width, f.height});
    std::vector<float> e;
    if (!clip.model->embed_images(views, e) || e.size() != batch.size() * clip.meta.dim) return false;
    embs.insert(embs.end(), e.begin(), e.end());
    batch.clear();
    return true;
  };
  for (std::uint32_t page : pages) {
    // A stop leaves it pending: a document is a handful of pages, drawn again.
    if (!wait_turn()) return;
    auto img = frame_of(path, page, edge);
    // Past its last page (invalid_arg), or a page that does not draw: the
    // pages drawn before it stand.
    if (!img) break;
    at.push_back(page);
    batch.push_back(std::move(*img));
    if (batch.size() >= kPhotoBatch && !embed()) {
      (void)db_->fail(item.asset.id, progress);
      return;
    }
  }
  if (!embed()) {
    (void)db_->fail(item.asset.id, progress);
    return;
  }
  if (at.empty()) {
    // Not one page drawn (broken, or no renderer for it on this OS): its
    // words still find it.
    (void)db_->fail(item.asset.id, progress);
    return;
  }
  for (std::size_t i = 0; i < at.size(); ++i) {
    frame_in f;
    f.pts_ms = at[i];
    f.flags = kFramePage;
    f.emb = std::span<const float>(embs.data() + i * clip.meta.dim, clip.meta.dim);
    f.generic = max_dot(f.emb, clip.generic);
    keep.push_back(f);
  }
  if (!db_->commit_pages(item.asset.id, clip.meta.spec_key, progress, keep, clip.meta.dim)) return;
  std::string active;
  {
    std::lock_guard lock(models_m_);
    active = answer_.meta.spec_key;
  }
  if (clip.meta.spec_key == active) {
    // Its pages drawn again replace those it had (a document holds no other vector).
    store_.remove_assets(std::vector<std::int64_t>{item.asset.id});
    for (const frame_in& f : keep) {
      std::vector<std::int8_t> q;
      float scale = 1;
      quantise(f.emb, q, scale);
      store_.add(item.asset.id, f.pts_ms, f.generic, scale, q);
    }
  }
  std::lock_guard lock(status_m_);
  frames_done_ += keep.size();
}

void engine::process_meaning(const work_item& item, const loaded_docs& docs) {
  // A document's passages in reading order, a batch at a time between the
  // viewer's busy spells; committed whole, so a stop embeds it again.
  const std::vector<passage_out> passages = db_->passages_of(item.asset.id);
  std::vector<float> embs;
  embs.reserve(passages.size() * docs.dim);
  std::vector<std::string> batch;
  for (std::size_t i = 0; i < passages.size(); i += kMeaningBatch) {
    if (!wait_turn(false)) return;  // the picture towers are not this pass's
    batch.clear();
    for (std::size_t j = i; j < std::min(passages.size(), i + kMeaningBatch); ++j) batch.push_back(passages[j].text);
    std::vector<float> e;
    if (!docs.model->embed_passages(batch, e) || e.size() != batch.size() * docs.dim) {
      (void)db_->fail(item.asset.id, docs.spec_key);
      return;
    }
    embs.insert(embs.end(), e.begin(), e.end());
  }
  std::vector<passage_vec_in> rows(passages.size());
  for (std::size_t i = 0; i < passages.size(); ++i) {
    rows[i].passage = passages[i].id;
    rows[i].emb = std::span<const float>(embs.data() + i * docs.dim, docs.dim);
    rows[i].generic = max_dot(rows[i].emb, docs.generic);
  }
  if (!db_->commit_passage_vecs(item.asset.id, docs.spec_key, rows, docs.dim)) return;
  std::string active;
  {
    std::lock_guard lock(models_m_);
    active = docs_.spec_key;
  }
  if (docs.spec_key != active) return;
  meanings_.remove_assets(std::vector<std::int64_t>{item.asset.id});
  std::vector<std::int8_t> q;
  for (const passage_vec_in& r : rows) {
    float scale = 1;
    quantise(r.emb, q, scale);
    meanings_.add(item.asset.id, r.passage, r.generic, scale, q);
  }
}

// #354 D4: pages a scan pass reads before it hands its worker back (a page is
// a host draw at the text edge and an OS read, ~0.1-0.3 s; docs/design/17).
constexpr std::uint32_t kScanPagesPerClaim = 4;

void engine::process_scan(const work_item& item) {
  const std::string& path = item.asset.path;
  text_reader* reader = nullptr;
  pdf_reader* pdf = nullptr;
  {
    std::lock_guard lock(models_m_);
    reader = text_.get();  // both set once, never replaced (engine.h)
    pdf = pdf_.get();
  }
  if (!reader) return;
  const std::string spec = reader->spec_key() + kScanSuffix;
  if (extension_of(path) != "pdf" || !pdf) {
    // A DOCX's text is all in its words; a PDF with no PDFium here never had
    // its words read (claim takes a document only after them).
    (void)db_->commit_passages(item.asset.id, spec, {}, work_state::done, 0);
    return;
  }
  // A resumed document goes on at the page after the last it committed; a
  // fresh one first drops what an earlier read of it stored.
  const bool resumed = item.state == work_state::partial;
  const std::uint32_t from =
      resumed ? static_cast<std::uint32_t>(std::clamp<std::int64_t>(item.resume_ms, 0, UINT32_MAX)) : 0;
  std::int64_t replace_from = resumed ? std::int64_t{from} : 0;
  // This claim's pages: the next few from there with no text layer (PDFium's
  // text), and whether another follows them, where the next claim starts. The
  // read stops there: every page left asked again each claim would grow with
  // the square of a scan's length.
  std::vector<std::uint32_t> blank;
  bool stopping = false, more = false;
  std::uint32_t next_blank = 0;
  const auto pages = pdf->read(path, from, pdf_limits{}, [&](std::uint32_t page, std::string_view text) {
    if (!wait_turn(false)) {
      stopping = true;
      return false;
    }
    if (!no_text_layer(text)) return true;
    if (blank.size() == kScanPagesPerClaim) {
      more = true;
      next_blank = page;
      return false;
    }
    blank.push_back(page);
    return true;
  });
  if (stopping) return;  // pending or partial as it was: asked again
  if (!pages && !(more && pages.error() == status::cancelled)) {
    if (pages.error() == status::permission_denied) {
      (void)db_->mark_locked(item.asset.id, spec);
    } else {
      // Done with nothing read, not failed: its meaning (D3) waits for this
      // pass to be done, and its words still find it.
      (void)db_->commit_passages(item.asset.id, spec, {}, work_state::done, from);
    }
    return;
  }
  passage_builder built;
  std::vector<passage_in> rows;
  const auto commit = [&](work_state state, std::int64_t resume) -> bool {
    built.finish();
    for (passage& p : built.take()) rows.push_back(passage_in{p.page, std::move(p.text), std::move(p.words)});
    const bool ok = static_cast<bool>(db_->commit_passages(item.asset.id, spec, rows, state, resume, replace_from));
    rows.clear();
    if (ok) replace_from = -1;
    return ok;
  };
  std::uint32_t tried = 0, failed = 0;
  for (std::uint32_t page : blank) {
    if (!wait_turn(false)) {
      (void)commit(work_state::partial, page);  // the rest resumes here
      return;
    }
    ++tried;
    auto img = frame_of(path, page, kTextEdge);
    auto lines = img ? reader->read(*img) : result<std::vector<std::string>>(err(img.error()));
    if (!lines) {
      ++failed;  // a page that does not draw or read: the others still count
    } else {
      // The OS's lines as a PDF page's ("\r\n" ends each), so a word it
      // hyphenated over a line break is whole again.
      std::string text;
      for (const std::string& l : *lines) text += l + "\r\n";
      for (const std::string& para : pdf_paragraphs(text)) built.add(page, para, true);
    }
    // Each page committed: a stop resumes at the next.
    if (!commit(work_state::partial, std::int64_t{page} + 1)) return;  // left partial: tried again
    if (built.full()) break;
  }
  if (tried > 0 && failed == tried && !resumed) {
    // Not one page drew or read: the document, not a page, is the problem.
    // Done with nothing read rather than failed (as above).
    (void)commit(work_state::done, pages ? std::int64_t{pages.value()} : std::int64_t{next_blank});
    return;
  }
  if (more && !built.full()) {
    // The rest at the next claim, after whatever else is waiting.
    (void)commit(work_state::partial, next_blank);
    return;
  }
  (void)commit(work_state::done, pages ? std::int64_t{pages.value()} : std::int64_t{next_blank});
}

void engine::load_speech(const std::string& preferred) {
  // No Whisper chosen (""): no transcript answers, as when the audio piece is
  // removed (2026-09-27: a removed piece clears what it answered; cues, in
  // their own table, stay). Readers follow the app here.
  install_speech(preferred, nullptr);
}

void engine::note_speech_commit(std::int64_t asset) {
  std::lock_guard lock(speech_m_);
  const std::uint64_t mark = ++speech_mark_;
  speech_dirty_[asset] = mark;
  // Only a full install reading now needs to know (it re-reads what changed
  // under its read); with none, nothing is kept, so this never grows.
  if (!speech_installs_.empty()) speech_committed_[asset] = mark;
}

void engine::forget_speech_locked(const std::set<std::int64_t>* assets) {
  // Rows just left memory and the index (assets dropped, the index cleared):
  // a change like a commit. A settle that read one of these clips before must
  // not put it back, so a dirty clip's mark moves (it stays dirty; the next
  // settle reads what the index holds now), and a full install reading now
  // must not put them back either: it re-reads the dropped clips, or after a
  // clear installs nothing it read before it.
  for (auto& [id, mark] : speech_dirty_) {
    if (!assets || assets->count(id)) mark = ++speech_mark_;
  }
  if (speech_installs_.empty()) return;
  if (!assets) {
    speech_cleared_mark_ = ++speech_mark_;
    speech_committed_.clear();  // what was committed before the clear is gone with it
    speech_dropped_.clear();
    return;
  }
  // Recorded apart from commits: an install filters these out of what it read
  // in one pass, and never reads them again (a photo has no lines at all).
  for (const std::int64_t id : *assets) speech_dropped_[id] = ++speech_mark_;
}

void engine::prune_speech_committed_locked() {
  // Entries older than every full install still reading are no use to any.
  if (speech_installs_.empty()) {
    speech_committed_.clear();
    speech_dropped_.clear();
    return;
  }
  const std::uint64_t oldest = *speech_installs_.begin();
  for (auto* record : {&speech_committed_, &speech_dropped_}) {
    for (auto it = record->begin(); it != record->end();) {
      it = it->second <= oldest ? record->erase(it) : std::next(it);
    }
  }
}

void engine::install_speech(const std::string& preferred, const std::function<void()>& with_locks) {
  // Every full install, one way: read outside the locks, install with
  // whatever must change with it (the Whisper), then settle the clips
  // committed after the read began, which it may not hold.
  std::uint64_t start = 0;
  {
    std::lock_guard lock(speech_m_);
    start = speech_mark_;
    speech_installs_.insert(start);  // from here, commits and drops are recorded for this read
  }
  std::vector<speech_row> rows = read_speech(preferred);  // no lock held: SQLite and tokenising
  if (deps_.after_speech_read) deps_.after_speech_read();
  {
    std::lock_guard lock(models_m_);
    std::lock_guard held(speech_m_);
    // The index was cleared during the read: nothing read before the clear stands.
    if (speech_cleared_mark_ > start) rows.clear();
    // Assets dropped during the read: their lines leave what was read in one
    // pass, never a read or an erase per asset under these locks.
    const auto dropped_since = [&](std::int64_t id) {
      auto d = speech_dropped_.find(id);
      return d != speech_dropped_.end() && d->second > start ? d->second : std::uint64_t{0};
    };
    if (!speech_dropped_.empty()) {
      rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const speech_row& r) { return dropped_since(r.asset) != 0; }),
                 rows.end());
    }
    speech_rows_ = std::move(rows);
    if (with_locks) with_locks();
    for (auto it = speech_dirty_.begin(); it != speech_dirty_.end();) {
      it = it->second <= start ? speech_dirty_.erase(it) : std::next(it);  // committed before the read: in it
    }
    for (const auto& [id, mark] : speech_committed_) {
      // Committed during the read, and not dropped after: maybe not as the read saw it.
      if (mark > start && dropped_since(id) < mark) speech_dirty_[id] = ++speech_mark_;
    }
    speech_installs_.erase(speech_installs_.find(start));
    prune_speech_committed_locked();
  }
  settle_speech();
}

void engine::settle_speech() {
  for (;;) {
    std::string chosen;
    std::vector<std::pair<std::int64_t, std::uint64_t>> dirty;
    {
      std::lock_guard lock(models_m_);
      chosen = speech_.model ? speech_.spec_key : std::string();
      std::lock_guard held(speech_m_);
      if (speech_dirty_.empty()) return;
      dirty.assign(speech_dirty_.begin(), speech_dirty_.end());
    }
    std::vector<std::vector<speech_row>> reads;
    reads.reserve(dirty.size());
    for (const auto& [id, mark] : dirty) reads.push_back(read_speech(chosen, id));  // O(clip) each, no lock held
    std::lock_guard lock(models_m_);
    std::lock_guard held(speech_m_);
    if ((speech_.model ? speech_.spec_key : std::string()) != chosen) continue;  // another Whisper meanwhile
    // The clips still as they were read: their old lines out in one pass, the new ones in.
    std::unordered_set<std::int64_t> settled;
    for (std::size_t i = 0; i < dirty.size(); ++i) {
      auto it = speech_dirty_.find(dirty[i].first);
      if (it == speech_dirty_.end() || it->second != dirty[i].second) continue;  // marked again: next pass
      settled.insert(dirty[i].first);
      speech_dirty_.erase(it);
    }
    if (settled.empty()) continue;
    speech_rows_.erase(std::remove_if(speech_rows_.begin(), speech_rows_.end(),
                                      [&](const speech_row& r) { return settled.count(r.asset) != 0; }),
                       speech_rows_.end());
    for (std::size_t i = 0; i < dirty.size(); ++i) {
      if (!settled.count(dirty[i].first)) continue;
      speech_rows_.insert(speech_rows_.end(), std::make_move_iterator(reads[i].begin()),
                          std::make_move_iterator(reads[i].end()));
    }
  }
}

std::vector<engine::speech_row> engine::read_speech(const std::string& preferred, std::int64_t only_asset) {
  std::vector<speech_row> rows;
  if (preferred.empty()) return rows;
  (void)db_->each_speech(
      preferred,
      [&](std::int64_t asset, std::int64_t start, std::int64_t, const std::string& text, bool chosen) {
        (void)chosen;
        rows.push_back(speech_row{asset, start, text, infer::speech_words(text)});
      },
      only_asset);
  return rows;
}

namespace {

// Words a spoken-phrase search ignores ("the", "someone saying ...").
bool stop_word(const std::string& w) {
  static const char* const kStop[] = {"a", "an", "the", "of", "on", "in", "at", "to", "is", "are", "and",
                                      "or", "with", "someone", "somebody", "says", "said", "saying", "say",
                                      "who", "where", "when", "that", "this", "it", "was", "be", "for",
                                      "clip", "video", "videos", "moment", "photos", "photo", "about"};
  for (const char* s : kStop) {
    if (w == s) return true;
  }
  return false;
}

// How much of the query a line's words hold, as a rank (-1: not enough): the
// speech rule, shared by transcripts, a file's own text and documents. A word
// of four letters or more also matches its longer forms ("land" -> "landing").
float coverage_rank(const std::vector<std::string>& want, const std::string& phrase, double need,
                    const std::vector<std::string>& words) {
  std::size_t hit = 0;
  for (const std::string& q : want) {
    for (const std::string& w : words) {
      if (w == q || (q.size() >= 4 && w.size() > q.size() && w.compare(0, q.size(), q) == 0)) {
        ++hit;
        break;
      }
    }
  }
  if (want.empty()) return -1.0f;
  const double coverage = static_cast<double>(hit) / static_cast<double>(want.size());
  if (coverage < need) return -1.0f;
  std::string joined;
  for (const std::string& w : words) joined += (joined.empty() ? "" : " ") + w;
  const bool exact = joined.find(phrase) != std::string::npos;
  return static_cast<float>(0.6 + 0.8 * coverage + (exact ? 0.2 : 0.0));
}

// #354: candidates for a document search, from the passages' FTS5 index. The
// engine's own rule decides each (coverage_rank, query::contains_phrase); the
// index only narrows. A passage's stored words are match_words' output, and
// so is every word here: letters, digits and bytes >= 0x80, never a quote.
constexpr std::size_t kPassageCandidates = 5000;

// Each word a quoted string, one of four letters or more a prefix too; all
// of them (AND) or any (OR).
std::string fts_words(const std::vector<std::string>& words, bool any) {
  std::string q;
  for (const std::string& w : words) {
    if (!q.empty()) q += any ? " OR " : " ";
    q += '"' + w + '"';
    if (w.size() >= 4) q += '*';
  }
  return q;
}

// The words in order, the last a prefix while its quote is still open.
std::string fts_phrase(const std::vector<std::string>& words, bool open) {
  std::string q = "\"";
  for (std::size_t i = 0; i < words.size(); ++i) q += (i ? " " : "") + words[i];
  q += '"';
  if (open) q += '*';
  return q;
}

std::vector<std::string> split_words(const std::string& joined) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < joined.size()) {
    const std::size_t end = joined.find(' ', i);
    const std::size_t stop = end == std::string::npos ? joined.size() : end;
    if (stop > i) out.emplace_back(joined, i, stop - i);
    i = stop + 1;
  }
  return out;
}

}  // namespace

void engine::merge_audio(search_state& st, const std::string& query, const std::function<bool(std::int64_t)>& allow,
                         std::uint32_t find, std::uint32_t precision) {
  loaded_sound sound;
  {
    std::lock_guard lock(models_m_);
    sound = sound_;
  }
  // What it sounds like: CLAP, with its own generic prompts and margins.
  if ((find & MV_AI_FIND_SOUNDS) && sound.model) {
    if (auto v = sound.model->embed_text(query)) {
      // The stand-out rule (text_thresholds::stand_out); below kMinAssets the
      // margin rule alone. Both scaled by Precision as the picture tower's are.
      text_thresholds t;
      t.query_margin = sound.query_margin;
      t.result_margin = sound.result_margin;
      t.query_z = 0;
      t.result_z = sound.result_z;
      t.stand_out = sound.stand_out;
      vector_store::scan_stats stats;
      const auto hits = find_text(sounds_, *v, allow, t, precision_scale::at(precision), true, 2000, &stats);
      if (stats.assets >= vector_store::scan_stats::kMinAssets && stats.sd > 0) {
        // CLAP's margins run two to three times the picture tower's, so in
        // group()'s margin units a so-so sound beat the best picture: "surfing"
        // listed ski runs (wind) above every surf clip (2026-10-28). Its z
        // instead, at about what a picture row ranks per SD (0.22 median of
        // the owner's top ten over 21 queries), a tie going to the picture.
        for (const vector_store::hit& h : hits) {
          add_row(st, h.asset, h.pts_ms, h.score, (h.score - stats.mean) / stats.sd * sound.rank_per_sd,
                  MV_AI_MATCH_SOUND, {});
        }
      } else {
        group(st, hits, true, -1.0f, MV_AI_MATCH_SOUND, true);
      }
    }
  }
  // What is said: the transcript's words. A result must hold most of the
  // query's words (a few-word phrase: all of them); a word of four letters or
  // more also matches its longer forms ("land" -> "landing"). Precision moves
  // the share (speech_coverage_needed).
  if (!(find & MV_AI_FIND_SPEECH)) return;
  std::vector<std::string> want;
  for (std::string& w : infer::speech_words(query)) {
    if (!stop_word(w) && std::find(want.begin(), want.end(), w) == want.end()) want.push_back(std::move(w));
  }
  if (want.empty()) return;
  std::string phrase;
  for (const std::string& w : infer::speech_words(query)) phrase += (phrase.empty() ? "" : " ") + w;
  const double need = speech_coverage_needed(want.size(), precision);
  std::vector<std::tuple<float, std::int64_t, std::int64_t, std::string, std::uint32_t>> found;
  // A file's own text is matched folded (core/fold.h), the query too.
  std::vector<std::string> want_f;
  for (std::string& w : cue_words(query)) {
    if (!stop_word(w) && std::find(want_f.begin(), want_f.end(), w) == want_f.end()) want_f.push_back(std::move(w));
  }
  std::string phrase_f;
  for (const std::string& w : cue_words(query)) phrase_f += (phrase_f.empty() ? "" : " ") + w;
  // How much of the query a line's words hold (-1: not enough).
  const auto& rank_by = coverage_rank;
  const double need_f = speech_coverage_needed(want_f.size(), precision);
  {
    std::lock_guard lock(speech_m_);
    for (const speech_row& r : speech_rows_) {
      if (!allow(r.asset)) continue;
      const float rank = rank_by(want, phrase, need, r.words);
      if (rank >= 0) found.emplace_back(rank, r.asset, r.start_ms, r.text, MV_AI_MATCH_SPEECH);
    }
    // #406: a chapter title or a subtitle line, said the same way; the
    // snippet names which.
    for (const cue_row& r : cue_rows_) {
      if (!allow(r.asset)) continue;
      const float rank = rank_by(want_f, phrase_f, need_f, r.words);
      if (rank >= 0) found.emplace_back(rank, r.asset, r.start_ms, cue_snippet(r), MV_AI_MATCH_TEXT);
    }
  }
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
    if (std::get<0>(a) != std::get<0>(b)) return std::get<0>(a) > std::get<0>(b);
    if (std::get<1>(a) != std::get<1>(b)) return std::get<1>(a) < std::get<1>(b);
    return std::get<2>(a) < std::get<2>(b);
  });
  if (found.size() > 2000) found.resize(2000);
  for (auto& [rank, asset, start, text, match] : found) {
    std::string snippet = text.size() > 160 ? text.substr(0, 157) + "..." : text;
    add_row(st, asset, start, rank / 2.0f, rank, match, std::move(snippet));
  }
}

void engine::merge_documents(search_state& st, const std::string& query,
                             const std::function<bool(std::int64_t)>& allow, std::uint32_t precision) {
  std::vector<std::string> want;
  std::string phrase;
  for (std::string& w : match_words(query)) {
    phrase += (phrase.empty() ? "" : " ") + w;
    if (!stop_word(w) && std::find(want.begin(), want.end(), w) == want.end()) want.push_back(std::move(w));
  }
  if (want.empty()) return;
  const double need = speech_coverage_needed(want.size(), precision);
  struct hit {
    float rank;
    std::int64_t asset;
    std::uint32_t page;
    std::string text;
  };
  std::vector<hit> found;
  // Every word wanted: the index can ask for all of them; most of them: any.
  (void)db_->find_passages(fts_words(want, need < 1.0), kPassageCandidates, [&](const passage_out& p) {
    if (!allow(p.asset)) return true;
    const float rank = coverage_rank(want, phrase, need, split_words(p.words));
    if (rank >= 0) found.push_back(hit{rank, p.asset, p.page, p.text});
    return true;
  });
  std::stable_sort(found.begin(), found.end(), [](const hit& a, const hit& b) {
    if (a.rank != b.rank) return a.rank > b.rank;
    return a.asset != b.asset ? a.asset < b.asset : a.page < b.page;
  });
  if (found.size() > 2000) found.resize(2000);
  for (hit& h : found) {
    add_row(st, h.asset, h.page, h.rank / 2.0f, h.rank, MV_AI_MATCH_TEXT, passage_snippet(h.text, want));
  }
}

void engine::merge_meaning(search_state& st, const std::string& query, const std::function<bool(std::int64_t)>& allow,
                           std::uint32_t precision) {
  loaded_docs docs;
  {
    std::lock_guard lock(models_m_);
    docs = docs_;
  }
  if (!docs.model) return;
  auto v = docs.model->embed_query(query);
  if (!v) return;
  // CLAP's rule (merge_audio): margins over the generic prompts, scaled by
  // Precision; no z calibration.
  text_thresholds t;
  t.query_margin = docs.query_margin;
  t.result_margin = docs.result_margin;
  t.query_z = 0;
  t.result_z = 0;
  const auto hits = find_text(meanings_, *v, allow, t, precision_scale::at(precision), true, 2000);
  // pts is the passage: its page and words come from the index. A document
  // leads with its best passage; the rest are its other pages.
  const std::vector<std::string> words = match_words(query);
  for (const vector_store::hit& h : hits) {
    auto p = db_->passage_by_id(h.pts_ms);
    if (!p) continue;
    // The generic prompts gate a row (find_text) but do not order it: by
    // cosine, passages ranked better in the D3 spike (P@5 0.757 against 0.728
    // by margin). In units of the model's "nothing found" margin over its mean
    // generic cosine, twice over: a close passage (~2.4) leads a document
    // that only holds most of the words (0.6-1.6). Measured end to end in the
    // engine at 1, 2 and 100 x: P@5 0.723, 0.731, 0.731 (DEVELOPMENT, D3).
    const float rank = 2.0f * (h.score - docs.rank_offset) / std::max(docs.query_margin, 1e-3f);
    add_row(st, h.asset, p->page, h.score, rank, MV_AI_MATCH_TEXT, passage_snippet(p->text, words));
  }
}

std::string engine::passage_snippet(const std::string& text, const std::vector<std::string>& words) {
  constexpr std::size_t kMax = 150;
  if (text.size() <= kMax) return text;
  // Where the first word is: the folded words have other offsets, so it is
  // looked for in the text lower-cased (ASCII); not found (an accent folded
  // away), the passage's start.
  const std::string lower = lower_ascii(text);
  std::size_t at = std::string::npos;
  for (const std::string& w : words) {
    at = lower.find(w);
    if (at != std::string::npos) break;
  }
  std::size_t start = at == std::string::npos || at < 40 ? 0 : at - 40;
  if (start > 0) {
    const std::size_t sp = text.find(' ', start);
    start = sp == std::string::npos || sp >= at ? start : sp + 1;
  }
  std::size_t end = std::min(text.size(), start + kMax);
  if (end < text.size()) {
    const std::size_t sp = text.rfind(' ', end);
    if (sp != std::string::npos && sp > start) end = sp;
  }
  // Never half a UTF-8 sequence at either cut.
  while (start > 0 && start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) --start;
  while (end > start && end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
  return (start > 0 ? "..." : "") + text.substr(start, end - start) + (end < text.size() ? "..." : "");
}

std::vector<float> engine::query_vector(const loaded_clip& answer, const std::string& text) {
  if (!answer.model) return {};
  // The last noun in both numbers, averaged (query::number_forms): "mountain"
  // and "mountains" are one query, so one of them cannot fall through the
  // "nothing found" rule while the other answers (2026-09-28, docs/design/17).
  const std::vector<std::string> forms = query::number_forms(text);
  std::string key = answer.meta.spec_key;
  for (const std::string& f : forms) key += "\x1f" + f;
  {
    std::lock_guard lock(text_cache_m_);
    for (const auto& [k, v] : text_cache_) {
      if (k == key) return v;
    }
  }
  auto v = forms.size() == 1 ? answer.model->embed_text(forms.front()) : answer.model->embed_text_mean(forms);
  if (!v) return {};
  std::lock_guard lock(text_cache_m_);
  text_cache_.emplace_front(key, *v);
  if (text_cache_.size() > 64) text_cache_.pop_back();
  return *v;
}

std::vector<vector_store::hit> engine::picture_hits(const std::string& text,
                                                   const std::function<bool(std::int64_t)>& allow, bool gate,
                                                   std::uint32_t precision, bool closest) {
  // The query is embedded by the tower whose vectors are in the matrix, and
  // both are read as one pair: a migration finishing (or a reload) meanwhile
  // runs the query again on the new pair.
  for (int attempt = 0; attempt < 3 && !stopping_; ++attempt) {
    const std::uint64_t gen = settled_answer_gen();
    loaded_clip answer;
    {
      std::lock_guard lock(models_m_);
      answer.model = answer_.model;
      answer.meta = answer_.meta;
    }
    const std::vector<float> v = query_vector(answer, text);
    std::vector<vector_store::hit> hits;
    if (!v.empty()) {
      text_thresholds t;
      t.result_margin = answer.meta.result_margin;
      t.query_margin = answer.meta.query_margin;
      t.query_z = answer.meta.query_z;
      t.result_z = answer.meta.result_z;
      // The rule, its noise scaling and the Precision setting: find_text
      // (vectors.h), the same function the calibration runs (docs/design/17).
      // Every allowed row (no k cut by raw score: a dark or blurred frame is
      // close to every query), for group() to rank by margin over the generic
      // prompts.
      hits = closest ? store_.scan(v, allow, std::numeric_limits<std::size_t>::max(), true, -2.0f, -2.0f)
                     : find_text(store_, v, allow, t, precision_scale::at(precision), gate);
    }
    if (answer_gen_.load() != gen) continue;
    return hits;
  }
  return {};
}

bool engine::answerable_now(const std::string& query_text) {
  if (models_ready_) return true;
  if (!catalogue_ready_) return false;
  std::vector<query::person_name> names;
  {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (auto& [id, name] : faces_->names()) names.push_back({id, std::move(name)});
    }
  }
  const query::plan plan = query::resolve(query::parse(query_text), names);
  return plan.text.empty() && plan.not_text.empty();
}

std::uint64_t engine::search_text(const std::string& query_text, const std::string& scope_dir,
                                  std::uint32_t scope, std::uint32_t kinds) {
  return submit([this, query_text, scope_dir, scope, kinds](search_state& st) {
    if (options_.defer_models) wait_for_models();
    if (!models_ready_ && !catalogue_ready_) return;
    std::uint32_t precision;
    {
      std::lock_guard lock(settings_m_);
      precision = settings_.precision;
    }
    // The query language (query.h, docs/design/17 "Query syntax"): people, what the
    // picture shows, words said, kinds and file dates, each narrowing the
    // others. Names come from faces.db (PR 24) when people are on.
    const query::parsed parsed = query::parse(query_text);
    query::plan plan;
    std::map<std::int64_t, std::vector<face_row>> faces_by_person;
    {
      std::lock_guard lock(models_m_);
      std::vector<query::person_name> names;
      if (faces_) {
        for (auto& [id, name] : faces_->names()) names.push_back({id, std::move(name)});
      }
      plan = query::resolve(parsed, names);
      if (faces_) {
        const auto want = [&](std::int64_t p) {
          if (!faces_by_person.count(p)) faces_by_person[p] = faces_->faces_of(p);
        };
        for (const auto& group : plan.people) {
          for (std::int64_t p : group) want(p);
        }
        for (std::int64_t p : plan.not_people) want(p);
        for (std::int64_t p : plan.people_first) want(p);
      }
    }
    if (plan.impossible) return;
    // A reader whose tower is not in yet answers only what needs none.
    if (!models_ready_ && (!plan.text.empty() || !plan.not_text.empty())) return;
    // #441: which place a place: / in: term names is the Places add-on's
    // answer (the host's place_matches, over the whole index), intersected
    // here with the rest of the query: in every place named, in none left
    // out. With nothing to answer (Places not installed) a place term matches
    // nothing, never every geotagged file. Path keys, as assets_ holds them.
    std::optional<std::set<std::string>> in_places;  // nullopt: no kept place term
    std::set<std::string> out_places;
    if (!plan.places.empty() || !plan.not_places.empty()) {
      // A newer search queued behind this one makes it stale: stop waiting.
      const std::function<bool()> keep_going = [this] {
        if (stopping_.load()) return false;
        std::lock_guard lock(search_m_);
        return search_queue_.empty();
      };
      const auto keys_in = [&](const std::string& place) -> std::optional<std::set<std::string>> {
        auto paths = host_.place_matches(place, keep_going);
        // A phone has no Places: the labels the catalogue stores answer instead.
        if (!paths && paths.error() == status::not_found && options_.read_only) paths = stored_place_matches(place);
        if (!paths) return std::nullopt;
        std::set<std::string> keys;
        for (const std::string& p : *paths) keys.insert(path_key(p));
        return keys;
      };
      for (const std::string& place : plan.places) {
        auto keys = keys_in(place);
        if (!keys) return;
        if (!in_places) {
          in_places = std::move(*keys);
          continue;
        }
        for (auto it = in_places->begin(); it != in_places->end();) {
          it = keys->count(*it) ? std::next(it) : in_places->erase(it);
        }
      }
      for (const std::string& place : plan.not_places) {
        auto keys = keys_in(place);
        if (!keys) return;
        out_places.merge(*keys);
      }
    }
    // Kinds: the chips' and the query's, both.
    std::uint32_t k = kinds;
    if (plan.kinds != 0) {
      const std::uint32_t chip = (kinds & MV_AI_KIND_ALL) == 0 ? MV_AI_KIND_ALL : (kinds & MV_AI_KIND_ALL);
      const std::uint32_t both = chip & plan.kinds;
      if (both == 0) return;
      k = (kinds & ~MV_AI_KIND_ALL) | both;
    }
    auto allowed = scope_assets(scope_dir, scope, k, plan.from_unix, plan.to_unix);
    // file: / -file: (docs/design/17 "Query syntax"): the name, one pass over the
    // assets the scope, kind and dates left.
    if (plan.has_files()) {
      std::lock_guard lock(assets_m_);
      for (auto it = allowed->begin(); it != allowed->end();) {
        const auto m = assets_.find(*it);
        const bool keep = m != assets_.end() && query::name_matches(m->second.path, plan.files, plan.not_files);
        it = keep ? std::next(it) : allowed->erase(it);
      }
    }
    // #354: is:pdf / is:docx, the format by its extension.
    if (!plan.extensions.empty()) {
      std::lock_guard lock(assets_m_);
      for (auto it = allowed->begin(); it != allowed->end();) {
        const auto m = assets_.find(*it);
        const bool keep = m != assets_.end() && std::find(plan.extensions.begin(), plan.extensions.end(),
                                                          extension_of(m->second.path)) != plan.extensions.end();
        it = keep ? std::next(it) : allowed->erase(it);
      }
    }
    // #291: camera: / lens: / made: / ai: against the tags read so far (an
    // asset whose tags are not read yet does not match a tag term), and
    // place: / in: (not a date) to the assets Places put there (above).
    if (plan.has_tags() || in_places || !out_places.empty()) {
      const auto all_in = [](const std::string& value, const std::vector<std::string>& terms) {
        for (const std::string& t : terms) {
          if (value.find(t) == std::string::npos) return false;
        }
        return true;
      };
      const auto none_in = [](const std::string& value, const std::vector<std::string>& terms) {
        for (const std::string& t : terms) {
          if (value.find(t) != std::string::npos) return false;
        }
        return true;
      };
      std::lock_guard lock(assets_m_);
      for (auto it = allowed->begin(); it != allowed->end();) {
        const auto m = assets_.find(*it);
        bool keep = m != assets_.end();
        if (keep) {
          const asset_meta& a = m->second;
          if (plan.has_tags()) {
            keep = a.tags && all_in(a.camera, plan.cameras) && none_in(a.camera, plan.not_cameras) &&
                   all_in(a.lens, plan.lenses) && none_in(a.lens, plan.not_lenses) &&
                   all_in(a.made_with, plan.made) && none_in(a.made_with, plan.not_made) &&
                   (plan.ai == 0 || (plan.ai > 0) == a.ai);
            // #405: rating, label, exposure; an asset not read to level 2
            // has no value yet, so a kept term does not match it.
            if (keep && plan.has_exposure()) keep = plan.exposure_matches(a.exposure);
          }
          if (keep && in_places) keep = in_places->count(a.key) != 0;
          if (keep && !out_places.empty()) keep = out_places.count(a.key) == 0;
        }
        it = keep ? std::next(it) : allowed->erase(it);
      }
    }
    const auto keep_only = [&](const std::set<std::int64_t>& keep) {
      for (auto it = allowed->begin(); it != allowed->end();) {
        it = keep.count(*it) ? std::next(it) : allowed->erase(it);
      }
    };
    // Every person named (a group: any of its people).
    for (const auto& group : plan.people) {
      std::set<std::int64_t> any;
      for (std::int64_t p : group) {
        for (const face_row& f : faces_by_person[p]) any.insert(f.asset);
      }
      keep_only(any);
    }
    for (std::int64_t p : plan.not_people) {
      for (const face_row& f : faces_by_person[p]) allowed->erase(f.asset);
    }
    // Words said: every quoted phrase, in the transcript (as consecutive words),
    // or (#406) in the clip's own text: a chapter title or a subtitle line.
    struct said {
      std::int64_t asset;
      std::int64_t start_ms;
      std::string text;  // the snippet
      std::uint32_t match = MV_AI_MATCH_SPEECH;
    };
    std::vector<said> said_rows;
    if (!plan.phrases.empty() || !plan.not_phrases.empty()) {
      std::vector<std::vector<std::string>> want, not_want, want_f, not_want_f;
      for (const std::string& p : plan.phrases) want.push_back(query::words_of(p));
      for (const std::string& p : plan.not_phrases) not_want.push_back(query::words_of(p));
      // A file's own text is matched folded (core/fold.h): "Köln" finds "KOLN".
      for (const std::string& p : plan.phrases) want_f.push_back(cue_words(p));
      for (const std::string& p : plan.not_phrases) not_want_f.push_back(cue_words(p));
      std::vector<std::set<std::int64_t>> have(want.size());
      std::set<std::int64_t> drop;
      // #354: where each phrase may be found (text: is a document's alone,
      // said: a clip's alone).
      const auto where = [&](std::size_t i) {
        return i < plan.phrase_where.size() ? plan.phrase_where[i] : query::phrase_in::anywhere;
      };
      const auto not_where = [&](std::size_t i) {
        return i < plan.not_phrase_where.size() ? plan.not_phrase_where[i] : query::phrase_in::anywhere;
      };
      {
        std::lock_guard lock(speech_m_);
        for (const speech_row& r : speech_rows_) {
          if (!allowed->count(r.asset)) continue;
          bool any = false;
          for (std::size_t i = 0; i < want.size(); ++i) {
            if (where(i) == query::phrase_in::documents) continue;
            const bool open = plan.last_phrase_open && i + 1 == want.size();
            if (query::contains_phrase(r.words, want[i], open)) {
              have[i].insert(r.asset);
              any = true;
            }
          }
          for (std::size_t i = 0; i < not_want.size(); ++i) {
            if (not_where(i) == query::phrase_in::documents) continue;
            if (query::contains_phrase(r.words, not_want[i], false)) drop.insert(r.asset);
          }
          if (any) said_rows.push_back({r.asset, r.start_ms, r.text});
        }
        for (const cue_row& r : cue_rows_) {
          if (!allowed->count(r.asset)) continue;
          bool any = false;
          for (std::size_t i = 0; i < want_f.size(); ++i) {
            if (where(i) == query::phrase_in::documents) continue;
            const bool open = plan.last_phrase_open && i + 1 == want_f.size();
            if (query::contains_phrase(r.words, want_f[i], open)) {
              have[i].insert(r.asset);
              any = true;
            }
          }
          for (std::size_t i = 0; i < not_want_f.size(); ++i) {
            if (not_where(i) == query::phrase_in::documents) continue;
            if (query::contains_phrase(r.words, not_want_f[i], false)) drop.insert(r.asset);
          }
          if (any) said_rows.push_back({r.asset, r.start_ms, cue_snippet(r), MV_AI_MATCH_TEXT});
        }
      }
      // #354: a document's passages, the phrase's words in order (a passage
      // also holds the last words of the one before, so a phrase over a
      // passage break is found). Each matching page is a moment.
      if (document_files_.load()) {
        for (std::size_t i = 0; i < want_f.size(); ++i) {
          if (where(i) == query::phrase_in::said || want_f[i].empty()) continue;
          const bool open = plan.last_phrase_open && i + 1 == want_f.size();
          (void)db_->find_passages(fts_phrase(want_f[i], open), kPassageCandidates, [&](const passage_out& p) {
            if (!allowed->count(p.asset)) return true;
            if (!query::contains_phrase(split_words(p.words), want_f[i], open)) return true;
            have[i].insert(p.asset);
            said_rows.push_back({p.asset, p.page, passage_snippet(p.text, want_f[i]), MV_AI_MATCH_TEXT});
            return true;
          });
        }
        for (std::size_t i = 0; i < not_want_f.size(); ++i) {
          if (not_where(i) == query::phrase_in::said || not_want_f[i].empty()) continue;
          (void)db_->find_passages(fts_phrase(not_want_f[i], false), kPassageCandidates, [&](const passage_out& p) {
            if (allowed->count(p.asset) && query::contains_phrase(split_words(p.words), not_want_f[i], false)) {
              drop.insert(p.asset);
            }
            return true;
          });
        }
      }
      for (const auto& h : have) keep_only(h);
      for (std::int64_t a : drop) allowed->erase(a);
    }
    // -beach: what a picture search for it finds is left out.
    for (const std::string& t : plan.not_text) {
      const auto current = [allowed](std::int64_t a) { return allowed->count(a) != 0; };
      for (const vector_store::hit& h : picture_hits(t, current, true, precision)) allowed->erase(h.asset);
    }
    if (allowed->empty()) return;
    const auto allow = [allowed](std::int64_t a) { return allowed->count(a) != 0; };
    const auto face_hits = [&](const std::vector<std::int64_t>& people) {
      std::vector<vector_store::hit> hits;
      for (std::int64_t p : people) {
        for (const face_row& f : faces_by_person[p]) {
          if (allowed->count(f.asset)) hits.push_back(vector_store::hit{f.asset, f.pts_ms, f.score, 0});
        }
      }
      std::sort(hits.begin(), hits.end(), &vector_store::ranked_before);
      return hits;
    };
    // A lone word that starts a name: those people first ("Trist" while it is
    // typed), then whatever the word describes.
    if (!plan.people_first.empty()) {
      for (const vector_store::hit& h : face_hits(plan.people_first)) {
        add_row(st, h.asset, h.pts_ms, h.score, 100.0f + h.score, MV_AI_MATCH_PICTURE, {});
      }
    }
    // #291: a plain word that matches a file's tags ("R5", "chatgpt"): those
    // files first, the tag as the snippet, then what the picture search finds.
    if (!plan.tag_words.empty() && plan.people.empty()) {
      std::vector<std::pair<std::int64_t, std::string>> tagged;
      {
        std::lock_guard lock(assets_m_);
        for (std::int64_t a : *allowed) {
          const auto m = assets_.find(a);
          if (m == assets_.end() || !m->second.tags) continue;
          const int f = match_fields(m->second.folded, plan.tag_words);
          if (f >= 0 && static_cast<std::size_t>(f) < m->second.fields.size()) {
            tagged.emplace_back(a, m->second.fields[static_cast<std::size_t>(f)]);
          }
        }
      }
      std::sort(tagged.begin(), tagged.end());
      for (auto& [a, why] : tagged) add_row(st, a, -1, 1.0f, 200.0f, MV_AI_MATCH_TAGS, std::move(why));
    }
    constexpr std::uint32_t kFindAll = MV_AI_FIND_PICTURES | MV_AI_FIND_SOUNDS | MV_AI_FIND_SPEECH | MV_AI_FIND_TEXT;
    std::uint32_t find = k & kFindAll;
    if (find == 0) find = kFindAll;
    if (!plan.text.empty()) {
      // A description, among the assets the rest allowed. Narrowed by a
      // person or a phrase, it ranks without "nothing found" (as a name in the
      // words always did).
      if (find & MV_AI_FIND_PICTURES) {
        group(st, picture_hits(plan.text, allow, !plan.narrows(), precision), true, -1.0f, MV_AI_MATCH_PICTURE, true);
      }
      merge_audio(st, plan.text, allow, find, precision);
      // #354: the words in documents.
      if ((find & MV_AI_FIND_TEXT) && document_files_.load()) {
        merge_documents(st, plan.text, allow, precision);
        // #354 D3: and what they are about, with the ai-docs piece.
        merge_meaning(st, plan.text, allow, precision);
      }
    } else if (!plan.people.empty()) {
      std::vector<std::int64_t> everyone;
      for (const auto& g : plan.people) everyone.insert(everyone.end(), g.begin(), g.end());
      group(st, face_hits(everyone), false, 0);
    } else if (!plan.phrases.empty()) {
      for (said& r : said_rows) {
        if (!allowed->count(r.asset)) continue;
        std::string snippet = r.text.size() > 160 ? r.text.substr(0, 157) + "..." : std::move(r.text);
        add_row(st, r.asset, r.start_ms, 0.7f, 1.4f, r.match, std::move(snippet));
      }
      said_rows.clear();
    } else if (plan.people_first.empty() &&
               (plan.kinds != 0 || plan.has_dates() || plan.has_files() || plan.has_tags() ||
                !plan.places.empty() || !plan.not_places.empty() || !plan.not_people.empty() ||
                !plan.not_text.empty() || !plan.not_phrases.empty())) {
      // Filters alone ("video in:2024", "file:IMG_12"): everything they allow,
      // newest first.
      newest_first(st, *allowed);
    }
    // #412: a description nothing answered (the "nothing found" rule held
    // every pass back) is not an empty page: what the rest of the query
    // allows, newest first. An answered query keeps its best match. A phone
    // (rank_when_unanswered) ranks every picture by how close it is instead:
    // the gate holds back one-word subjects that rank correctly ("dog").
    if (!plan.text.empty() && st.rows.empty() && options_.rank_when_unanswered && (find & MV_AI_FIND_PICTURES)) {
      // Ranked by margin over the generic prompts, as an answered query is,
      // with no "nothing found" rule (query_margin -1).
      group(st, picture_hits(plan.text, allow, false, precision, true), true, -1.0f, MV_AI_MATCH_PICTURE, true);
    }
    if (!plan.text.empty() && st.rows.empty()) newest_first(st, *allowed);
    // The phrase under a result that matched on something else too.
    for (said& r : said_rows) {
      if (!st.row_of.count(r.asset)) continue;
      std::string snippet = r.text.size() > 160 ? r.text.substr(0, 157) + "..." : std::move(r.text);
      add_row(st, r.asset, r.start_ms, 0.0f, -1.0f, r.match, std::move(snippet));
    }
    finish(st);
  });
}

std::string engine::suggest_json(const std::string& text) {
  request_models();  // typing in the search field: the towers open before Enter
  std::vector<query::person_name> names;
  {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (auto& [id, name] : faces_->names()) names.push_back({id, std::move(name)});
    }
  }
  json::writer w;
  w.begin_array();
  for (const query::suggestion& s : query::suggest(text, names)) {
    w.begin_object();
    w.key("id").integer(s.id);
    w.key("name").string(s.name);
    w.key("completion").string(s.completion);
    w.end_object();
  }
  w.end_array();
  return w.take();
}

std::uint64_t engine::search_similar(const std::string& path, std::int64_t pts_ms, const std::string& scope_dir,
                                     std::uint32_t scope, std::uint32_t kinds) {
  return submit([this, path, pts_ms, scope_dir, scope, kinds](search_state& st) {
    if (options_.defer_models) wait_for_models();
    if (!models_ready_) return;
    std::vector<float> q;
    std::int64_t self = 0;
    {
      const std::string key = path_key(path);
      std::lock_guard lock(assets_m_);
      self = asset_or_motion_locked(key);
    }
    // An indexed still or sampled moment is its own query; a paused frame
    // that was never sampled is embedded now (docs/design/17 "Find similar"). The
    // query and the matrix it scans come from one model (answer_gen_).
    std::vector<vector_store::hit> hits;
    std::optional<rgb_frame> img;  // decoded once, embedded again after a swap
    for (int attempt = 0; attempt < 3 && !stopping_; ++attempt) {
      const std::uint64_t gen = settled_answer_gen();
      std::shared_ptr<infer::embedder> model;
      float similar_min = 0;
      {
        std::lock_guard lock(models_m_);
        model = answer_.model;
        similar_min = answer_.meta.similar_min;
      }
      q.clear();
      bool have = false;
      if (self != 0 && pts_ms < 0) have = store_.vector_of(self, -1, q);
      // A reader embeds nothing: an indexed moment is its nearest stored
      // frame's vector (docs/design/23 "Find similar").
      if (!have && self != 0 && options_.read_only) have = store_.vector_of(self, pts_ms, q);
      if (!have) {
        if (!model) return;
        if (!img) {
          auto decoded = frame_of(path, pts_ms, 448);
          if (!decoded) return;
          img = std::move(*decoded);
        }
        const infer::rgb_view view{img->rgb.data(), img->width, img->height};
        std::vector<float> e;
        if (!model->embed_images(std::span<const infer::rgb_view>(&view, 1), e)) return;
        q = std::move(e);
      }
      hits = store_.scan(q, scope_filter(scope_dir, scope, kinds), 5000, false, 0, similar_min);
      if (answer_gen_.load() == gen) break;
      hits.clear();
    }
    // Not the query itself: the same still, or the same moment of the clip.
    hits.erase(std::remove_if(hits.begin(), hits.end(),
                              [&](const vector_store::hit& h) {
                                return h.asset == self && (pts_ms < 0 || std::llabs(h.pts_ms - pts_ms) < 1000);
                              }),
               hits.end());
    group(st, hits, false, 0);
    finish(st);
  });
}

std::uint64_t engine::search_person(std::int64_t person, const std::string& scope_dir, std::uint32_t scope) {
  return submit([this, person, scope_dir, scope](search_state& st) {
    if (options_.defer_models) wait_for_models();
    std::vector<face_row> faces;
    {
      std::lock_guard lock(models_m_);
      if (!faces_) return;
      faces = faces_->faces_of(person);
    }
    const auto allow = scope_filter(scope_dir, scope, MV_AI_KIND_ALL);
    std::vector<vector_store::hit> hits;
    for (const face_row& f : faces) {
      if (allow(f.asset)) hits.push_back(vector_store::hit{f.asset, f.pts_ms, f.score, 0});
    }
    std::sort(hits.begin(), hits.end(), &vector_store::ranked_before);
    group(st, hits, false, 0);
    finish(st);
  });
}

std::uint64_t engine::search_this_person(const std::string& path, std::int64_t pts_ms) {
  return submit([this, path, pts_ms](search_state& st) {
    if (options_.defer_models) wait_for_models();
    std::shared_ptr<face_analyzer> model;
    {
      std::lock_guard lock(models_m_);
      model = faces_model_;
      if (!faces_ || !model) return;
    }
    auto img = frame_of(path, pts_ms, 1024);
    if (!img) return;
    auto found = model->analyze(*img);
    if (!found || found->empty()) return;
    const auto largest = std::max_element(found->begin(), found->end(),
                                          [](const face_in& a, const face_in& b) { return a.w * a.h < b.w * b.h; });
    std::int64_t person = 0;
    std::vector<face_row> faces;
    {
      std::lock_guard lock(models_m_);
      if (!faces_) return;
      person = faces_->nearest_person(largest->emb);
      if (person == 0) return;
      faces = faces_->faces_of(person);
    }
    std::vector<vector_store::hit> hits;
    for (const face_row& f : faces) hits.push_back(vector_store::hit{f.asset, f.pts_ms, f.score, 0});
    std::sort(hits.begin(), hits.end(), &vector_store::ranked_before);
    group(st, hits, false, 0);
    finish(st);
  });
}

namespace {
// How differently two faces are turned (edit/eyes.h pose_distance, the same
// measure: the pack links none of the core): nose and mouth corners in the
// eyes' frame, eye distance 1, mean distance apart. Landmarks 0..1 of images
// of the given sizes.
float pose_apart(const std::array<float, 10>& a, float aw, float ah, const std::array<float, 10>& b, float bw,
                 float bh) noexcept {
  const auto frame = [](const std::array<float, 10>& lm, float w, float h) {
    const float rx = lm[0] * w, ry = lm[1] * h, lx = lm[2] * w, ly = lm[3] * h;
    const float cx = (rx + lx) * 0.5f, cy = (ry + ly) * 0.5f, dx = lx - rx, dy = ly - ry;
    const float d = std::sqrt(dx * dx + dy * dy);
    std::array<float, 6> out{};
    if (d <= 0.0f) return out;
    const float c = dx / d, s = dy / d;
    for (int i = 0; i < 3; ++i) {
      const float px = lm[4 + 2 * i] * w - cx, py = lm[5 + 2 * i] * h - cy;
      out[2 * i] = (c * px + s * py) / d;
      out[2 * i + 1] = (-s * px + c * py) / d;
    }
    return out;
  };
  const auto fa = frame(a, aw, ah), fb = frame(b, bw, bh);
  float sum = 0.0f;
  for (int i = 0; i < 3; ++i) sum += std::hypot(fa[2 * i] - fb[2 * i], fa[2 * i + 1] - fb[2 * i + 1]);
  return sum / 3.0f;
}
// A first cut only, wider than edit/eyes.h kPoseMatch: YuNet's points on a
// tilted face can be a quarter of an eye distance off, so the host reads each
// donor again upright and judges the pose itself (addon_media.cpp
// refine_landmarks). At 0.12 here a tilted face kept one donor in 64
// (2026-11-07).
constexpr float kPoseMatch = 0.22f;
}  // namespace

result<std::string> engine::eyes_json(const std::string& path, const std::vector<std::string>& candidates) {
  request_models();  // an Edit tool needs People: the host reads again while it loads
  std::shared_ptr<face_analyzer> model;
  {
    std::lock_guard lock(models_m_);
    model = faces_model_;
    if (!faces_ || !model) return err(status::invalid_arg);  // People is off
  }
  // The edge the People pass reads at: what faces.db's faces were found at.
  constexpr std::uint32_t kEdge = 1024;
  MV_TRY(rgb_frame img, still_of(path, kEdge));
  MV_TRY(std::vector<face_in> found, model->analyze(img));
  struct other {
    std::string path;
    std::vector<face_in> faces;
    bool library = false;  // from People, not the same moment
    float w = 0, h = 0;    // the frame the faces were found in
  };
  std::vector<other> others;
  std::vector<std::int64_t> library_read;  // people whose other photos are in `others`
  for (const std::string& c : candidates) {
    if (c.empty() || c == path) continue;
    auto frame = still_of(c, kEdge);
    if (!frame) continue;  // a candidate that will not read is no donor
    auto faces = model->analyze(*frame);
    if (!faces) continue;
    others.push_back({c, std::move(*faces), false, static_cast<float>(frame->width), static_cast<float>(frame->height)});
  }
  const float same = model->same_person();
  auto cosine = [](const std::vector<float>& a, const std::vector<float>& b) {
    double s = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) s += static_cast<double>(a[i]) * b[i];
    return static_cast<float>(s);
  };
  auto landmarks = [](json::writer& w, const face_in& f) {
    w.key("lm").begin_array();
    for (const float v : f.landmarks) w.number(v);
    w.end_array();
  };
  // docs/plans/edit-refresh.md S8: who each face is, for the Faces panel's
  // "from 37 photos of Anna": People's name ("" unnamed) and how many other
  // photos (stills; not this one) People holds of them. Once a person.
  struct who {
    std::int64_t person = 0;
    std::string name;
    std::uint32_t photos = 0;
  };
  std::vector<who> known;
  std::vector<std::pair<std::int64_t, std::string>> names;
  bool names_read = false;
  auto who_is = [&](std::int64_t person) -> const who& {
    for (const who& k : known) {
      if (k.person == person) return k;
    }
    who k;
    k.person = person;
    std::vector<face_row> rows;
    {
      std::lock_guard lock(models_m_);
      if (faces_) {
        if (!names_read) names = faces_->names();
        rows = faces_->faces_of(person);
      }
    }
    names_read = true;
    for (const auto& [id, name] : names) {
      if (id == person) k.name = name;
    }
    std::vector<std::string> seen;
    for (const face_row& r : rows) {
      if (r.pts_ms >= 0 || r.path == path || std::find(seen.begin(), seen.end(), r.path) != seen.end()) continue;
      seen.push_back(r.path);
    }
    k.photos = static_cast<std::uint32_t>(seen.size());
    known.push_back(std::move(k));
    return known.back();
  };
  json::writer w;
  w.begin_object().key("faces").begin_array();
  for (const face_in& f : found) {
    std::int64_t person = 0;
    {
      std::lock_guard lock(models_m_);
      if (faces_) person = faces_->nearest_person(f.emb);
    }
    struct donor {
      const std::string* path;
      const face_in* face;
      float sim;
      bool library;
    };
    std::vector<donor> donors;
    // Their other photos in People, from every indexed folder and the Photos
    // library (owner 2026-11-04: all of the person's faces, not this folder):
    // largest faces first, each read once, kept when the head is turned as
    // this one is. Stops at kLibraryKeep such faces or kLibraryRead photos.
    // The whole-face fix wants them even when a frame of the moment exists.
    constexpr std::size_t kLibraryRead = 64, kLibraryKeep = 10;
    if (person != 0 && std::find(library_read.begin(), library_read.end(), person) == library_read.end()) {
      library_read.push_back(person);
      std::vector<face_row> rows;
      {
        std::lock_guard lock(models_m_);
        if (faces_) rows = faces_->faces_of(person);
      }
      std::erase_if(rows, [&](const face_row& r) {
        return r.pts_ms >= 0 || r.path == path ||
               std::find(candidates.begin(), candidates.end(), r.path) != candidates.end();
      });
      std::sort(rows.begin(), rows.end(), [](const face_row& a, const face_row& b) { return a.w * a.h > b.w * b.h; });
      std::vector<std::string> seen;
      std::size_t kept = 0;
      for (const face_row& r : rows) {
        if (seen.size() >= kLibraryRead || kept >= kLibraryKeep) break;
        if (std::find(seen.begin(), seen.end(), r.path) != seen.end()) continue;
        seen.push_back(r.path);
        auto frame = still_of(r.path, kEdge);
        if (!frame) continue;
        auto faces = model->analyze(*frame);
        if (!faces) continue;
        const float fw = static_cast<float>(frame->width), fh = static_cast<float>(frame->height);
        std::erase_if(*faces, [&](const face_in& g) {
          return cosine(f.emb, g.emb) < same ||
                 pose_apart(f.landmarks, static_cast<float>(img.width), static_cast<float>(img.height), g.landmarks,
                            fw, fh) > kPoseMatch;
        });
        if (faces->empty()) continue;
        ++kept;
        others.push_back({r.path, std::move(*faces), true, fw, fh});
      }
    }
    for (const other& o : others) {
      const face_in* best = nullptr;
      float best_sim = same;
      for (const face_in& g : o.faces) {
        const float s = cosine(f.emb, g.emb);
        if (s >= best_sim) {
          best_sim = s;
          best = &g;
        }
      }
      if (best) donors.push_back({&o.path, best, best_sim, o.library});
    }
    std::sort(donors.begin(), donors.end(), [](const donor& a, const donor& b) { return a.sim > b.sim; });
    w.begin_object();
    w.key("x").number(f.x).key("y").number(f.y).key("w").number(f.w).key("h").number(f.h);
    landmarks(w, f);
    if (f.quality >= 0) w.key("quality").number(f.quality);
    w.key("person").integer(person);
    if (person != 0) {
      const who k = who_is(person);  // a copy: `known` may grow
      if (!k.name.empty()) w.key("name").string(k.name);
      w.key("photos").integer(k.photos);
    }
    w.key("donors").begin_array();
    for (const donor& d : donors) {
      // The host reads the donor's pixels: a Photos key goes as its file.
      auto file = file_of(*d.path);
      if (!file) continue;
      w.begin_object().key("path").string(*file);
      landmarks(w, *d.face);
      if (d.face->quality >= 0) w.key("quality").number(d.face->quality);
      w.key("sim").number(d.sim);
      if (d.library) w.key("library").boolean(true);
      w.end_object();
    }
    w.end_array().end_object();
  }
  w.end_array().end_object();
  return w.take();
}

result<std::string> engine::faces_json(const rgb_frame& img, const rgb_frame* other) {
  request_models();  // an Edit tool needs People: the host reads again while it loads
  std::shared_ptr<face_analyzer> model;
  {
    std::lock_guard lock(models_m_);
    model = faces_model_;
    if (!faces_ || !model) return err(status::invalid_arg);  // People is off
  }
  if (img.width == 0 || img.height == 0 || img.rgb.size() != std::size_t{img.width} * img.height * 3) {
    return err(status::invalid_arg);
  }
  MV_TRY(std::vector<face_in> found, model->analyze(img));
  std::vector<face_in> theirs;
  if (other) {
    if (other->width != img.width || other->height != img.height) return err(status::invalid_arg);
    MV_TRY(theirs, model->analyze(*other));
  }
  json::writer w;
  w.begin_object().key("faces").begin_array();
  for (const face_in& f : found) {
    w.begin_object();
    w.key("x").number(f.x).key("y").number(f.y).key("w").number(f.w).key("h").number(f.h);
    w.key("score").number(f.score);
    w.key("lm").begin_array();
    for (const float v : f.landmarks) w.number(v);
    w.end_array();
    if (other) {
      // The face of `other` whose centre is inside this face's box: the same
      // face, changed. The most similar when several are.
      float sim = -1.0f;
      for (const face_in& g : theirs) {
        const float cx = g.x + g.w * 0.5f, cy = g.y + g.h * 0.5f;
        if (cx < f.x || cx > f.x + f.w || cy < f.y || cy > f.y + f.h) continue;
        double s = 0;
        for (std::size_t i = 0; i < std::min(f.emb.size(), g.emb.size()); ++i) {
          s += static_cast<double>(f.emb[i]) * g.emb[i];
        }
        sim = std::max(sim, static_cast<float>(s));
      }
      w.key("sim").number(sim);
    }
    w.end_object();
  }
  w.end_array().end_object();
  return w.take();
}

result<std::string> engine::tile_of(const std::string& path, std::int64_t ms) const {
  if (is_photos_key(path)) {
    // A Photos still, or a clip Photos only has in iCloud: the chrome draws the
    // tile from PhotoKit's own thumbnail cache (no second cache of ours;
    // docs/design/17 "do not build a second thumbnail path"), so it gets the key.
    if (ms < 0) return path;
    auto file = file_of(path);
    if (!file) return path;
    if (auto hit = host_.moment_thumbnail(*file, ms, nullptr)) return hit;
    MV_TRY(rgb_frame f, host_.video_frame(*file, ms, 512));
    return host_.moment_thumbnail(*file, ms, &f);
  }
  if (ms < 0) return host_.thumbnail(path);
  if (auto hit = host_.moment_thumbnail(path, ms, nullptr)) return hit;
  MV_TRY(rgb_frame f, host_.video_frame(path, ms, 512));
  return host_.moment_thumbnail(path, ms, &f);
}

result<std::uint32_t> engine::result_count(std::uint64_t id) const {
  std::lock_guard lock(search_m_);
  auto it = searches_.find(id);
  if (it == searches_.end()) return err(status::invalid_arg);
  return static_cast<std::uint32_t>(it->second->rows.size());
}

result<mv_ai_result> engine::result_at(std::uint64_t id, std::uint32_t index) const {
  std::lock_guard lock(search_m_);
  auto it = searches_.find(id);
  if (it == searches_.end() || index >= it->second->rows.size()) return err(status::invalid_arg);
  const result_row& r = it->second->rows[index];
  mv_ai_result out{};
  out.asset_id = static_cast<std::uint64_t>(r.asset);
  out.pts_ms = r.pts_ms;
  out.score = r.score;
  out.kind = r.kind;
  out.more_in_clip = r.more;
  out.match = r.match;
  return out;
}

result<std::string> engine::result_snippet(std::uint64_t id, std::uint32_t index) const {
  std::lock_guard lock(search_m_);
  auto it = searches_.find(id);
  if (it == searches_.end() || index >= it->second->rows.size()) return err(status::invalid_arg);
  return it->second->rows[index].snippet;
}

result<std::int64_t> engine::result_duration(std::uint64_t id, std::uint32_t index) const {
  std::int64_t asset = 0;
  {
    std::lock_guard lock(search_m_);
    auto it = searches_.find(id);
    if (it == searches_.end() || index >= it->second->rows.size()) return err(status::invalid_arg);
    if (it->second->rows[index].kind != MV_AI_KIND_VIDEOS) return std::int64_t{0};
    asset = it->second->rows[index].asset;
  }
  MV_TRY(asset_row a, db_->asset_by_id(asset));
  return a.duration_ms;
}

result<std::string> engine::result_path(std::uint64_t id, std::uint32_t index) const {
  std::lock_guard lock(search_m_);
  auto it = searches_.find(id);
  if (it == searches_.end() || index >= it->second->rows.size()) return err(status::invalid_arg);
  return it->second->rows[index].path;
}

result<std::string> engine::result_thumb(std::uint64_t id, std::uint32_t index) const {
  std::string path;
  std::int64_t ms = -1;
  {
    std::lock_guard lock(search_m_);
    auto it = searches_.find(id);
    if (it == searches_.end() || index >= it->second->rows.size()) return err(status::invalid_arg);
    path = it->second->rows[index].path;
    const std::uint32_t kind = it->second->rows[index].kind;
    ms = kind == MV_AI_KIND_VIDEOS ? it->second->rows[index].pts_ms : -1;
    // #354: a document's tile is the page that matched; its first page is
    // the viewer's own thumbnail.
    if (kind == MV_AI_KIND_DOCUMENTS && it->second->rows[index].pts_ms > 0) ms = it->second->rows[index].pts_ms;
  }
  return tile_of(path, ms);
}

result<std::vector<std::pair<std::int64_t, float>>> engine::clip_matches(std::uint64_t id,
                                                                         const std::string& path) const {
  std::int64_t asset = 0;
  {
    const std::string key = path_key(path);
    std::lock_guard lock(assets_m_);
    asset = asset_or_motion_locked(key);  // #407: a Live Photo's movie walks its still's moments
  }
  std::lock_guard lock(search_m_);
  auto it = searches_.find(id);
  if (it == searches_.end()) return err(status::invalid_arg);
  auto m = it->second->moments.find(asset);
  if (m == it->second->moments.end()) return std::vector<std::pair<std::int64_t, float>>{};
  std::vector<std::pair<std::int64_t, float>> out;
  for (const auto& p : m->second) {
    if (p.first < 0) continue;
    // #354: a document's page can hold several matching passages: one stop.
    if (!out.empty() && out.back().first == p.first) {
      out.back().second = std::max(out.back().second, p.second);
      continue;
    }
    out.push_back(p);
  }
  return out;
}

void engine::search_release(std::uint64_t id) {
  std::lock_guard lock(search_m_);
  searches_.erase(id);
}

// ---- people -----------------------------------------------------------------------------------------

expected engine::faces_enable(bool enable) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  if (importing_elsewhere()) return err(status::busy);
  {
    std::lock_guard lock(settings_m_);
    settings_.faces = enable;
  }
  save_settings();
  if (!enable) {
    // Off deletes every face vector, box and name at once (PR 24 verify:
    // "leaves no face vectors on disk").
    std::lock_guard lock(models_m_);
    faces_.reset();
    faces_model_.reset();
    faces_scanned_.clear();
    publish_pieces_locked();
    faces_db::destroy(join(data_dir_, "faces.db"));
  } else if (!models_held()) {
    reload_pieces_ = true;  // opens People; the picture towers stay
    control_cv_.notify_all();
  }
  post(MV_ADDON_EVENT_AI_PEOPLE);
  post(MV_ADDON_EVENT_AI_STATUS);
  return {};
}

std::string engine::people_json(const std::string& scope_dir, std::uint32_t scope) {
  json::writer w;
  w.begin_array();
  std::vector<person_row> people;
  // The open folder's assets, as a search would take them; none when the
  // caller wants everyone.
  std::shared_ptr<std::set<std::int64_t>> here;
  if (scope != MV_AI_SCOPE_ALL && !scope_dir.empty()) here = scope_assets(scope_dir, scope, MV_AI_KIND_ALL);
  std::size_t in_view = 0;
  if (here) {
    in_view = here->size();
  } else {
    std::lock_guard lock(assets_m_);
    in_view = assets_.size();
  }
  {
    std::lock_guard lock(models_m_);
    if (faces_) people = faces_->people(people_min_faces(in_view), here.get());
  }
  for (const person_row& p : people) {
    w.begin_object();
    w.key("id").integer(p.id);
    w.key("name").string(p.name);
    w.key("faces").integer(p.faces);
    w.key("cover_face").integer(p.cover.id);
    w.key("cover_path").string(p.cover.path);
    w.key("cover_ms").integer(p.cover.pts_ms);
    w.key("cover_box").begin_array();
    w.number(p.cover.x).number(p.cover.y).number(p.cover.w).number(p.cover.h);
    w.end_array();
    w.end_object();
  }
  w.end_array();
  return w.take();
}

result<std::string> engine::assets_of_size_json(std::uint64_t size) {
  if (!db_) return err(status::not_found);
  MV_TRY(std::vector<index_db::sized> files, db_->assets_of_size(size, 4096));
  json::writer w;
  w.begin_object().key("files").begin_array();
  for (const auto& f : files) w.begin_object().key("path").string(f.path).key("taken").integer(f.taken_at).end_object();
  w.end_array().end_object();
  return w.take();
}

result<std::string> engine::album_suggestions_json() {
  if (!db_) return err(status::not_found);
  std::lock_guard lock(suggest_m_);
  const auto now = std::chrono::steady_clock::now();
  const bool stale = suggest_json_.empty() || now - suggest_at_ > std::chrono::minutes(15);
  if (stale && !suggest_running_ && !stopping_) {
    if (suggest_thread_.joinable()) suggest_thread_.join();  // the last pass, finished
    suggest_running_ = true;
    suggest_thread_ = std::thread([this] {
      std::string json;
      try {
        json = compute_suggestions();
      } catch (...) {
        json.clear();  // a failed pass leaves the last answer
      }
      std::lock_guard l(suggest_m_);
      if (!json.empty()) {
        suggest_json_ = std::move(json);
        suggest_at_ = std::chrono::steady_clock::now();
      }
      suggest_running_ = false;
    });
  }
  if (suggest_json_.empty()) return std::string("{\"state\":\"computing\",\"suggestions\":[]}");
  return suggest_json_;
}

// One pass (docs/plans/albums.md §8): the index's photos and clips, their faces, and three
// readings of their stored vectors (screenshot or receipt, sharp versus blurred, near-duplicates
// of a neighbour), then suggest::suggest_all. No file is read and nothing leaves the machine.
// Without the picture model loaded the vectors are not read: sharpness is unknown and only a
// file named like a screenshot is left out. Without faces there are no people suggestions; without
// Places, names come from dates.
std::string engine::compute_suggestions() {
  auto rows = db_->album_rows();
  if (!rows || stopping_) return {};
  std::map<std::int64_t, faces_db::asset_faces> faces;
  {
    std::lock_guard lock(models_m_);
    if (faces_) faces = faces_->faces_by_asset();
  }
  if (stopping_) return {};
  // Screenshots, receipts and documents: the search's own calibrated answer to those words.
  std::set<std::int64_t> junk;
  for (const char* word : {"screenshot", "receipt", "document"}) {
    for (const vector_store::hit& h : picture_hits(word, {}, true, kPrecisionDefault)) junk.insert(h.asset);
    if (stopping_) return {};
  }
  // Sharp against blurred: the margin between two prompts, per asset (its best row).
  std::unordered_map<std::int64_t, float> sharp_s, blur_s;
  {
    loaded_clip answer;
    {
      std::lock_guard lock(models_m_);
      answer.model = answer_.model;
      answer.meta = answer_.meta;
    }
    const std::vector<float> sv = query_vector(answer, "a sharp, in-focus photo");
    const std::vector<float> bv = query_vector(answer, "a blurry, out of focus photo");
    if (!sv.empty() && !bv.empty()) {
      const std::size_t all = std::numeric_limits<std::size_t>::max();
      for (const auto& h : store_.scan(sv, {}, all, false, -2.0f, -2.0f)) {
        auto [it, fresh] = sharp_s.emplace(h.asset, h.score);
        if (!fresh) it->second = std::max(it->second, h.score);
      }
      if (stopping_) return {};
      for (const auto& h : store_.scan(bv, {}, all, false, -2.0f, -2.0f)) {
        auto [it, fresh] = blur_s.emplace(h.asset, h.score);
        if (!fresh) it->second = std::max(it->second, h.score);
      }
    }
  }
  if (stopping_) return {};
  std::vector<suggest::photo> photos;
  photos.reserve(rows->size());
  std::vector<std::int64_t> ids;
  // #833: what is blurred now is never a cover or a Highlight (sorted; empty while off).
  const std::vector<std::string> sensitive = sensitive_paths(nullptr);
  for (const index_db::album_row& r : *rows) {
    suggest::photo p;
    p.path = r.path;
    p.sensitive = std::binary_search(sensitive.begin(), sensitive.end(), r.path);
    p.when = r.when;
    p.video = r.kind == asset_kind::video;
    p.lat = r.lat;
    p.lon = r.lon;
    p.place = r.place;
    p.rating = r.rating;
    if (auto f = faces.find(r.id); f != faces.end()) {
      p.faces = f->second.faces;
      p.people = f->second.names;
    }
    const auto s = sharp_s.find(r.id);
    const auto b = blur_s.find(r.id);
    if (s != sharp_s.end() && b != blur_s.end()) {
      p.sharp = 1.0f / (1.0f + std::exp(-40.0f * (s->second - b->second)));
    }
    const std::u8string u8 = fs_path(r.path).filename().u8string();  // .string() throws on Windows
    std::string name(reinterpret_cast<const char*>(u8.data()), u8.size());
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    p.junk = junk.count(r.id) != 0 || name.find("screenshot") != std::string::npos ||
             name.find("screen shot") != std::string::npos;
    photos.push_back(std::move(p));
    ids.push_back(r.id);
  }
  // Near-duplicates: only where highlights look (the last two months), from the stored vectors.
  suggest::options o;
  o.now = static_cast<std::int64_t>(std::time(nullptr));
  std::vector<std::vector<float>> vec(photos.size());
  for (std::size_t i = 0; i < photos.size(); ++i) {
    if (photos[i].video || photos[i].when < o.now - 62 * 86400) continue;
    std::vector<float> v;
    if (store_.vector_of(ids[i], -1, v)) {
      float n = 0;
      for (float x : v) n += x * x;
      n = std::sqrt(n);
      if (n > 0) {
        for (float& x : v) x /= n;
        vec[i] = std::move(v);
      }
    }
  }
  suggest::mark_near_duplicates(photos, vec);
  if (stopping_) return {};
  // The timeline's trips and On this day first (their ids are the timeline's), then the rest.
  std::vector<suggest::suggestion> all = moment_suggestions();
  if (stopping_) return {};
  for (auto& s : suggest::suggest_all(std::move(photos), o)) all.push_back(std::move(s));
  return suggest::to_json(all, true);
}

std::string engine::person_faces_json(std::int64_t person) {
  json::writer w;
  w.begin_array();
  std::vector<face_row> faces;
  {
    std::lock_guard lock(models_m_);
    if (faces_) faces = faces_->faces_of(person);
  }
  for (const face_row& f : faces) {
    w.begin_object();
    w.key("face").integer(f.id);
    w.key("path").string(f.path);
    w.key("pts_ms").integer(f.pts_ms);
    w.key("box").begin_array();
    w.number(f.x).number(f.y).number(f.w).number(f.h);
    w.end_array();
    w.key("score").number(f.score);
    w.end_object();
  }
  w.end_array();
  return w.take();
}

expected engine::person_rename(std::int64_t person, const std::string& name, std::int64_t cover) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY_VOID(faces_->rename(person, name, cover));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

expected engine::person_merge(std::int64_t into, std::int64_t from) {
  MV_TRY(std::int64_t token, person_merge(into, from, 0, 0));
  (void)token;
  return {};
}

result<std::int64_t> engine::person_merge(std::int64_t into, std::int64_t from, std::int64_t cover_into,
                                          std::int64_t cover_from) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY(std::int64_t token, faces_->merge(into, from, cover_into, cover_from));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return token;
}

expected engine::person_merge_undo(std::int64_t token) {
  if (options_.read_only) return err(status::unsupported_format);
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY_VOID(faces_->undo_merge(token));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

expected engine::faces_assign(const std::vector<std::int64_t>& faces, std::int64_t person, bool pin, bool undo) {
  if (options_.read_only) return err(status::unsupported_format);
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY_VOID(faces_->assign(faces, person, pin, undo));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

expected engine::faces_pin(const std::vector<std::int64_t>& faces, bool pinned) {
  if (options_.read_only) return err(status::unsupported_format);
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY_VOID(faces_->set_pinned(faces, pinned));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

result<std::string> engine::faces_reject_json(const std::vector<std::int64_t>& faces) {
  if (options_.read_only) return err(status::unsupported_format);
  reject_result r;
  std::map<std::int64_t, std::string> names;
  {
    std::lock_guard lock(models_m_);
    if (!faces_) return err(status::invalid_arg);
    MV_TRY(reject_result got, faces_->reject(faces));
    r = std::move(got);
    for (const auto& [id, name] : faces_->names()) names[id] = name;
  }
  post(MV_ADDON_EVENT_AI_PEOPLE);
  json::writer w;
  w.begin_object();
  w.key("unassigned").integer(r.unassigned);
  w.key("spread").integer(r.spread);
  w.key("faces").begin_array();
  for (const reject_result::moved& m : r.faces) {
    w.begin_object();
    w.key("face").integer(m.face);
    w.key("from").integer(m.from);
    w.key("to").integer(m.to);
    w.key("pinned").boolean(m.pinned);
    w.end_object();
  }
  w.end_array();
  w.key("to").begin_array();
  for (const auto& [person, n] : r.to) {
    w.begin_object();
    w.key("id").integer(person);
    w.key("name").string(names.count(person) ? names[person] : std::string());
    w.key("faces").integer(n);
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

std::string engine::person_review_json(std::int64_t person) {
  // The vectors are copied under the People lock; the scoring (~0.1 s for a
  // person of 5 k faces) holds nothing, so a search or a rename never waits.
  review_snapshot snap;
  {
    std::lock_guard lock(models_m_);
    if (!faces_) return "[]";
    snap = faces_->review_begin(person);
  }
  const std::vector<face_review> rows = faces_db::review_finish(snap);
  json::writer w;
  w.begin_array();
  for (const face_review& r : rows) {
    w.begin_object();
    face_fields(w, r.face);
    w.key("score").number(r.face.score);
    w.key("pinned").boolean(r.face.pinned);
    w.key("quality").number(r.quality);
    w.key("support").number(r.support);
    w.key("rival").number(r.rival);
    w.key("rival_id").integer(r.rival_person);
    w.key("rival_name").string(r.rival_name);
    w.key("check").boolean(r.check);
    w.key("doubtful_pin").boolean(r.doubtful_pin);
    w.end_object();
  }
  w.end_array();
  return w.take();
}

std::string engine::unknown_faces_json(std::uint32_t offset, std::uint32_t limit) {
  // The queue in full, in answering order (faces_db::loose_finish), scored
  // with no lock held and kept until a person's faces or the unknown faces
  // change, so "Show more" pages it without scoring it again.
  std::vector<loose_face> rows;
  std::uint64_t total = 0;
  std::map<std::int64_t, std::string> names;
  loose_snapshot snap;
  bool fresh = false;
  {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (const auto& [id, name] : faces_->names()) names[id] = name;
      const std::uint64_t gen = faces_->generation() ^ (faces_->serial() << 1);
      std::lock_guard q(unknown_m_);
      if (unknown_gen_ != gen || !unknown_) {
        snap = faces_->loose_begin();
        snap.generation = gen;
        fresh = true;
      }
    }
  }
  std::shared_ptr<const std::vector<loose_face>> order;
  if (fresh) {
    auto sorted = std::make_shared<const std::vector<loose_face>>(faces_db::loose_finish(snap));
    std::lock_guard q(unknown_m_);
    unknown_ = sorted;
    unknown_gen_ = snap.generation;
    order = sorted;
  } else {
    std::lock_guard q(unknown_m_);
    order = unknown_;
  }
  if (order) {
    total = order->size();
    const std::size_t from = std::min<std::size_t>(offset, order->size());
    const std::size_t n = std::min<std::size_t>(std::min<std::uint32_t>(limit, 200), order->size() - from);
    rows.assign(order->begin() + static_cast<std::ptrdiff_t>(from),
                order->begin() + static_cast<std::ptrdiff_t>(from + n));
  }
  json::writer w;
  w.begin_object();
  w.key("total").integer(static_cast<std::int64_t>(total));
  w.key("faces").begin_array();
  for (const loose_face& l : rows) {
    w.begin_object();
    face_fields(w, l.face);
    w.key("quality").number(l.quality);
    w.key("suggest").integer(l.suggest);
    w.key("suggest_name").string(names.count(l.suggest) ? names[l.suggest] : std::string());
    w.key("score").number(l.score);
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

std::string engine::person_suggest_json(std::int64_t person, std::uint32_t limit) {
  suggest_snapshot snap;
  {
    std::lock_guard lock(models_m_);
    if (!faces_) return "{\"people\":[],\"faces\":[]}";
    snap = faces_->suggest_begin(person);
  }
  const person_suggestions sug = faces_db::suggest_finish(snap, std::min<std::uint32_t>(limit, 200));
  std::map<std::int64_t, person_row> rows;
  if (!sug.people.empty()) {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (person_row& p : faces_->people(0)) rows[p.id] = std::move(p);
    }
  }
  json::writer w;
  w.begin_object();
  w.key("people").begin_array();
  for (const auto& [id, score] : sug.people) {
    const auto it = rows.find(id);
    if (it == rows.end()) continue;
    w.begin_object();
    w.key("id").integer(id);
    w.key("score").number(score);
    w.key("faces").integer(it->second.faces);
    w.key("cover_face").integer(it->second.cover.id);
    w.key("cover_path").string(it->second.cover.path);
    w.key("cover_ms").integer(it->second.cover.pts_ms);
    w.key("cover_box").begin_array();
    w.number(it->second.cover.x).number(it->second.cover.y).number(it->second.cover.w).number(it->second.cover.h);
    w.end_array();
    w.end_object();
  }
  w.end_array();
  w.key("faces").begin_array();
  for (const auto& [f, score] : sug.faces) {
    w.begin_object();
    face_fields(w, f);
    w.key("score").number(score);
    w.end_object();
  }
  w.end_array();
  w.end_object();
  return w.take();
}

expected engine::face_reject(std::int64_t face) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY_VOID(faces_->reject(face));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return {};
}

result<std::string> engine::face_thumb(std::int64_t face) const {
  face_row f;
  {
    std::lock_guard lock(models_m_);
    if (!faces_) return err(status::invalid_arg);
    MV_TRY(face_row got, faces_->face(face));
    f = std::move(got);
  }
  return tile_of(f.path, f.pts_ms);
}

result<std::int64_t> engine::face_split(const std::vector<std::int64_t>& faces) {
  if (options_.read_only) return err(status::unsupported_format);  // a reader changes nothing
  std::lock_guard lock(models_m_);
  if (!faces_) return err(status::invalid_arg);
  MV_TRY(std::int64_t id, faces_->split(faces));
  post(MV_ADDON_EVENT_AI_PEOPLE);
  return id;
}

// ---- #832 Clear-out (S1) --------------------------------------------------------

clearout_db* engine::clearout_db_locked() {
  if (!clearout_ && !options_.read_only) {
    if (auto d = clearout_db::open(join(data_dir_, "clearout.db"))) clearout_ = std::move(*d);
  }
  return clearout_.get();
}

namespace {

std::string base_name(const std::string& path) {
  const std::size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

const char* kind_name(asset_kind k) { return k == asset_kind::video ? "video" : "photo"; }

float dot_n(const float* a, const float* b, std::size_t n) {
  float s[8] = {};
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    for (std::size_t k = 0; k < 8; ++k) s[k] += a[i + k] * b[i + k];
  }
  for (; i < n; ++i) s[0] += a[i] * b[i];
  return ((s[0] + s[1]) + (s[2] + s[3])) + ((s[4] + s[5]) + (s[6] + s[7]));
}

// "Ones like this": a candidate this close to an example kept is kept too.
constexpr float kLikeKeptCosine = 0.92f;
// The most items one "pile" answer lists.
constexpr std::int64_t kPileLimit = 500;

}  // namespace

std::string engine::clearout_json(const std::string& request) {
  std::lock_guard lock(clearout_m_);
  const auto req = json::parse(request);
  if (!req || req->k != json::kind::object) return R"({"error":"not a JSON object"})";
  return clearout_answer_locked(*req);
}

std::string engine::clearout_answer_locked(const json::value& req) {
  const std::string op = req.str("do") ? *req.str("do") : std::string();
  const std::string session = req.str("session") ? *req.str("session") : std::string();
  const auto error = [](const char* why) {
    json::writer w;
    w.begin_object().key("error").string(why).end_object();
    return w.take();
  };
  const bool writes = op == "decide" || op == "undo" || op == "keep_pile" || op == "keep_like" || op == "forget" ||
                      op == "commit" || op == "photos_binned" || op == "put_back" || op == "photos_journal" ||
                      op == "rates_reset";
  if (writes && options_.read_only) return error("read_only");
  clearout_db* cdb = clearout_db_locked();
  if (writes && !cdb) return error("unavailable");
  const std::int64_t now = req.integer("now").value_or(static_cast<std::int64_t>(std::time(nullptr)));

  // The asset a request names by its key, with its stamp and its root's path.
  struct named {
    std::int64_t id = 0, mtime = 0, size = 0;
    std::string place;
  };
  const auto find_key = [&](const std::string& key) -> std::optional<named> {
    auto a = db_->asset_by_path(key);
    if (!a) return std::nullopt;
    named n{a->id, a->mtime, static_cast<std::int64_t>(a->size), {}};
    for (const root_row& r : db_->roots()) {
      if (r.id == a->root_id) n.place = r.path;
    }
    return n;
  };

  if (op == "decide") {
    const std::string* key = req.str("key");
    const std::string* what = req.str("decision");
    if (!key || !what) return error("key and decision");
    clearout_row row;
    row.key = *key;
    if (*what == "keep") row.decision = clearout_decision::keep;
    else if (*what == "bin") row.decision = clearout_decision::bin;
    else if (*what == "skip") row.decision = clearout_decision::skip;
    else return error("decision");
    const auto a = find_key(*key);
    if (!a) return error("not_found");
    row.mtime = a->mtime;
    row.size = a->size;
    row.pile = req.str("pile") ? *req.str("pile") : std::string();
    row.session = session;
    row.at = now;
    // S8: counted under the item's own pile, never Likely junk (a review of
    // Likely junk names the pile it came from as "tally_pile").
    {
      const std::string* t = req.str("tally_pile");
      const std::string own = t ? *t : row.pile;
      const auto p = clearout::pile_from_id(own);
      if (p && *p != clearout::pile::likely_junk) row.tally = own;
    }
    if (!cdb->decide(row)) return error("io");
    return R"({"ok":true})";
  }
  if (op == "undo") {
    auto r = cdb->undo(session);
    if (!r) return error("io");
    json::writer w;
    w.begin_object().key("key");
    if (*r) w.string(**r);
    else w.null();
    w.end_object();
    return w.take();
  }
  if (op == "keep_pile") {
    const std::string* key = req.str("key");
    const std::string* pile_name = req.str("pile");
    if (!pile_name || !clearout::pile_from_id(*pile_name)) return error("pile");
    std::string place = req.str("place") ? *req.str("place") : std::string();
    if (place.empty() && key) {
      // The place is the item's root: its folder as indexed, or the library.
      if (auto a = find_key(*key)) place = a->place;
    }
    if (place.empty()) return error("place");
    // A place is a root as the index has it, or the rule would never match.
    bool known = false;
    for (const root_row& r : db_->roots()) known = known || r.path == place;
    if (!known) return error("place");
    if (!cdb->keep_pile(place, *pile_name, req.boolean("keep").value_or(true))) return error("io");
    json::writer w;
    w.begin_object().key("place").string(place).key("pile").string(*pile_name).end_object();
    return w.take();
  }
  if (op == "keep_like") {
    const std::string* key = req.str("key");
    if (!key) return error("key");
    if (!cdb->keep_like(*key, req.boolean("keep").value_or(true))) return error("io");
    return R"({"ok":true})";
  }
  if (op == "forget") {
    const json::value* keys = req.find("keys");
    if (!keys || keys->k != json::kind::array) return error("keys");
    std::vector<std::string> ks;
    for (const json::value& k : keys->a) {
      if (k.k == json::kind::string) ks.push_back(k.s);
    }
    if (!cdb->forget(ks)) return error("io");
    return R"({"ok":true})";
  }
  if (op == "rules") {
    json::writer w;
    w.begin_object().key("piles").begin_array();
    if (cdb) {
      for (const auto& [place, pile_name] : cdb->pile_keeps()) {
        w.begin_object().key("place").string(place).key("pile").string(pile_name).end_object();
      }
    }
    w.end_array().key("like").begin_array();
    if (cdb) {
      for (const std::string& k : cdb->like_keeps()) w.string(k);
    }
    w.end_array().end_object();
    return w.take();
  }
  // ---- S3: the bins happen, and are put back --------------------------------
  const auto keys_of = [&](const char* name) {
    std::vector<std::string> ks;
    if (const json::value* v = req.find(name); v && v->k == json::kind::array) {
      for (const json::value& k : v->a) {
        if (k.k == json::kind::string && !k.s.empty()) ks.push_back(k.s);
      }
    }
    return ks;
  };
  if (op == "photos_journal") {
    // #832 S4: before the chrome asks PhotoKit, the staged Photos bins it is
    // about to delete go into the host's clear-out journal, so the backup
    // moves their copies however many there are. Only bins still staged.
    // "withdraw": the ones the person then declined in the system's prompt.
    const bool withdraw = req.boolean("withdraw").value_or(false);
    const auto staged_rows = cdb->decisions();
    std::vector<std::string> ks;
    for (const std::string& k : keys_of("keys")) {
      const auto d = staged_rows.find(k);
      if (is_photos_key(k) && (withdraw || (d != staged_rows.end() && d->second.decision == clearout_decision::bin))) {
        ks.push_back(k);
      }
    }
    if (ks.empty()) return R"({"noted":0})";
    if (auto noted = host_.note_deleted_photos(ks, withdraw); !noted) {
      return error(noted.error() == status::unsupported_format ? "unsupported" : "io");
    }
    json::writer w;
    w.begin_object().key("noted").integer(static_cast<std::int64_t>(ks.size())).end_object();
    return w.take();
  }
  if (op == "photos_binned") {
    // The chrome's PhotoKit delete went through (the system asked): recorded,
    // for the backups (S4), and the decisions forgotten.
    const std::int64_t run = req.integer("run").value_or(0);
    if (run <= 0) return error("run");
    const auto staged_rows = cdb->decisions();
    for (const std::string& k : keys_of("keys")) {
      const auto d = staged_rows.find(k);
      if (!is_photos_key(k) || d == staged_rows.end() || d->second.decision != clearout_decision::bin) continue;
      clearout_db::binned_row row{run, k, "photos", {}, d->second.size, d->second.pile, now, false};
      if (!cdb->binned(row)) return error("io");
    }
    return R"({"ok":true})";
  }
  if (op == "last_run") {
    json::writer w;
    w.begin_object().key("items").begin_array();
    std::int64_t run = 0;
    if (cdb) {
      for (const clearout_db::binned_row& r : cdb->last_run()) {
        run = r.run;
        w.begin_object().key("key").string(r.key).key("place").string(r.place).key("bytes").integer(r.size);
        w.key("pile").string(r.pile).key("when").integer(r.when).key("put_back").boolean(r.put_back);
        w.end_object();
      }
    }
    w.end_array().key("run").integer(run).end_object();
    return w.take();
  }
  if (op == "put_back") {
    if (!host_.has_trash()) return error("unsupported");
    const std::vector<std::string> only = keys_of("keys");
    const std::set<std::string> wanted(only.begin(), only.end());
    json::writer w;
    w.begin_object().key("items").begin_array();
    for (const clearout_db::binned_row& r : cdb->last_run()) {
      if (r.put_back || r.place == "photos" || (!wanted.empty() && !wanted.count(r.key))) continue;
      const char* why = nullptr;
      if (r.at.empty()) {
        why = "unknown";  // binned, but the host never said where
      } else if (auto back = host_.put_back_item(r.key, r.at); !back) {
        why = back.error() == status::not_found ? "gone" : "failed";
      } else if (!*back) {
        why = "taken";
      }
      // Put back, no longer in the bin, or never known where: this run has no
      // more of it. "taken" and "failed" stay, to be tried again.
      if (!why || std::string_view(why) == "gone" || std::string_view(why) == "unknown") {
        (void)cdb->put_back(r.run, r.key);
      }
      w.begin_object().key("key").string(r.key).key("ok").boolean(!why);
      if (why) w.key("why").string(why);
      w.end_object();
    }
    w.end_array().end_object();
    return w.take();
  }

  // S8: how often each pile was binned or kept here; never sent anywhere.
  if (op == "rates") {
    const auto rates = cdb ? cdb->rates() : std::unordered_map<std::string, clearout_db::rate>{};
    json::writer w;
    w.begin_object().key("piles").begin_array();
    for (std::size_t p = 0; p < clearout::kPiles; ++p) {
      const std::string id(clearout::pile_id(static_cast<clearout::pile>(p)));
      const auto r = rates.find(id);
      const clearout_db::rate t = r == rates.end() ? clearout_db::rate{} : r->second;
      w.begin_object().key("id").string(id).key("bins").integer(t.bins).key("keeps").integer(t.keeps);
      w.key("demoted").boolean(clearout::demoted_by(t.bins, t.keeps)).end_object();
    }
    w.end_array().key("min_decided").integer(clearout::kRateMinDecided).key("bar").number(clearout::kRateBar);
    w.end_object();
    return w.take();
  }
  if (op == "rates_reset") {
    if (!cdb) return error("unavailable");
    if (!cdb->rates_reset()) return error("io");
    return R"({"ok":true})";
  }

  if (op != "summary" && op != "pile" && op != "staged" && op != "commit" && op != "counts") {
    return error("unknown request");
  }

  // ---- the candidates ----------------------------------------------------------
  const std::vector<index_db::clearout_source> sources = db_->clearout_sources();
  std::unordered_map<std::string, clearout_row> decided;
  std::set<std::pair<std::string, std::string>> kept_piles;
  std::vector<std::string> like_keys;
  if (cdb) {
    decided = cdb->decisions();
    for (auto& pk : cdb->pile_keeps()) kept_piles.insert(std::move(pk));
    like_keys = cdb->like_keeps();
  }
  const bool staged_op = op == "staged" || op == "commit";
  const std::string dir = req.str("dir") ? *req.str("dir") : std::string();
  const auto scope =
      static_cast<std::uint32_t>(req.integer("scope").value_or(dir.empty() ? MV_AI_SCOPE_ALL : MV_AI_SCOPE_TREE));
  const auto allow = staged_op ? std::function<bool(std::int64_t)>([](std::int64_t) { return true; })
                               : scope_filter(dir, scope, MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS);

  // People the person has named, and where they are (one query).
  std::unordered_set<std::int64_t> named_assets;
  std::shared_ptr<infer::embedder> tower;
  std::string tower_spec;
  {
    std::lock_guard lock(models_m_);
    if (faces_) {
      for (std::int64_t id : faces_->named_assets()) named_assets.insert(id);
    }
    tower = answer_.model;
    tower_spec = answer_.meta.spec_key;
  }
  // The looks prompts, embedded once per tower.
  if (tower && tower_spec != looks_spec_) {
    looks_text_.clear();
    bool every = true;
    for (const clearout::looks_prompt& lp : clearout::looks_prompts()) {
      auto v = tower->embed_text(lp.text);
      if (!v) {
        every = false;
        break;
      }
      looks_text_.push_back(std::move(*v));
    }
    if (!every) looks_text_.clear();
    looks_spec_ = every ? tower_spec : std::string();
  }
  const bool can_look = !looks_text_.empty() && store_.dim() == looks_text_.front().size();

  clearout::policy pol;
  pol.now = now;
  if (auto d = req.integer("min_age_days")) pol.min_age_days = *d;
  std::uint32_t demoted = 0;
  if (cdb) {
    for (const auto& [id, r] : cdb->rates()) {
      const auto p = clearout::pile_from_id(id);
      if (p && clearout::demoted_by(r.bins, r.keeps)) demoted |= clearout::bit(*p);
    }
  }
  pol.demoted = demoted;

  // First pass: the facts, and a verdict without the tower's look.
  struct item {
    const index_db::clearout_source* src = nullptr;
    std::string name;
    clearout::facts f;
    clearout::verdict v;
    bool staged = false;
  };
  std::vector<item> all;
  all.reserve(sources.size());
  for (const index_db::clearout_source& c : sources) {
    if (!allow(c.id)) continue;
    const auto d = decided.find(c.path);
    const bool staged = d != decided.end() && d->second.decision == clearout_decision::bin;
    if (staged_op != staged) continue;  // "staged" judges the bins only; the piles leave them out
    if (d != decided.end() && d->second.decision == clearout_decision::skip && d->second.session == session &&
        !session.empty()) {
      continue;
    }
    item it;
    it.src = &c;
    it.staged = staged;
    it.name = c.name.empty() ? base_name(c.path) : c.name;
    clearout::facts& f = it.f;
    if (d != decided.end() && d->second.decision == clearout_decision::keep) f.decided |= clearout::kKept;
    f.kind = c.kind;
    f.bytes = c.size;
    f.width = c.width;
    f.height = c.height;
    f.audio = c.audio;
    f.peak_db = c.peak_db;  // S6: when the sound pass read it whole
    f.software = c.software;
    const bool photos = is_photos_key(c.path);
    // A file's tags say whether a camera made it, once read; the Photos
    // library's listing never says, so it is left unknown there.
    if (!photos && c.tags > 0) f.camera = c.camera;
    // Fail closed (#832 review): what protects an item must have been read.
    // A file's rating and label come with tags level 2, a Photos item's
    // favourite, album and edit with its flags (level 5).
    if ((!photos && c.tags < 2) || (photos && !c.photos_flags)) f.decided |= clearout::kNotRead;
    f.taken_at = c.taken_at;
    f.mtime = c.mtime;
    f.rating = c.rating;
    f.labelled = c.labelled;
    f.photos_flags = c.photos_flags;
    f.duration_ms = c.duration_ms;
    f.live = c.live;
    if (c.pixels) {
      pixel_measure m;
      m.edge = c.pixels->edge;
      m.mean = c.pixels->mean;
      m.spread = c.pixels->spread;
      m.sharp = c.pixels->sharp;
      m.dark = c.pixels->dark;
      m.bright = c.pixels->bright;
      f.pixels = m;
    }
    f.text = c.text;
    f.named_person = named_assets.count(c.id) != 0;
    for (std::size_t p = 0; p < clearout::kPiles; ++p) {
      if (kept_piles.count({c.root_path, std::string(clearout::pile_id(static_cast<clearout::pile>(p)))})) {
        f.kept_piles |= 1u << p;
      }
    }
    all.push_back(std::move(it));
  }
  // The names are in `all` now, which no longer moves: the facts point there.
  std::unordered_set<std::int64_t> want;  // assets whose vector the second pass reads
  for (item& it : all) {
    it.f.name = it.name;
    it.v = clearout::judge(it.f, pol);
    // The tower's look can change the answer for anything in a pile (a
    // document or an identity card protects it), anything with no camera (a
    // meme), anything dark (a pocket); the examples kept, for anything in a pile.
    const bool dark = it.src->pixels && it.src->pixels->mean < 0.25f;
    const bool in_pile = it.v.piles != 0 || it.staged;
    if ((can_look && (in_pile || it.f.camera != true || dark)) || (!like_keys.empty() && in_pile)) {
      want.insert(it.src->id);
    }
  }
  std::vector<std::vector<float>> like_vecs;
  if (!like_keys.empty()) {
    std::unordered_set<std::int64_t> like_ids;
    {
      std::lock_guard lock(assets_m_);
      for (const std::string& k : like_keys) {
        if (auto it = asset_by_key_.find(path_key(k)); it != asset_by_key_.end()) like_ids.insert(it->second);
      }
    }
    for (auto& [id, v] : store_.first_vectors(like_ids)) like_vecs.push_back(std::move(v));
  }
  // One pass over the store for every vector wanted (#832 review: not one scan per item).
  const auto vecs = store_.first_vectors(want);
  // S6: every clip's moments at a glance (a clip's stillness puts it in a
  // pile on its own, so not only those already in one), in one more pass.
  std::unordered_set<std::int64_t> clip_ids;
  for (const item& it : all) {
    if (it.f.kind == asset_kind::video && !it.f.live) clip_ids.insert(it.src->id);
  }
  const auto moments = store_.moment_summaries(clip_ids);
  const std::unordered_set<std::int64_t> read_whole = tower_spec.empty() ? std::unordered_set<std::int64_t>{} : db_->clips_read(tower_spec);
  std::vector<float> scores(clearout::looks_prompts().size());
  const auto look_of = [&](const std::vector<float>& v) {
    for (std::size_t i = 0; i < looks_text_.size(); ++i) scores[i] = dot_n(v.data(), looks_text_[i].data(), v.size());
    return clearout::looks_of(scores);
  };
  for (item& it : all) {
    const auto m = moments.find(it.src->id);
    if (m != moments.end()) {
      if (read_whole.count(it.src->id)) {
        it.f.moments = m->second.count;
        it.f.moments_alike = m->second.least_alike;
      }
      // What a clip looks like over its length, not its first moment.
      if (can_look && m->second.mean.size() == looks_text_.front().size()) it.f.look = look_of(m->second.mean);
    }
    if (!want.count(it.src->id)) continue;
    const auto v = vecs.find(it.src->id);
    const bool has_vec = v != vecs.end() && !v->second.empty();
    if (can_look && has_vec && v->second.size() == looks_text_.front().size() && m == moments.end()) {
      it.f.look = look_of(v->second);
    }
    if (!like_keys.empty()) {
      if (!has_vec) {
        it.f.decided |= clearout::kNotRead;  // nothing to compare with what was kept: not yet
      } else {
        for (const std::vector<float>& lv : like_vecs) {
          if (lv.size() == v->second.size() && dot_n(lv.data(), v->second.data(), lv.size()) >= kLikeKeptCosine) {
            it.f.decided |= clearout::kLikeKept;
            break;
          }
        }
      }
    }
  }
  std::vector<const item*> items;
  std::array<std::uint64_t, 32> protected_by{};
  std::uint64_t protected_count = 0;
  for (item& it : all) {
    clearout::facts& f = it.f;
    // A still the tower could not look at cannot be cleared of being an
    // identity document unless words were read off it (fail closed).
    if (f.kind == asset_kind::photo && !f.look && f.text.empty()) f.decided |= clearout::kNotRead;
    it.v = clearout::judge(f, pol);
    if (it.staged) continue;
    if (it.v.protects != 0) {
      // Counted only for what it would otherwise have been: a camera photo is
      // not "protected", it was never a candidate.
      clearout::facts bare = f;
      bare.decided = 0;
      bare.kept_piles = 0;
      if (bare.photos_flags) *bare.photos_flags &= ~(kPhotosFavorite | kPhotosInAlbum | kPhotosEdited);
      if (bare.rating > 0) bare.rating = 0;
      bare.labelled = false;
      bare.named_person = false;
      bare.text = {};
      if (bare.look) {
        for (clearout::look k : {clearout::look::receipt, clearout::look::identity, clearout::look::ticket,
                                 clearout::look::document}) {
          (*bare.look)[static_cast<std::size_t>(k)] = 0;
        }
      }
      clearout::policy any = pol;
      any.min_age_days = 0;
      if (clearout::judge(bare, any).piles != 0) {
        ++protected_count;
        for (unsigned b = 0; b < 32; ++b) {
          if (it.v.protects & (1u << b)) ++protected_by[b];
        }
      }
      continue;
    }
    if (it.v.piles != 0) items.push_back(&it);
  }
  std::uint64_t staged_count = 0;
  std::int64_t staged_bytes = 0;
  for (const index_db::clearout_source& c : sources) {
    const auto d = decided.find(c.path);
    if (d != decided.end() && d->second.decision == clearout_decision::bin && allow(c.id)) {
      ++staged_count;
      staged_bytes += c.size;
    }
  }

  if (op == "commit") {
    // "Move to the Trash" on the final summary, for the ticked items: each
    // judged again as the summary showed it, and only a bin still staged,
    // there, unchanged and not protected now goes. Files and a server's go
    // through the host, one at a time; a Photos item is the chrome's (PhotoKit
    // asks the person), so it is only answered back.
    if (!host_.has_trash()) return error("unsupported");
    std::int64_t run = req.integer("run").value_or(0);
    if (run <= 0) {
      auto r = cdb->begin_run();
      if (!r) return error("io");
      run = *r;
    }
    std::unordered_map<std::string, const item*> judged;
    for (const item& it : all) judged.emplace(it.src->path, &it);
    std::unordered_map<std::string, const index_db::clearout_source*> by_key;
    for (const auto& c : sources) by_key.emplace(c.path, &c);
    std::unordered_map<std::string, clearout_row> bins;
    for (clearout_row& r : cdb->staged()) bins.emplace(r.key, std::move(r));
    json::writer w;
    w.begin_object().key("run").integer(run).key("items").begin_array();
    for (const std::string& key : keys_of("keys")) {
      const char* why = nullptr;
      bool photos_item = false;
      const auto b = bins.find(key);
      const auto src = by_key.find(key);
      const auto j = judged.find(key);
      if (b == bins.end()) {
        why = "not_staged";
      } else if (src == by_key.end()) {
        why = "gone";
      } else if (src->second->mtime != b->second.mtime || src->second->size != b->second.size) {
        why = "changed";
      } else if (j == judged.end() || j->second->v.protects != 0) {
        why = "protected";
      } else if (is_photos_key(key)) {
        photos_item = true;
      } else if (auto now_on_disk = key.starts_with("remote:") ? result<host::stat_result>(host::stat_result{
                                                                     static_cast<std::uint64_t>(b->second.size),
                                                                     b->second.mtime, false})
                                                               : host_.stat(key);
                 !now_on_disk) {
        // The file as it is now, not as last indexed: an edit the index has not
        // seen yet is not binned. (A server's file is as its listing says.)
        why = now_on_disk.error() == status::not_found ? "gone" : "failed";
      } else if (static_cast<std::int64_t>(now_on_disk->size) != b->second.size ||
                 now_on_disk->mtime != b->second.mtime) {
        why = "changed";
      } else {
        auto t = host_.trash_item(key);
        if (!t) {
          why = t.error() == status::not_found ? "gone" : "failed";
        } else if (t->refused) {
          why = "no_trash";
        } else {
          const bool server = key.starts_with("remote:");
          clearout_db::binned_row row{run, key, server ? "server" : "disk", t->at, b->second.size, b->second.pile,
                                      now, false};
          // Binned already: a record that fails leaves it without a Put back, never binned twice.
          if (!cdb->binned(row)) why = "unrecorded";
        }
      }
      w.begin_object().key("key").string(key);
      if (photos_item) {
        w.key("photos").boolean(true);
      } else {
        w.key("ok").boolean(!why || std::string_view(why) == "unrecorded");
        if (why) w.key("why").string(why);
      }
      w.end_object();
    }
    w.end_array().end_object();
    return w.take();
  }

  if (staged_op) {
    // The final summary's list: every bin, whether the item changed since,
    // and whether it is protected now (favourited meanwhile: S3 will not bin it).
    std::unordered_map<std::string, const item*> judged;
    for (const item& it : all) judged.emplace(it.src->path, &it);
    std::unordered_map<std::string, const index_db::clearout_source*> by_key;
    for (const auto& c : sources) by_key.emplace(c.path, &c);
    json::writer w;
    w.begin_object().key("items").begin_array();
    std::int64_t bytes = 0;
    if (cdb) {
      for (const clearout_row& r : cdb->staged()) {
        const auto it = by_key.find(r.key);
        const bool gone = it == by_key.end();
        const bool changed = !gone && (it->second->mtime != r.mtime || it->second->size != r.size);
        const auto j = judged.find(r.key);
        const std::uint32_t protects = j == judged.end() ? 0 : j->second->v.protects;
        w.begin_object().key("key").string(r.key).key("pile").string(r.pile);
        w.key("place").string(gone ? std::string() : it->second->root_path);
        w.key("bytes").integer(gone ? 0 : it->second->size);
        w.key("gone").boolean(gone).key("changed").boolean(changed);
        w.key("protected").begin_array();
        for (unsigned b = 0; b < 32; ++b) {
          if (protects & (1u << b)) w.string(clearout::protect_id(1u << b));
        }
        w.end_array().end_object();
        if (!gone) bytes += it->second->size;
      }
    }
    w.end_array().key("bytes").integer(bytes).end_object();
    return w.take();
  }

  // S8's dry run: how many in each pile, and nothing about any one item (no
  // key, name or picture), for a session measuring on a real library.
  // "judged": every photo and clip in scope looked at (camera photos and
  // protected ones too), less those already staged; "staged": the bins
  // waiting for Move to the Trash, as the summary says.
  if (op == "counts") {
    std::array<std::pair<std::uint64_t, std::int64_t>, clearout::kPiles> n{};
    const auto judged = static_cast<std::uint64_t>(all.size());
    for (const item* it : items) {
      for (std::size_t p = 0; p < clearout::kPiles; ++p) {
        if (it->v.piles & (1u << p)) {
          n[p].first++;
          n[p].second += it->src->size;
        }
      }
    }
    json::writer w;
    w.begin_object().key("judged").integer(static_cast<std::int64_t>(judged)).key("piles").begin_array();
    for (std::size_t p = 0; p < clearout::kPiles; ++p) {
      w.begin_object().key("id").string(clearout::pile_id(static_cast<clearout::pile>(p)));
      w.key("count").integer(static_cast<std::int64_t>(n[p].first)).key("bytes").integer(n[p].second);
      w.key("demoted").boolean((demoted & (1u << p)) != 0).end_object();
    }
    w.end_array();
    w.key("protected").integer(static_cast<std::int64_t>(protected_count)).key("protected_by").begin_object();
    for (unsigned b = 0; b < 32; ++b) {
      if (protected_by[b]) w.key(clearout::protect_id(1u << b)).integer(static_cast<std::int64_t>(protected_by[b]));
    }
    w.end_object();
    w.key("staged").integer(static_cast<std::int64_t>(staged_count)).key("staged_bytes").integer(staged_bytes);
    w.key("looks").boolean(can_look).end_object();
    return w.take();
  }

  if (op == "summary") {
    struct tally {
      std::uint64_t count = 0;
      std::int64_t bytes = 0;
      std::vector<const item*> top;
    };
    std::array<tally, clearout::kPiles> piles{};
    for (const item* it : items) {
      for (std::size_t p = 0; p < clearout::kPiles; ++p) {
        if (!(it->v.piles & (1u << p))) continue;
        piles[p].count++;
        piles[p].bytes += it->src->size;
        piles[p].top.push_back(it);
      }
    }
    json::writer w;
    w.begin_object().key("piles").begin_array();
    for (std::size_t p = 0; p < clearout::kPiles; ++p) {
      tally& t = piles[p];
      if (t.count == 0) continue;
      std::partial_sort(t.top.begin(), t.top.begin() + std::min<std::size_t>(6, t.top.size()), t.top.end(),
                        [](const item* a, const item* b) {
                          return a->v.score != b->v.score ? a->v.score > b->v.score : a->src->id < b->src->id;
                        });
      w.begin_object().key("id").string(clearout::pile_id(static_cast<clearout::pile>(p)));
      w.key("count").integer(static_cast<std::int64_t>(t.count)).key("bytes").integer(t.bytes);
      w.key("demoted").boolean((demoted & (1u << p)) != 0);  // S8: shown last, "you keep most of these"
      w.key("sample").begin_array();
      for (std::size_t i = 0; i < t.top.size() && i < 6; ++i) w.string(t.top[i]->src->path);
      w.end_array().end_object();
    }
    w.end_array();
    w.key("protected").integer(static_cast<std::int64_t>(protected_count)).key("protected_by").begin_object();
    for (unsigned b = 0; b < 32; ++b) {
      if (protected_by[b]) w.key(clearout::protect_id(1u << b)).integer(static_cast<std::int64_t>(protected_by[b]));
    }
    w.end_object();
    w.key("staged").integer(static_cast<std::int64_t>(staged_count)).key("staged_bytes").integer(staged_bytes);
    w.key("looks").boolean(can_look);
    w.end_object();
    return w.take();
  }

  // op == "pile"
  const std::string* pile_name = req.str("pile");
  const auto which = pile_name ? clearout::pile_from_id(*pile_name) : std::nullopt;
  if (!which) return error("pile");
  std::vector<const item*> in;
  for (const item* it : items) {
    if (it->v.in(*which)) in.push_back(it);
  }
  std::sort(in.begin(), in.end(), [](const item* a, const item* b) {
    return a->v.score != b->v.score ? a->v.score > b->v.score : a->src->id < b->src->id;
  });
  const std::int64_t offset = std::max<std::int64_t>(0, req.integer("offset").value_or(0));
  const std::int64_t limit = std::clamp<std::int64_t>(req.integer("limit").value_or(100), 1, kPileLimit);
  json::writer w;
  w.begin_object().key("pile").string(*pile_name).key("total").integer(static_cast<std::int64_t>(in.size()));
  w.key("items").begin_array();
  for (std::int64_t i = offset; i < static_cast<std::int64_t>(in.size()) && i < offset + limit; ++i) {
    const item& it = *in[static_cast<std::size_t>(i)];
    const index_db::clearout_source& c = *it.src;
    w.begin_object().key("id").integer(c.id).key("key").string(c.path).key("kind").string(kind_name(c.kind));
    w.key("bytes").integer(c.size).key("w").integer(c.width).key("h").integer(c.height);
    w.key("ms").integer(c.duration_ms).key("when").integer(c.taken_at ? *c.taken_at : c.mtime);
    w.key("score").number(it.v.score).key("screen").string(it.v.screen);
    w.key("reasons").begin_array();
    for (unsigned b = 0; b < 64; ++b) {
      if (it.v.reasons & (1ull << b)) w.string(clearout::reason_id(1ull << b));
    }
    w.end_array().key("piles").begin_array();
    for (std::size_t p = 0; p < clearout::kPiles; ++p) {
      if (it.v.piles & (1u << p)) w.string(clearout::pile_id(static_cast<clearout::pile>(p)));
    }
    w.end_array().end_object();
  }
  w.end_array().end_object();
  return w.take();
}

}  // namespace mv::ai
