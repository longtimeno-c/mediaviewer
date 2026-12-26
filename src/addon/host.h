// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The host side of an add-on: the function table (mediaviewer_addon.h) built
// over the core's own io, pairing and volume ports, and the loader that maps
// a verified add-on's library and calls its one export.
//
// Metadata reads, thumbnails, the completion queue and "is the present loop
// busy" belong to each host (the Windows ABI session, the Mac app), so they
// are injected as host_services. Portable; the loader has a _win and a _mac
// half (D9).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <mediaviewer/mediaviewer_addon.h>

#include "addon/index_locations.h"
#include "addon/media.h"
#include "addon/slots.h"
#include "addon/store.h"
#include "core/result.h"
#include "io/tree_watch.h"
#include "io/volume.h"

namespace mv::addon {

struct host_services {
  std::function<bool(const std::string& path, mv_addon_capture& out)> capture;
  // #291: the host table's tag_facts (meta_cache.db). Empty: not served.
  std::function<bool(const std::string& path, mv_addon_tag_facts& out)> tag_facts;
  std::function<result<std::string>(const std::string& path)> thumbnail;
  std::function<void(const mv_addon_event& event)> post;
  std::function<bool()> should_yield;
  // v2 (Milestone H): pixels. Each host installs media::* (abi/addon_media.h); tests
  // inject fakes. Empty means MV_ERR_UNSUPPORTED_FORMAT at the thunk.
  std::function<result<rgb_image>(const std::string& path, std::uint32_t max_edge)> still_rgb;
  std::function<result<std::unique_ptr<video_sampler>>(const std::string& path,
                                                      const sampler_options& options)>
      open_sampler;
  std::function<result<rgb_image>(const std::string& path, std::int64_t pts_ms,
                                  std::uint32_t max_edge)>
      video_frame;
  std::function<result<std::string>(const std::string& path, std::int64_t pts_ms,
                                    const rgb_image* image)>
      moment_thumbnail;
  std::function<result<std::unique_ptr<audio_stream>>(const std::string& path,
                                                      std::uint32_t sample_rate,
                                                      std::int64_t start_ms)>
      open_audio;
  // Sharing an index (docs/design/17): the cache's JPEG-512 bytes for a still
  // (pts_ms < 0) or a moment, looked up only; and storing bytes made elsewhere.
  std::function<result<std::vector<std::uint8_t>>(const std::string& path, std::int64_t pts_ms)>
      thumbnail_jpeg;
  std::function<expected(const std::string& path, std::int64_t pts_ms,
                         std::span<const std::uint8_t> jpeg)>
      store_thumbnail_jpeg;
  // The Recycle Bin / Trash for one file (PR 54, find duplicates): true when
  // it went to the bin, false when the location has none and nothing was
  // removed. Never a permanent delete. Empty leaves the table's recycle_file
  // NULL, and an add-on offers no delete.
  std::function<result<bool>(const std::string& path)> recycle;
  // #832 S3, Clear-out: one item (a file path or a remote key) to its place's
  // bin, `refused` when it has none (nothing removed), `at` where it went;
  // and that undone (false: a file of the name is there now, both kept).
  // Empty leaves the table's trash_item / put_back_item NULL.
  struct trashed {
    bool refused = false;
    std::string at;
  };
  std::function<result<trashed>(const std::string& key)> trash_item;
  std::function<result<bool>(const std::string& key, const std::string& at)> put_back_item;
  // #832 S4: the clear-out journal (Photos keys deleted on purpose). Empty:
  // the table's note_deleted_photos stays NULL.
  std::function<bool(const std::vector<std::string>& keys, bool withdraw)> note_deleted_photos;
  // The verified folder of an installed piece of the add-on's family.
  // loaded_addon::load fills it from the store when left empty.
  std::function<result<std::string>(const std::string& piece_id)> piece_dir;
  // This add-on's value for a key on its own settings page, as JSON text
  // (docs/design/25 "Settings page", PR 56). loaded_addon::load fills it from
  // the add-on's manifest and the settings store when left empty.
  std::function<result<std::string>(const std::string& key)> setting;
  // v3 (docs/design/25 PRs 58-59): the screens and slots registry the add-on's
  // contributions attach to and its v3 calls post into. nullptr = the
  // process's (default_slots()); tests pass their own.
  slot_registry* slots = nullptr;
  // A file's coordinates from the host's metadata read (location_of /
  // locations_in, cached by path + size + mtime). Empty: every file has none.
  location_reader location;
  // #406: a clip's chapter titles and text subtitle cues (meta/cues.h in both
  // hosts). Empty leaves the table's read_cues NULL. The visitor returning
  // false stops the read (status::cancelled).
  struct cue {
    std::uint32_t kind = MV_ADDON_CUE_SUBTITLE;
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
    std::string text;
  };
  std::function<expected(const std::string& path, std::int64_t start_ms, std::int64_t max_ms, std::uint32_t max_cues,
                         const std::function<bool(const cue&)>& visit)>
      read_cues;
  // #354: a document's text (media::document_text: a DOCX through codec/'s
  // own reader; a PDF is the pack's, so unsupported_format). Empty leaves the
  // table's document_text NULL. The visitor returning false stops the read.
  std::function<expected(const std::string& path, const std::function<bool(const document_line&)>& visit)>
      document_text;
  // #398: the Local search index's located assets (the host table's
  // locations_of_index). Empty: the process's published source
  // (addon/index_locations.h), which each host fills from the AI pack while it
  // is attached. Tests inject a fake.
  std::function<expected(const index_location_visit& visit)> index_locations;
  // #441: the index's assets in a place (the host table's place_matches).
  // Empty: the slot registry's Local search provider for `place:`
  // (slot_registry::provider_paths, Places). Tests inject a fake.
  std::function<result<std::vector<std::string>>(const std::string& place, const std::function<bool()>& keep_going)>
      place_matches;
  // #297: a file's sound at full quality, and a new file beside it with
  // sound the add-on made (abi/addon_media.h). Empty leaves the table's
  // sound_* rows NULL.
  std::function<result<std::unique_ptr<sound_stream>>(const std::string& path, std::uint32_t sample_rate,
                                                      std::uint32_t channels)>
      open_sound;
  std::function<result<std::unique_ptr<sound_sink>>(const std::string& source, std::uint32_t sample_rate,
                                                    std::uint32_t channels, const std::string& suffix)>
      open_sound_writer;
  // #297 slice 5: a clip's frames, and a new clip beside it (abi/addon_media.h).
  // Empty leaves the table's frames_* / clip_write_* rows NULL.
  std::function<result<std::unique_ptr<picture_source>>(const std::string& path)> open_frames;
  std::function<result<std::unique_ptr<picture_sink>>(const std::string& source, const picture_out& out)>
      open_clip_writer;
  // #297 slice 3: a photo at full resolution, and a new photo beside it
  // (abi/addon_media.h). Empty leaves the table's still_* rows NULL.
  std::function<result<rgb_image>(const std::string& path)> full_still;
  // Slice 7: the Remove brush's dabs (u, v, r triples) over the photo being
  // edited at `path`; empty when none.
  std::function<std::vector<float>(const std::string& path)> still_mask;
  // docs/plans/edit-refresh.md S10: the AI pack's faces in a picture and, with
  // `other`, each one's People cosine to the same face changed (the table's
  // still_faces). Empty leaves the row NULL. Hosts give the published source
  // (addon/index_locations.h ai_faces_json); tests inject a fake.
  std::function<result<std::string>(const std::uint8_t* rgb, std::uint32_t width, std::uint32_t height,
                                    std::uint32_t stride, const std::uint8_t* other)>
      still_faces;
  // docs/plans/edit-refresh.md S6: Extend's frame dragged past the edges of
  // the photo being edited at `path` (left, top, right, bottom fractions of
  // the edited picture); all 0 when none. Empty leaves still_extend NULL.
  std::function<std::array<float, 4>(const std::string& path)> still_extend;
  // The phone's catalogue (docs/plans/mobile.md §5): a smaller JPEG of a JPEG
  // (media::jpeg_shrink). Empty leaves jpeg_shrink NULL.
  std::function<result<std::vector<std::uint8_t>>(std::span<const std::uint8_t> jpeg, std::uint32_t max_edge,
                                                  std::uint32_t quality)>
      jpeg_shrink;
  // A person's round cover cut from a JPEG (media::jpeg_face_crop). Empty
  // leaves jpeg_face_crop NULL.
  std::function<result<std::vector<std::uint8_t>>(std::span<const std::uint8_t> jpeg, std::array<float, 4> box,
                                                  std::uint32_t max_edge, std::uint32_t quality)>
      jpeg_face_crop;
  // The faces a camera marked in a still's XMP (meta::read_face_regions),
  // oriented as shown. Empty leaves face_hints NULL.
  std::function<std::vector<mv_addon_face_hint>(const std::string& path)> face_hints;
  // #833: a JPEG tile blurred past recognition (image::blur_thumb_jpeg).
  // Empty leaves jpeg_sensitive_blur NULL.
  std::function<result<std::vector<std::uint8_t>>(std::span<const std::uint8_t> jpeg)> jpeg_sensitive_blur;
  // A JPEG-512 made now and not stored (media::make_thumbnail_jpeg).
  std::function<result<std::vector<std::uint8_t>>(const std::string& path, std::int64_t pts_ms)> thumbnail_make;
  // Settings → Local search: attach the AI pack without opening the towers
  // (issue #292, 2026-11-14). False (the default): load models as today.
  bool ai_hold_models = false;
  // The labels of GPS points. Empty: the add-on that answers `place:`
  // (slot_registry::provider_labels, Places). Tests inject a fake.
  std::function<result<std::vector<std::string>>(std::span<const std::pair<double, double>> points)> place_labels;
  // One add-on asking another. Empty: slot_registry::addon_request. Tests inject a fake.
  std::function<result<std::string>(const std::string& target, const std::string& method, const std::string& json)>
      addon_request;
  std::function<result<std::string>(const std::string& source, const rgb_image& pixels, const std::string& suffix)>
      write_still;
  // Enhance's merge tools (docs/design/29 "Merge"): a still as shot
  // (media::as_shot_still; empty leaves still_open_as_shot NULL), a RAW's
  // scene-linear develop (media::scene_linear_still; empty: the flag is
  // refused), a file's tags by key (media::tag_values; empty leaves
  // tag_values NULL) and one new photo from several (media::write_merged;
  // empty leaves still_write_merged NULL).
  std::function<result<rgb_image>(const std::string& path)> still_as_shot;
  std::function<result<rgb16_image>(const std::string& path)> still_scene_linear;
  std::function<result<std::string>(const std::string& path, std::span<const std::string> keys)> tag_values;
  std::function<result<std::string>(const merged_still& merged)> write_merged;
  // #606: a clip's GPS route from its telemetry (meta::read_route in both
  // hosts), thinned to at most the given points. Empty leaves the table's
  // route_of NULL. An empty vector: a still, or a clip without a fix.
  std::function<result<std::vector<mv_addon_route_point>>(const std::string& path, std::uint32_t max_points)> route;
  std::string data_dir;         // created by the table
  std::string default_library;  // Pictures\MediaViewer
  // Honour mv_addon_copy_request's fault injection (tests, the verify rig).
  bool test_hooks = false;
};

class host_table {
 public:
  explicit host_table(host_services services);
  ~host_table();
  host_table(const host_table&) = delete;
  host_table& operator=(const host_table&) = delete;

  [[nodiscard]] const mv_host_api* api() const noexcept { return &api_; }
  [[nodiscard]] const host_services& services() const noexcept { return svc_; }
  // The table version the add-on was offered (manifest.h negotiated_host_api).
  void set_negotiated(std::uint32_t version) noexcept;
  // The add-on this table serves (its v3 posts are filed under it).
  void set_addon_id(std::string id) { addon_id_ = std::move(id); }
  [[nodiscard]] const std::string& addon_id() const noexcept { return addon_id_; }
  [[nodiscard]] slot_registry& slots() const noexcept {
    return svc_.slots ? *svc_.slots : default_slots();
  }

  // Used by the C thunks.
  struct watch_state {
    std::mutex control;  // start / stop
    std::mutex m;        // cb and user
    io::volume_watcher watcher;
    void(MV_CALL* cb)(void*, std::uint32_t, const char*) = nullptr;
    void* user = nullptr;
    bool running = false;
  };
  watch_state watch;
  // Unregisters the add-on's volume callback and stops the watcher; returns
  // only when no callback is running. Idempotent.
  void stop_watch() noexcept;
  // watch_tree's folder trees (docs/plans/index-watcher.md).
  struct tree_state {
    std::mutex control;  // start / stop
    std::mutex m;        // cb and user
    io::tree_watcher watcher;
    void(MV_CALL* cb)(void*, std::uint32_t, const char*, std::uint32_t) = nullptr;
    void* user = nullptr;
  };
  tree_state trees;
  void stop_trees() noexcept;

 private:
  host_services svc_;
  mv_host_api api_{};
  std::string addon_id_;
};

class shared_library {
 public:
  shared_library() = default;
  ~shared_library();
  shared_library(shared_library&& other) noexcept;
  shared_library& operator=(shared_library&& other) noexcept;
  shared_library(const shared_library&) = delete;
  shared_library& operator=(const shared_library&) = delete;

  // A library that verified but will not load (a DLL it imports is missing,
  // another processor, the OS refused its signature) is status::io, not
  // corrupt: its files are exactly as signed. last_error() then says why in
  // words a person can act on, without a path (rule 6), on this thread until
  // the next open().
  [[nodiscard]] static result<shared_library> open(const std::string& utf8_path);
  [[nodiscard]] static const std::string& last_error() noexcept;
  [[nodiscard]] void* symbol(const char* name) const noexcept;
  void close() noexcept;

 private:
  void* handle_ = nullptr;
};

// A loaded, running add-on. Destruction calls its shutdown, then unloads.
class loaded_addon {
 public:
  ~loaded_addon();
  [[nodiscard]] const mv_addon_api& api() const noexcept { return api_; }
  [[nodiscard]] const void* query(const char* interface_id) const noexcept;
  [[nodiscard]] const installed& info() const noexcept { return info_; }
  // True when its screens and slots are in the registry (load attached them:
  // the manifest contributes some and the add-on answers mv.slots.1).
  [[nodiscard]] bool slots_attached() const noexcept { return slots_ != nullptr; }

  // Re-verifies `addon` (signature and every file), then loads its native
  // library and calls mv_addon_get with a fresh host table. A file changed
  // since install is refused: status::corrupt. An add-on built for another
  // host API: status::unsupported_format ("needs an update").
  // `entry`: the export to call. A second host of an add-on's code (the
  // search agent, docs/design/23) names its own door (MV_AI_READER_ENTRY_SYMBOL); an
  // add-on without that symbol is status::unsupported_format ("needs an
  // update"), never loaded through mv_addon_get instead.
  [[nodiscard]] static result<std::unique_ptr<loaded_addon>> load(const store& s,
                                                                   const std::string& id,
                                                                   host_services services,
                                                                   const char* entry = MV_ADDON_ENTRY_SYMBOL);

 private:
  loaded_addon() = default;
  installed info_;
  slot_registry* slots_ = nullptr;  // detached first in the destructor
  std::unique_ptr<host_table> table_;
  shared_library lib_;
  mv_addon_api api_{};
};

// Remove without keep (#507): loads `id`'s verified library on its own (not
// through mv_addon_get) and calls its MV_ADDON_FORGET_SYMBOL, so it deletes
// what it keeps outside its data folder. Call after it is unloaded and before
// store::remove. Nothing to do (not installed, does not verify, no export) is
// a no-op; a failing forget never blocks the removal.
void forget_outside_data(const store& s, const std::string& id) noexcept;
// Every Remove, kept data or not: the same way, its MV_ADDON_REMOVED_SYMBOL
// (what it set up outside the app: a login entry, a program it installed).
// Call after it is unloaded and before forget_outside_data and store::remove.
void tell_removed(const store& s, const std::string& id, bool keep_data) noexcept;

// ---- Quit (not Remove) --------------------------------------------------------
//
// Quit must not wait on a pack: its shutdown joins threads that cannot be
// cancelled mid-step (a model load, a Core ML compile, an inference batch; up
// to a minute). Remove still unloads through ~loaded_addon (the library stays
// mapped until its threads have stopped). At quit nothing is unmapped early:
// each add-on gets a bounded chance to stop, and one that has not is left to
// the process exit, which the host then makes without static destructors
// (_exit / TerminateProcess), since its threads may still be in the add-on or
// in the host services it calls. What an add-on keeps on disk is a transaction
// (SQLite WAL) or a temporary renamed into place, so an exit mid-step loses at
// most that step.

// Starts `addon`'s shutdown on a thread of its own and returns at once.
void stop_for_exit(std::unique_ptr<loaded_addon> addon) noexcept;

// Never stops `addon` and never unloads it: for a pack whose chrome may still
// be inside its table. The process exit reclaims it.
void abandon_for_exit(std::unique_ptr<loaded_addon> addon) noexcept;

// Waits until every stop_for_exit has finished, or `deadline`. True when no
// add-on can still run code (none stopping, none abandoned).
[[nodiscard]] bool wait_stopped_for_exit(std::chrono::steady_clock::time_point deadline) noexcept;

// True while an add-on stopped or abandoned for exit may still run code: the
// host must then exit without static destructors.
[[nodiscard]] bool running_at_exit() noexcept;

}  // namespace mv::addon
