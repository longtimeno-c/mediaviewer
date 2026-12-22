// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Backing up a Photos library's originals to a folder (docs/design/26-photos-library.md
// "Backup"; owner, 2026-10-03: "backup all my icloud photos to a local
// directory"). Portable: the library is behind `source` (PhotoKit on the Mac,
// shell/photos_backup_mac.mm; a fake in the tests), the copies are
// io/verified_copy (hashed while read, read back, compared: the Import
// add-on's rule, docs/design/18), and the layout is the user's choice
// (`layout`, issue #414): Import's default <destination>/YYYY/YYYY-MM-DD/<original
// file name> unless they picked a year folder, YYYY/MM/DD, a day folder, or flat.
//
// What is backed up: every asset's ORIGINAL files -- the photo or video as
// shot, a Live Photo's paired video, a RAW+JPEG pair's RAW. Not Photos' edited
// renditions (an edit is non-destructive; the original is what a backup
// keeps) and not albums or metadata Photos holds outside the file.
//
// Resumable and idempotent: a manifest beside the files
// (<destination>/.mediaviewer-photos-backup/manifest.sqlite) records every
// file copied and verified, so a run after the first copies only what is new
// (a file someone deleted from the destination is held until they choose Copy
// again or Leave deleted: decide_deleted), and a cancelled run picks up where it stopped. Zero bytes are
// written for an asset already backed up.
//
// The originals of an iCloud-only asset are fetched from iCloud for this (the
// user asked for a copy of them: docs/design/12 2026-10-03), into a scratch folder,
// then copied verified to the destination and removed. The index and the
// viewer's rules are not changed by this.
//
// One worker thread of its own, started by start(); cancel() stops it
// between files or mid-copy (verified_copy leaves nothing behind). Nothing
// here runs on the UI thread (rule 1); no path or name is logged (rule 6).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/result.h"
#include "io/content_hash.h"

namespace mv::shell::backup {

enum class file_kind : std::uint8_t {
  original = 0,      // the photo or video as shot (a RAW+JPEG pair's JPEG)
  paired_video = 1,  // a Live Photo's video
  alternate = 2,     // a RAW+JPEG pair's RAW
};

struct asset_file {
  std::string id;           // the asset's identifier, opaque here
  file_kind kind = file_kind::original;
  std::string filename;     // the original file name
  std::int64_t created_unix = 0;  // the asset's creation date: the layout's day
  // The file's size as the library reports it without reading it (PhotoKit's
  // resource size, iCloud-only files included); 0 when it does not say. Only
  // a hint for Check library: a match is always decided on the bytes.
  std::uint64_t size = 0;
  // Where the library says it was taken; written into a copy that has no place
  // of its own (options::complete).
  bool has_location = false;
  double lat = 0, lon = 0;
  bool has_altitude = false;
  double altitude = 0;
  // iCloud's id for the asset (PHCloudIdentifier), the same on every device signed in to the
  // library: what the phone's backup keys a photo by. With the file's name, a server folder is
  // asked whether another device has this file (server_folder::claims); source::cloud_ids fills it. "" when there is none
  // (iCloud Photos off): backed up alone, as before.
  std::string cloud{};
};

// What options::complete did to a copy.
struct completed {
  // Its bytes changed (a JPEG's own tags rewritten in place): the manifest and
  // the library index take the new size and hash, or the next run would see
  // another file at its place and copy it again.
  bool bytes_changed = false;
};

class source {
 public:
  virtual ~source() = default;
  // [worker] Every file to back up. `cancel` stops a long enumeration.
  [[nodiscard]] virtual result<std::vector<asset_file>> enumerate(const std::atomic<bool>* cancel) = 0;
  // [worker] A file on this machine to copy from, in place; "" when the bytes
  // must be fetched. Never written. With options::fetch_ahead, local_file and
  // fetch are called from several threads at once (each for a different file).
  [[nodiscard]] virtual result<std::string> local_file(const asset_file& file) = 0;
  // [worker] Fetches the file's bytes to `tmp_utf8` (the whole file; a cancel
  // or a failure leaves nothing there).
  // [worker] The asset ids Photos deleted since the last run that finished with them (its own
  // deletion history, never "missing from the listing": a hidden photo, or one outside a limited
  // selection, is not deleted). Their copies go to the destination's trash, as the phone's
  // backup does (owner, 2026-12-01). None by default.
  [[nodiscard]] virtual std::vector<std::string> deleted() { return {}; }
  // [worker] #832 S4: the ids Clear out deleted on purpose (its journal). Their copies go to
  // the trash however many there are; kMaxDeletedAtOnce counts only the others. None by default.
  [[nodiscard]] virtual std::vector<std::string> deliberate() { return {}; }
  // [worker] The ids the run finished with (trashed, never backed up, or in Photos again).
  virtual void deleted_handled(const std::vector<std::string>& ids) { (void)ids; }
  [[nodiscard]] virtual expected fetch(const asset_file& file, const std::string& tmp_utf8,
                                       const std::atomic<bool>* cancel) = 0;
  // [worker] asset_file::cloud for these asset ids, in their order ("" where Photos has none):
  // asked only for files not backed up yet, before a server folder is asked who has them (issue
  // #818), since Photos takes a while over a whole library. Empty: none known (then this
  // computer backs up alone, as before).
  [[nodiscard]] virtual std::vector<std::string> cloud_ids(const std::vector<std::string>& ids) {
    (void)ids;
    return {};
  }
};

// The folders a new file is written into under the destination, from the
// asset's creation date in local time. Files already verified stay where the
// manifest says they are: a layout change moves nothing. Persisted by the Mac
// host as a number, so the values do not change.
enum class layout : std::uint8_t {
  year_day = 0,        // YYYY/YYYY-MM-DD (the default; Import's default)
  year = 1,            // YYYY
  year_month_day = 2,  // YYYY/MM/DD
  day = 3,             // YYYY-MM-DD
  flat = 4,            // the destination itself
  year_month = 5,      // YYYY/MM
};
inline constexpr std::uint8_t kLayoutCount = 6;

// ---- Check library (docs/plans/check-library.md) ---------------------------
// What the destination library already holds, by content (size, then
// BLAKE3-256; never the name). The index is the Import add-on's (import.db,
// docs/design/18 "Duplicate test"), reached through mv.import.1 on the Mac
// (photos_backup_library.h); a fake in the tests.

// Where to look: the destination and its subfolders, or every library
// folder Import's index knows (each where it is mounted now). Persisted by
// the Mac host as a number.
enum class library_scope : std::uint8_t { destination = 0, library = 1 };
inline constexpr std::uint8_t kLibraryScopeCount = 2;

struct library_expected {
  std::string rel;  // the manifest's place under the destination, '/'-separated
  std::uint64_t size = 0;
  std::string hash_hex;
};
struct library_check_input {
  std::string destination;
  library_scope scope = library_scope::destination;
  std::vector<std::uint64_t> sizes;        // of the source files (0s left out)
  std::vector<library_expected> expected;  // the manifest: what should be there
};
struct library_gone {
  std::string rel;
  std::string moved_to;  // absolute; empty: the bytes are nowhere in scope
};
struct library_group {
  std::uint64_t size = 0;
  std::vector<std::string> paths;
};
struct library_check_output {
  bool reachable = false;
  bool walk_complete = false;
  std::uint64_t library_files = 0;
  std::uint32_t hashed = 0;       // library files read by this check
  std::uint32_t remembered = 0;   // already in the index
  std::uint64_t hashed_bytes = 0;
  std::vector<std::uint64_t> matched_sizes;  // sorted: sizes the library has in scope
  std::vector<library_gone> gone;            // of `expected`, after a complete walk only
  std::vector<library_group> duplicates;     // inside the destination
};
struct library_progress {
  std::uint64_t walked = 0;      // library files listed so far
  std::uint64_t bytes_done = 0;  // hashed, of
  std::uint64_t bytes_total = 0;
};

class library {
 public:
  virtual ~library() = default;
  // [worker] Indexes the destination for these sizes and answers the lists.
  // Blocks until done; `cancel` stops it. An error: no index (Import not
  // there or busy); the caller goes on without it.
  [[nodiscard]] virtual result<library_check_output> check(
      const library_check_input& in, const std::atomic<bool>* cancel,
      const std::function<void(const library_progress&)>& on_progress) = 0;
  // [worker] Every library file in scope with these bytes, confirmed on disk.
  [[nodiscard]] virtual result<std::vector<std::string>> find(std::string_view destination,
                                                              library_scope scope, std::uint64_t size,
                                                              const io::content_hash& hash) = 0;
  // [worker] A file this backup just wrote and verified joins the index.
  virtual void record(std::string_view destination, const std::string& path, std::uint64_t size,
                      std::int64_t mtime, const io::content_hash& hash) = 0;
};

// What a server folder says of a file before it is fetched (issue #818: a phone backing up the
// same library into the same folder at the same time). Shaped as the service's kClaimsOp answer.
struct server_claim {
  enum class kind : std::uint8_t { mine = 0, done = 1, busy = 2 };
  kind k = kind::mine;
  std::string place;        // done: where it is, '/'-separated under the folder
  std::uint64_t size = 0;   // done: its size and hash as it was sent
  std::string hash;
  std::string by;           // done, busy: the device that sent it or has it now ("" unknown)
  bool other = false;       // done: another device sent it
};
struct server_claims {
  std::vector<server_claim> answers;  // one per ask, in order
  std::uint64_t unstamped = 0;        // copies in the folder not dated yet (tried again)
};
// One file of an asset, as every device knows it: asset_file::cloud and its original name.
struct asset_name {
  std::string cloud{};
  std::string name;
};
// What a send tells the service besides the bytes, and what it answers.
struct put_about {
  std::int64_t taken = 0;  // the asset's creation date (0: none): the copy's time
  std::string cloud;       // asset_file::cloud: the delivery is recorded under it
};
struct put_done {
  std::string name;      // the name it got
  bool stamped = true;   // false: the server could not set its time (it tries again)
};
// The most files one claims call asks about (the service's kMaxClaimsAtOnce).
inline constexpr std::size_t kClaimsAtOnce = 32;

// A destination that is not a folder on this machine: a shared folder of a self-hosted
// server this computer is paired with and may add files to (shell/photos_backup_server.h
// over remote::library; a fake in the tests). Places are '/'-separated, under that folder.
// Every call BLOCKS: the run's own thread only.
class server_folder {
 public:
  virtual ~server_folder() = default;
  // The server answers and lets this computer add files to the folder now.
  [[nodiscard]] virtual bool reachable() = 0;
  // Whether something is at `place`. An error: it could not tell (never "gone").
  [[nodiscard]] virtual result<bool> has(const std::string& place) = 0;
  // [any thread] The run was cancelled: a put in flight ends soon, and later ones at once.
  virtual void stop() noexcept {}
  // Sends the file into `sub` ("" for the folder itself; made as needed) as `name`, or
  // " (2)" when that is taken: nothing there is replaced. The service checks the bytes
  // against their hash before the file takes its name, and dates it by `about.taken`.
  [[nodiscard]] virtual result<put_done> put(const std::string& local_utf8, const std::string& sub,
                                             const std::string& name, const put_about& about,
                                             const std::atomic<bool>* cancel,
                                             const std::function<void(std::uint64_t delta)>& on_bytes) = 0;
  // Before fetching: per file (at most kClaimsAtOnce), whether another device has delivered it
  // into this folder (done: record it, fetch nothing), has it now (busy: come back to it at the
  // end), or not (mine: it is this computer's for a while). `drops`: files this computer asked for
  // and gave up. status::unsupported_format: a service or folder without it: back up alone.
  [[nodiscard]] virtual result<server_claims> claims(const std::vector<asset_name>& asks,
                                                     const std::vector<asset_name>& drops) {
    (void)asks;
    (void)drops;
    return err(status::unsupported_format);
  }
  // Moves the file at `place` into the folder's trash on the server (its owner can restore it).
  // Gone already is done.
  [[nodiscard]] virtual expected trash(const std::string& place) { (void)place; return err(status::unsupported_format); }
};

// The most backed-up photos one run moves to the trash for having been deleted from Photos;
// more at once is not someone deleting photos (iCloud Photos turned off, a library reset), and
// those copies stay. The phone's number (src/mobile/backup.h kMaxDeletedAtOnce).
inline constexpr std::size_t kMaxDeletedAtOnce = 100;
// Where a copy whose photo was deleted goes, under the destination: the trash the server keeps
// (`.mediaviewer-trash/YYYY-MM-DD/<place>`), so both backups put them in the same place.
inline constexpr const char* kTrashFolder = ".mediaviewer-trash";

struct options {
  // The folder the user chose. With `server`: a folder on this machine that only keeps
  // this backup's manifest and report (one per server folder), since the files go to the server.
  std::string destination;
  std::string scratch;      // where fetched originals wait for their verified copy
  layout folders = layout::year_day;
  // With an index: an asset whose bytes are already in the library (at
  // `scope`) is not copied; the manifest records it as found. Without one
  // nothing is looked up in the library. Either way a file deleted from the
  // folder after it was backed up is held (owner, 2026-11-14).
  std::shared_ptr<library> index{};
  library_scope scope = library_scope::destination;
  // Check library: compare and report; nothing is copied or fetched.
  bool check_only = false;
  // Set: the originals are sent here instead of copied into `destination`. No library
  // index then (`index` is ignored): Import's index knows folders on this machine.
  std::shared_ptr<server_folder> server{};
  // [worker] Gives a copy in the folder what the library knows and the file
  // lacks: its place, and its date taken (owner, 2026-12-01: "double check
  // location"). Never replaces a value the file has. Only a plain JPEG, changed
  // in place; never a sidecar file of our own. Run on each new
  // copy, and once on each copy already there (with its time, below). Unset:
  // nothing (the engine stays portable; the Mac host sets it, meta/write.h).
  std::function<result<completed>(const std::string& path_utf8, const asset_file& file)> complete{};
  // Fetched ahead (docs/design/26 "Backup"; owner, 2026-12-07: about 2 MB/s to the server with
  // one file at a time): while one file is sent or copied, up to this many of the next new files
  // (no manifest row) are looked up and, when only in iCloud, fetched into `scratch` at once, so
  // the download and the send overlap and iCloud's per-file wait is paid in parallel. 0: one file
  // at a time, as before. Files fetched ahead take up to `fetch_ahead_bytes` of `scratch` (by the
  // library's size hint), beside the file being sent and the next one the run needs, which is
  // always fetched, however large. Files fetched again after a failure are not fetched ahead.
  std::size_t fetch_ahead = 3;
  std::uint64_t fetch_ahead_bytes = 2ull << 30;
  // Sets a copy's time (io::set_file_times; the tests make it fail). Empty: io::set_file_times.
  std::function<bool(const std::string& path_utf8, std::int64_t unix_seconds)> stamp{};
};

enum class run_state : std::uint8_t {
  idle = 0, listing = 1, copying = 2, done = 3, cancelled = 4, failed = 5,
  checking = 6,  // the library side of a check (walking, hashing)
};

struct progress {
  run_state state = run_state::idle;
  std::uint64_t total = 0;    // files to consider (after listing)
  std::uint64_t done = 0;     // copied and verified this run
  std::uint64_t skipped = 0;  // already in the backup
  std::uint64_t failed = 0;
  std::uint64_t fetched = 0;  // of `done`, fetched from the cloud first
  std::uint64_t found = 0;    // already in the library (by content), not copied
  // Deleted on purpose (docs/plans/check-library.md §2.3, owner 2026-11-14):
  // backed up, then removed from the folder, not copied again until someone
  // chooses Copy again in Check library.
  std::uint64_t held = 0;
  std::uint64_t left_deleted = 0;  // someone chose Leave deleted for these bytes
  // Copies moved to the trash this run because their photo was deleted from Photos.
  std::uint64_t trashed = 0;
  // A server folder a phone backs up into too (issue #818): files another device had already
  // delivered (recorded, not fetched or sent), and files another device was delivering at the end
  // of the run (they count on the next one). `others`: those devices' names, ", "-joined.
  std::uint64_t by_other = 0;
  std::uint64_t elsewhere = 0;
  std::string others;
  // Copies whose time could not be set to when their photo was taken (issue #817): in a folder,
  // set again on the next run; on a server, by the server. Never silent.
  std::uint64_t unstamped = 0;
  // The end-of-run pass that tries each failed file once more: how many it
  // holds (0 until it begins) and how many of them it has started.
  std::uint64_t retrying = 0;
  std::uint64_t retried = 0;
  std::uint64_t bytes = 0;    // copied this run (checking: library bytes hashed)
  std::uint64_t bytes_total = 0;  // checking: library bytes to hash
  std::int64_t started_unix = 0;
  std::int64_t finished_unix = 0;
  std::string current;        // the file being copied (the user's own UI)
  std::string error;          // why state is `failed` (no path)
};

// Check library's answer for a Photos source (check_only runs).
struct check_report {
  bool index = false;        // Import's index was there and answered
  bool reachable = false;    // the destination answered
  std::uint64_t originals = 0;
  std::uint64_t in_backup = 0;       // in the manifest and where it says
  struct found_file {
    std::string name;
    std::vector<std::string> where;
  };
  std::vector<found_file> in_library;  // not in the manifest, bytes in the library
  std::uint64_t to_copy = 0;           // would be copied
  std::uint64_t to_copy_bytes = 0;     // of those with a known size
  std::uint64_t unconfirmed = 0;       // in iCloud only, a size matches: checked when backed up
  std::vector<library_gone> gone;      // the manifest's files no longer there (moved ones included)
  // Backed up, then removed from the folder: held until someone chooses.
  // `left`: someone chose Leave deleted (remembered by hash).
  struct deleted_file {
    std::string asset;
    file_kind kind = file_kind::original;
    std::string name;
    std::string place;  // where it was, under the destination (or absolute, a found file elsewhere)
    std::uint64_t bytes = 0;
    bool left = false;
  };
  std::vector<deleted_file> deleted;
  std::vector<library_group> duplicates;
  std::uint64_t library_files = 0;
  std::uint32_t hashed = 0;
  std::uint32_t remembered = 0;
};
// The report as JSON for Settings: counts and every list.
[[nodiscard]] std::string check_report_json(const check_report& r);

// Deleted on purpose (docs/plans/check-library.md §2.3): what someone chose
// for a file the folder no longer holds. Copy again forgets the manifest row
// (and any Leave deleted for its bytes), so the next Back Up Now copies it;
// Leave deleted remembers its hash, so those bytes are never copied to this
// destination again, under any asset or name, until Copy again.
struct deleted_choice {
  std::string asset;
  file_kind kind = file_kind::original;
  bool copy_again = false;
};
// [worker] Writes the destination's manifest (it may be on a share). Not
// while a run is going (the caller checks). invalid_arg for an unknown file.
[[nodiscard]] expected decide_deleted(std::string_view destination, const std::vector<deleted_choice>& choices);

// The folder under the destination a new file goes into, '/'-separated, ""
// for flat ("2024/2024-05-17" for year_day); the date in local time. Pure.
[[nodiscard]] std::string layout_subdir(std::int64_t created_unix, layout folders);
// <destination>/<layout_subdir>. Pure.
[[nodiscard]] std::string layout_dir(std::string_view destination, std::int64_t created_unix,
                                     layout folders = layout::year_day);
// The manifest and report live here, beside the files.
[[nodiscard]] std::string housekeeping_dir(std::string_view destination);

class engine {
 public:
  engine();
  ~engine();
  engine(const engine&) = delete;
  engine& operator=(const engine&) = delete;

  // Starts the run on its own thread. invalid_arg when one is running.
  [[nodiscard]] expected start(std::unique_ptr<source> src, options opts);
  // Stops between files or mid-copy; the thread ends soon after.
  void cancel() noexcept;
  // Waits for the thread (quit; tests).
  void join() noexcept;
  [[nodiscard]] bool running() const noexcept;
  [[nodiscard]] progress snapshot() const;
  // The last check_only run's report (empty until one finishes).
  [[nodiscard]] check_report last_check() const;

 private:
  void run();
  // options::complete on a copy at `path`. When its bytes changed: `bytes` and
  // `hash` become the file's now, and the new hash is returned (the manifest
  // records it). nullopt when nothing in the file changed.
  std::optional<io::content_hash> complete_copy(const std::string& path, const asset_file& file,
                                                std::uint64_t& bytes, io::content_hash& hash);

  std::unique_ptr<source> source_;
  options options_;
  std::thread thread_;
  std::atomic<bool> cancel_{false};
  std::atomic<bool> running_{false};
  mutable std::mutex mutex_;
  progress progress_;
  check_report check_;
};

}  // namespace mv::shell::backup
