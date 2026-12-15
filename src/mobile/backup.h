// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Phone backup, release 1.1 (docs/plans/mobile.md §10b, M11): the iPhone's
// photos and videos copied to a backup folder on the NAS, while the app is open.
//
// The phone keeps a ledger, one row per file it has seen confirmed: which asset
// (its PHCloudIdentifier where iCloud Photos gives one, else its local id),
// which resource, name, size, BLAKE3, and where it went. A photo counts as
// backed up only when every resource has a row AND the file is still in the
// folder, checked with one listing per folder at the start of each run, so a
// file deleted from the NAS is copied again. A row is added only after the
// service's confirmation (it hashed what reached its disk), so a run killed at
// any point never counts an unfinished copy. A copy of the ledger goes to the
// folder's meta folder every 50 files and at the end, for a reinstall or a new
// phone, which finds it by library id; restoring it only saves re-copying.
//
// The person's Photos come in through `source` (PhotoKit, in the host): one
// resource at a time is exported to a scratch file, hashed, sent and removed, so
// the phone never holds more than the largest single file. Files go out through
// `target`: the NAS service over the link, or in the sample library the
// clearly labelled "Sample server on this iPhone" folder (local_target), which
// writes through the service's own commit step (serve_backup.h) and never
// sends anything anywhere.
//
// Worker threads only: everything here blocks. Nothing is logged (rule 6).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "wire/serve_client.h"
#include "core/result.h"
#include "mobile/link.h"

namespace mv::mobile::backup {

// How files are filed under the folder (§10b), from the photo's own capture date.
// The values are the desktop Photos backup's (shell/photos_backup.h, backup::layout).
enum class layout : std::uint8_t {
  year_day = 0,        // 2026/2026-09-21/IMG_0412.HEIC (the desktop's default)
  year = 1,            // 2026/IMG_0412.HEIC
  year_month_day = 2,  // 2026/09/21/IMG_0412.HEIC
  day = 3,             // 2026-09-21/IMG_0412.HEIC
  flat = 4,            // IMG_0412.HEIC
  year_month = 5,      // 2026/09/IMG_0412.HEIC (the default)
};
[[nodiscard]] bool valid_layout(int value) noexcept;
// "2026/09" for year_month; "" for flat.
[[nodiscard]] std::string subdir(int year, int month, int day, layout l);

// ---- where files go -------------------------------------------------------------------------

struct folder {
  std::string id;
  std::string label;
  bool writable = false;
};

class target {
 public:
  virtual ~target() = default;
  // Backup folders only. status::unsupported_format: a service from before 1.1.
  [[nodiscard]] virtual result<std::vector<folder>> folders() = 0;
  [[nodiscard]] virtual result<driftwire::serve::stat_info> space(const std::string& root) = 0;
  [[nodiscard]] virtual result<std::vector<driftwire::serve::list_entry>> list(const std::string& root,
                                                                               const std::string& rel) = 0;
  [[nodiscard]] virtual result<driftwire::serve::client::write_done> write(
      const std::string& root, const std::string& rel, std::uint64_t size, const std::string& hash_hex,
      std::uint64_t at, const driftwire::serve::client::read_fn& read, const std::function<void(std::uint64_t)>& progress,
      const cancel_flag* cancel, driftwire::serve::client::write_refused* why, bool meta,
      std::int64_t taken = driftwire::serve::kNoTime, const std::string& asset = {}) = 0;
  // Before exporting photos: which the folder has from another device already, or another device
  // is sending now (serve::kClaimsOp; issue #818). status::unsupported_format: a target without
  // it: this phone backs up alone, as before.
  [[nodiscard]] virtual result<driftwire::serve::claims_reply> claims(
      const std::string& root, const std::vector<driftwire::serve::asset_ref>& asks,
      const std::vector<driftwire::serve::asset_ref>& drops) {
    (void)root;
    (void)asks;
    (void)drops;
    return err(status::unsupported_format);
  }
  // The meta folder: each device's folder id, and a ledger copy's text.
  [[nodiscard]] virtual result<std::vector<std::string>> ledger_ids(const std::string& root) = 0;
  [[nodiscard]] virtual result<std::string> read_ledger(const std::string& root, const std::string& id) = 0;
  // This phone's folder id (serve::device_folder_id).
  [[nodiscard]] virtual std::string device_id() const = 0;
  // Whether this phone is limited to some folders (a scoped grant), as of the last folders()
  // answer: the service names only those, so with none of them a backup folder, folders() is
  // empty though the server may have one.
  [[nodiscard]] virtual bool limited_to_some_folders() const { return false; }
  // Whether several writes may be on their way at once (options::uploads_at_once); one at a
  // time when not (a service from before serve::kWritesAtOnceOp).
  [[nodiscard]] virtual bool writes_at_once() { return false; }
  // A backed-up file into the folder's hidden trash (a photo deleted from Photos): true when
  // moved, false when it was not there. status::unsupported_format: a service that cannot.
  [[nodiscard]] virtual result<bool> trash(const std::string& root, const std::string& rel) {
    (void)root;
    (void)rel;
    return err(status::unsupported_format);
  }
  // Makes the folder `rel` (and any missing above it); there already is fine.
  // status::unsupported_format: a service without mkdir; status::invalid_arg: a file has that
  // name, or the service will not take it; status::permission_denied: not this phone's to change.
  [[nodiscard]] virtual expected make_folder(const std::string& root, const std::string& rel) {
    (void)root;
    (void)rel;
    return err(status::unsupported_format);
  }
};

// ---- where in the folder --------------------------------------------------------------------

// Where a phone backs up: a backup folder's id, or the id and a subfolder inside it,
// "<id>/Tristan", so the people sharing one backup folder each have their own (a family NAS).
// The subfolder is a safe relative path (no "..", no hidden or absolute part): a destination
// never leaves its backup folder. Its storage limit, trash and ledger copies stay the backup
// folder's; the phone's ledger keeps rows per destination.
struct destination {
  std::string root;  // the backup folder's id
  std::string sub;   // "" for the folder itself
};
[[nodiscard]] std::optional<destination> parse_destination(std::string_view dest);
// The folders directly inside a destination, by name, sorted; hidden ones never.
[[nodiscard]] result<std::vector<std::string>> subfolders(target& t, std::string_view dest);
// Makes the folder `name` inside `dest` (there already is fine) and gives its destination. A
// service without mkdir still gets the destination: the first backup makes the folder.
// status::invalid_arg: a name that is not one plain folder name.
[[nodiscard]] result<std::string> make_subfolder(target& t, std::string_view dest, std::string_view name);

[[nodiscard]] std::unique_ptr<target> link_target(link_session& link);

// The sample library's "NAS": a folder on this phone, never sent anywhere.
inline constexpr const char* kSampleFolderId = "5a3b1e0f5a3b1e0f";
inline constexpr const char* kSampleFolderLabel = "Sample server on this iPhone";
inline constexpr std::uint64_t kSampleLimit = 250ull * 1024 * 1024;
[[nodiscard]] std::unique_ptr<target> local_target(const std::string& folder_path, const std::string& device_id,
                                                   std::uint64_t limit = kSampleLimit,
                                                   std::function<std::uint64_t(const std::string&)> free_bytes = {});

// ---- what to copy ---------------------------------------------------------------------------

// One file of a photo: the photo itself, a Live Photo's video, a RAW, a video.
struct resource {
  std::string kind;  // "photo", "video", "live_video", "raw", "other"
  std::string name;  // the original file name, as shot
};

struct item {
  std::string key;       // PHCloudIdentifier, or "local:" + the local identifier
  std::string local_id;  // for the source
  int year = 0, month = 0, day = 0;  // the capture date where it was taken
  // The moment it was taken, in seconds since 1970 (serve::kNoTime: not known): the time its
  // files carry in the backup folder.
  std::int64_t taken = driftwire::serve::kNoTime;
  std::vector<resource> resources;
};

class source {
 public:
  virtual ~source() = default;
  // Writes resource `index` of `it`, the original as shot (downloaded first if
  // only iCloud has it), to `path`. status::not_found: it is gone from Photos.
  // `ymd` comes in as the item's date; the source may set the date it reads from
  // the file itself (the capture date where it was taken, §10b), which then files
  // this resource and the rest of the item.
  [[nodiscard]] virtual expected export_resource(const item& it, std::size_t index, const std::string& path,
                                                 const cancel_flag* cancel, int ymd[3]) = 0;
};

// ---- the ledger -----------------------------------------------------------------------------

// The most backed-up photos one run moves to the trash for having been deleted from Photos.
inline constexpr std::size_t kMaxDeletedAtOnce = 100;

struct row {
  std::string key, kind, name;
  std::uint64_t size = 0;
  std::string hash;
  std::string root;  // the folder's id
  std::string rel;   // where it is in the folder, as the service named it
  std::int64_t at = 0;
};

class ledger {
 public:
  // Application Support (excluded from iCloud backup by the host, §8.3).
  [[nodiscard]] static result<std::unique_ptr<ledger>> open(const std::string& path);
  ~ledger();
  ledger(const ledger&) = delete;
  ledger& operator=(const ledger&) = delete;

  // Rows are per backup folder: the same photo backed up to two folders has a row in each.
  [[nodiscard]] expected add(const row& r);
  // Many at once, in one transaction (a restore).
  [[nodiscard]] expected add_all(const std::vector<row>& rows);
  [[nodiscard]] expected remove(const std::string& root, const std::string& key, const std::string& kind,
                                const std::string& name);
  [[nodiscard]] std::vector<row> all(const std::string& root) const;
  [[nodiscard]] std::optional<row> find(const std::string& root, const std::string& key, const std::string& kind,
                                        const std::string& name) const;
  // A file sent under another key (a local id that changed): the same name, size and hash.
  [[nodiscard]] std::optional<row> find_same(const std::string& root, const std::string& name, std::uint64_t size,
                                             const std::string& hash) const;
  [[nodiscard]] std::size_t size(const std::string& root) const;
  // The copy on the NAS, of one folder's rows: {"v":1,"library_id","rows":[...]}.
  [[nodiscard]] std::string to_json(std::string_view library_id, const std::string& root) const;
  // Rows of a copy for this library; nullopt when it is not one. A row that could not be one
  // of ours (a path that escapes, a name that does not match where it went, a bad hash) is left out.
  [[nodiscard]] static std::optional<std::vector<row>> parse_json(std::string_view text, std::string_view library_id);
  [[nodiscard]] expected clear();

 private:
  ledger() = default;
  struct impl;
  std::unique_ptr<impl> impl_;
};

// ---- the run --------------------------------------------------------------------------------

enum class state : std::uint8_t {
  idle = 0,
  checking = 1,      // listing the folder and the ledger
  running = 2,
  done = 3,          // everything is backed up
  paused_wifi = 4,   // off Wi-Fi (the host says so; never over mobile data unless asked)
  not_allowed = 5,   // the folder is not one this phone may write to (§11.1)
  limit = 6,         // the folder's storage limit is reached
  full = 7,          // the NAS is full
  unreachable = 8,
  too_old = 9,       // the service is from before 1.1
  no_folder = 10,    // no backup folder chosen, or none offered
  no_access = 11,    // Photos access refused
  done_failures = 12,  // every file it could copy is backed up; some could not be (failures says which)
};

struct failure {
  std::string key;
  std::string name;
  std::string why;  // "gone", "export", "hash", "error"
};

struct status_report {
  state now = state::idle;
  std::uint64_t total = 0;    // photos and videos to consider
  std::uint64_t backed_up = 0;
  std::uint64_t files_done = 0;   // files in the ledger and in the folder
  std::uint64_t copied = 0;       // files copied this run
  std::uint64_t bytes = 0;        // sent this run
  std::uint64_t trashed = 0;      // files moved into the folder's trash this run (photos deleted from Photos)
  std::string current;            // the file being copied (this phone's own screen only)
  double current_fraction = 0;
  std::vector<failure> failures;  // this run's
  // The end-of-run pass that tries each failed photo once more (as the desktop's): how many it
  // holds (0 until it begins) and how many it has started.
  std::uint64_t retrying = 0;
  std::uint64_t retried = 0;
  // Working with another device backing up to the same folder (issue #818): photos it had
  // delivered already (this phone recorded them, copied nothing), and photos it was sending while
  // this run ended (left to it). `others`: those devices' names, as the service gave them.
  std::uint64_t by_other = 0;
  std::uint64_t elsewhere = 0;
  std::vector<std::string> others;
  // Copies in the folder whose file time could not be set to when the photo was taken (issue
  // #817): the service tries again at every run.
  std::uint64_t unstamped = 0;
};

struct options {
  std::string library_id;
  std::string root;              // the destination: a backup folder's id, or "<id>/<subfolder>"
  layout folders = layout::year_month;
  std::string scratch_dir;       // each file on its way is exported here
  int ledger_copy_every = 50;
  // Files sent at once, and the scratch bytes of those still sending past which the next waits
  // (a phone's free space goes on one file and this much more, at most).
  int uploads_at_once = 4;
  std::int64_t parallel_bytes = 32 << 20;
};

class engine {
 public:
  engine(options o, target& t, source& s, ledger& l);
  // Newest first (§10b: recent photos are safe soonest).
  void set_items(std::vector<item> items);
  // Keys of photos Photos says were deleted (never merely missing from the items: hidden photos
  // and a burst's other frames are left out of those). A run moves their files in this folder
  // into its trash, never one whose key is in the items again; deleted_done() then names the keys
  // handled. One it could not finish (the folder offline, an older service, the link) stays out.
  // More backed-up photos than kMaxDeletedAtOnce gone at once is taken for a library being
  // removed from the phone (iCloud Photos turned off, signed out), not for deleting: nothing is
  // moved and the keys are done with. A file another photo's row still names is never moved.
  void set_deleted(std::vector<std::string> keys);
  // #832 S4: keys the person deleted on purpose (Clear out's journal on the phone). They go
  // however many there are; kMaxDeletedAtOnce counts only the others.
  void set_deliberate(std::vector<std::string> keys);
  [[nodiscard]] std::vector<std::string> deleted_done() const;
  // One run, to the end or the first state that stops it. `report` is called
  // from this thread as things change.
  state run(const cancel_flag* cancel, const std::function<void(const status_report&)>& report);
  // Keys of the photos not backed up yet, as of the last run's check.
  [[nodiscard]] std::vector<std::string> remaining() const;

 private:
  struct present_set;
  [[nodiscard]] bool restore_if_empty();
  [[nodiscard]] result<present_set> check_folder();
  [[nodiscard]] bool item_done(const item& it) const;
  void trash_deleted(const cancel_flag* cancel);
  void copy_ledger();

  // "/"-joined under the destination's subfolder.
  [[nodiscard]] std::string in_dest(const std::string& rel) const;

  options o_;
  destination d_;  // o_.root parsed; root empty when it is not a destination (run: no_folder)
  target& t_;
  source& s_;
  ledger& l_;
  std::vector<item> items_;
  mutable std::mutex m_;
  std::vector<std::string> remaining_;  // under m_
  std::vector<std::string> deleted_;
  std::set<std::string> deliberate_;
  std::vector<std::string> deleted_done_;  // under m_
  status_report st_;
  bool restored_ = false;  // rows came from the NAS's copy this run: send ours back
};

}  // namespace mv::mobile::backup
