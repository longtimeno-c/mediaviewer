// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Photos library as items the viewer can list (docs/design/26-photos-library.md,
// the Mac half of issue #72's follow-up). A library asset has no path: it is
// a VIRTUAL item keyed "photos:<localIdentifier>" (the key the Local search
// pack already uses), listed through folder_model::open_list as a virtual
// entry and resolved to a real file only when it is about to be shown.
//
// What this gives the host, all PhotoKit, all on worker threads (rule 1):
//   enumerate   every asset of the user's own library (iCloud Photos
//               included), oldest first, as the Photos app lists them;
//   describe    the same for a given set of keys (a search result list);
//   thumb_jpeg  a tile from PhotoKit's own cached rendition, never the network;
//   resolve     where Photos keeps the current rendition (read in place,
//               never written: shell/write_guard.h), or, when only iCloud
//               has it, a "(preview).jpg" of the best picture this Mac holds;
//               with want_original the original is fetched from iCloud into
//               the cache folder. That fetch is the ONE network request, and
//               it is made only for the item the user is viewing (owner,
//               2026-09-28: "when viewing but cleared after") or copying out.
//   clear_*     the cache folder: downloads go when the list closes and at
//               quit; everything goes when the app starts.
//
// The library counts as "added" once the user added it in Settings (Local
// search -> Add Photos Library sets the flag; Remove clears it): the folder
// row, the menu item and the backup tool show only then (added()). Nothing
// here ever raises the permission prompt: with access not granted every call
// answers permission_denied without touching the library.
//
// Identifiers are paths: never logged, never in a crash report (rule 6).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"

namespace mv::shell::photos {

inline constexpr std::string_view kKeyPrefix = "photos:";
inline constexpr const char* kAddedDefault = "mv.photosLibrary.added";
inline constexpr const char* kListTitle = "Photos Library";

[[nodiscard]] inline bool is_key(std::string_view path) noexcept {
  return path.size() > kKeyPrefix.size() && path.substr(0, kKeyPrefix.size()) == kKeyPrefix;
}

// Settings' "added" flag (NSUserDefaults, shared with the pack's chrome).
[[nodiscard]] bool added() noexcept;
void set_added(bool on) noexcept;
// PhotoKit access is authorized or limited. Never prompts. [any-thread]
[[nodiscard]] bool readable() noexcept;
// added() && readable(): the folder, the menu item and the backup show.
[[nodiscard]] bool available() noexcept;

struct item {
  std::string key;        // "photos:" + localIdentifier
  std::string name;       // the original file name (IMG_0412.HEIC); kind by extension
  std::int64_t mtime = 0; // modificationDate (an edit in Photos re-stamps it)
  std::uint64_t size = 0; // pixelWidth * pixelHeight (the pack's stamp; no byte size without a read)
  std::int64_t created = 0;
  bool video = false;
  // #291: PHAsset.location, read locally (the Places add-on names the place).
  bool has_location = false;
  double lat = 0, lon = 0;
};

// [worker] The user's own library: iCloud Photos and imports, not shared
// albums, not the Hidden album, one per burst and per Live Photo. Oldest
// first (the Photos app's Library order). permission_denied without access.
[[nodiscard]] result<std::vector<item>> enumerate();

// [worker] The items for `keys`, in the keys' order; nullopt for an asset
// that is gone. One PhotoKit fetch for the lot.
[[nodiscard]] result<std::vector<std::optional<item>>> describe(std::span<const std::string> keys);

// [worker] A JPEG tile (<= max_edge on the long side, image/thumb.h's
// encoder) from PhotoKit's own cached rendition. Network off: an asset only
// iCloud has still has a small picture here, which is returned; not_found
// when the asset is gone, status::io when nothing at all is on this Mac.
[[nodiscard]] result<std::vector<std::uint8_t>> thumb_jpeg(std::string_view key, std::uint32_t max_edge);

struct resolved {
  std::string path;      // what the viewer opens
  bool preview = false;  // a cache JPEG standing in for an iCloud-only original
  bool downloaded = false;  // the original, fetched from iCloud into the cache
  // The file's stamp (one stat, on the worker): the lab's still cache is keyed
  // by it, so a revisit is served from VRAM like any file's.
  std::int64_t mtime_unix = 0;
  std::uint64_t size = 0;
};

// S0 (docs/plans/edit-refresh.md §5): how far an iCloud fetch has come, 0..1,
// called on a PhotoKit queue (never the main thread; the host marshals).
// Returning false stops the fetch, as `cancel` does.
using fetch_progress = std::function<bool(double fraction)>;

// [worker] The file for `key`. The current rendition where Photos keeps it
// (in place) when this Mac has it. Otherwise, with want_original the
// original is fetched from iCloud (the one network request; `cancel` stops
// it, leaving nothing; `progress` hears how far it is); without it the best
// local picture is written once as "<name> (preview).jpg" and returned as a
// preview. not_found: gone. Two fetches of the same original never write at
// once: the second waits for the first's file.
[[nodiscard]] result<resolved> resolve(std::string_view key, bool want_original,
                                       const std::atomic<bool>* cancel = nullptr,
                                       const fetch_progress& progress = {});

// The notice while an original comes from iCloud: "Downloading from iCloud… 40 %"
// (no number before the first progress report).
[[nodiscard]] std::string fetch_notice(double fraction);
inline constexpr std::string_view kFetchNoticePrefix = "Downloading from iCloud";

// Owner 2026-11-04: an edit of a library item (Save copy, Enhance, faces) goes
// back into the library as a new photo; nothing existing changes. `file` is
// removed once Photos has its copy (or has refused it). Returns the new
// photo's key ("photos:" + the created asset's localIdentifier), so the host
// can list and show it. [worker] (waits on PhotoKit).
[[nodiscard]] result<std::string> add_photo(std::string_view file);
// The notices for a saved edit of a library item (S0): where it went, and
// why it could not go.
inline constexpr std::string_view kAddedNotice = "Added to your Photos library as a new photo";
inline constexpr std::string_view kAddedBesideNotice = "Added to your Photos library, next to this photo";
inline constexpr std::string_view kAddRefusedNotice =
    "MediaViewer may not add photos to your Photos library (System Settings, Privacy & Security, Photos)";
// May this app add a photo: read-write access (full or limited) or add-only.
// Never prompts. [any-thread]
[[nodiscard]] bool can_add() noexcept;
// [main] Neither access granted and never asked: asks for add-only access
// (the system prompt, NSPhotoLibraryAddUsageDescription). `done(granted)`
// runs on the main queue; at once when already decided.
void request_add_access(std::function<void(bool granted)> done);

// ---- For the backup (shell/photos_backup.h; docs/design/26 "Backup"), all [worker].
// `kind`: 0 the original photo or video as shot, 1 a Live Photo's paired
// video, 2 a RAW+JPEG pair's RAW (backup::file_kind).
struct library_file {
  std::string key;
  int kind = 0;
  std::string name;  // the original file name
  std::int64_t created = 0;
  // The resource's size as Photos records it, without a download (iCloud-only
  // files too); 0 when Photos does not say. Check library's size-first hint.
  std::uint64_t size = 0;
  // Where Photos says the asset was taken (its own, or one the user set);
  // the backup writes it into a copy that has none (owner, 2026-12-01).
  bool has_location = false;
  double lat = 0, lon = 0;
  bool has_altitude = false;
  double altitude = 0;
};
// Every original file of every asset the user owns, newest first; the Hidden
// album left out, as the phone's backup does (owner, 2026-12-01).
[[nodiscard]] result<std::vector<library_file>> enumerate_files(const std::atomic<bool>* cancel);
// The original's file on this Mac, in place, when it is here; "" when not.
[[nodiscard]] result<std::string> local_original(std::string_view key, int kind);
// The backup's view of Photos' deletion history (as the phone's LinkBackup.noteDeletions): the
// keys of assets Photos says were deleted since they were last handed over, kept until the
// backup says it finished with them. Never "missing from a listing": a hidden photo, or one
// outside a limited selection, is not deleted. Limited access starts the history again.
[[nodiscard]] std::vector<std::string> pending_deletions();
void deletions_handled(const std::vector<std::string>& keys);
// #832 S4, the clear-out journal: keys Clear out deletes on purpose, noted
// before PhotoKit is asked (so a backup that reads the history in between
// already knows), and kept 60 days or until the backup finished with them.
// The backup moves their copies to its trash however many there are; the
// 100-at-once guard still holds for everything else.
// `withdraw` takes keys out (a delete the person declined). False: not saved.
[[nodiscard]] bool note_deliberate(const std::vector<std::string>& keys, bool withdraw = false);
[[nodiscard]] std::vector<std::string> deliberate_deletions();
// Writes the original's bytes to `dest_utf8`, from this Mac or from iCloud
// (network allowed: the user asked for a copy). A cancel leaves nothing.
[[nodiscard]] expected fetch_file(std::string_view key, int kind, std::string_view dest_utf8,
                                  const std::atomic<bool>* cancel);

// [main] Show In Photos (Cmd+E on a library item): opens Photos with the
// asset selected, through Photos' scripting `spotlight` command (an Apple
// Event; the user answers the system's Automation prompt once). Returns at
// once: the launch and the event run off the main thread (rule 1). Without
// Automation consent, or if Photos does not answer, Photos is still opened
// and brought forward, just without the selection. False for a non-key.
bool show_in_photos(std::string_view key) noexcept;

// ~/Library/Caches/MediaViewer/Photos Library: previews and on-view downloads.
// Every file under it is write-protected (the host registers the prefix).
[[nodiscard]] std::string cache_dir();
// [worker] The on-view downloads only ("cleared after").
void clear_downloads() noexcept;
// [worker] Previews and downloads: at launch.
void clear_cache() noexcept;

}  // namespace mv::shell::photos
