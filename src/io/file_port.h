// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The file port under verified copies and Import (docs/design/18-import.md "Ports").
//
// Portable header; io/file_port_win.cpp (CreateFileW, FlushFileBuffers,
// FILE_FLAG_NO_BUFFERING, MoveFileExW without REPLACE_EXISTING) and
// io/file_port_mac.cpp (open O_EXCL, F_FULLFSYNC, F_NOCACHE, renamex_np
// RENAME_EXCL; Linux uses the same file, with fsync, renameat2
// RENAME_NOREPLACE and posix_fadvise where the Mac has its own call)
// implement it. No HANDLE or fd in the interface (D9).
//
// Worker threads only, never the UI or render thread (rule 1). Nothing here
// logs a path (rule 6). Nothing here overwrites: create is exclusive and the
// rename refuses a taken name (rule 5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.h"

namespace mv::io {

// Uncached reads need sector-aligned buffers and lengths on Windows. Every
// buffer the copy pipeline uses is a multiple of this and aligned to it.
inline constexpr std::size_t kIoAlign = 4096;

class aligned_buffer {
 public:
  aligned_buffer() = default;
  // `bytes` is rounded up to a multiple of kIoAlign. Empty on allocation failure.
  explicit aligned_buffer(std::size_t bytes) noexcept;
  ~aligned_buffer();
  aligned_buffer(aligned_buffer&& other) noexcept;
  aligned_buffer& operator=(aligned_buffer&& other) noexcept;
  aligned_buffer(const aligned_buffer&) = delete;
  aligned_buffer& operator=(const aligned_buffer&) = delete;

  [[nodiscard]] std::uint8_t* data() noexcept { return data_; }
  [[nodiscard]] const std::uint8_t* data() const noexcept { return data_; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return data_ == nullptr; }

 private:
  std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
};

struct file_stat {
  std::uint64_t size = 0;
  std::int64_t mtime_unix = 0;
  bool is_directory = false;
  // The same time at the filesystem's own precision (ns since the Unix
  // epoch; NTFS keeps 100 ns): tells apart two writes within one second.
  std::int64_t mtime_ns = 0;
  // #415: when the file was created on this volume (Windows creation time,
  // macOS birth time), seconds since the Unix epoch. 0 = the filesystem keeps
  // none. Comes with the same call as the size: no extra syscall.
  std::int64_t created_unix = 0;
  // S0 (docs/plans/edit-refresh.md §5): the sync client keeps the bytes in the
  // cloud only (Windows: FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS / _ON_OPEN /
  // OFFLINE, a OneDrive or iCloud placeholder; macOS: SF_DATALESS, an evicted
  // iCloud Drive file). Reading it downloads it. From the same call.
  bool cloud_placeholder = false;
};

// #498: which file a path names: the volume and the file's number on it
// (st_dev and st_ino on POSIX; the volume serial and the 128-bit file id on
// Windows). Another file put at the same path, or a link to one, has another.
// All zero: not known (the filesystem gives none).
struct file_id {
  std::uint64_t volume = 0;
  std::uint64_t high = 0;
  std::uint64_t low = 0;
  [[nodiscard]] bool known() const noexcept { return volume != 0 || high != 0 || low != 0; }
  friend bool operator==(const file_id&, const file_id&) = default;
};

// status::io when nothing is there or it cannot be read.
// status::not_found when nothing is at the path (or a folder on it is
// missing); io for any other failure (refused, a share that did not answer).
[[nodiscard]] result<file_stat> stat_path(std::string_view utf8_path);

// #498: the file at `utf8_path` itself, never through a link: a symlink,
// junction or other name-surrogate reparse point there is
// status::permission_denied, a directory status::io. Does not read the file
// (a cloud placeholder is not downloaded). The id may be unknown (all zero).
[[nodiscard]] result<file_id> identify(std::string_view utf8_path);
// The same for a regular file or a directory (`driftwire serve`'s moves: whether two folders
// are one volume, whether one is inside another whatever the case or normalisation of the
// names). A link there is status::permission_denied, anything else status::io.
[[nodiscard]] result<file_id> identify_entry(std::string_view utf8_path);
// A directory's entries to stable storage (fsync of the directory on POSIX), so the names made
// in it survive a power cut. Windows: nothing to do (its renames are written through).
[[nodiscard]] expected sync_directory(std::string_view utf8_dir);

// Creates `utf8_dir` and any missing parents. Succeeds if it already exists.
[[nodiscard]] expected make_directories(std::string_view utf8_dir);

// Deletes one file (never a directory). Succeeds if it is already gone.
[[nodiscard]] expected remove_file(std::string_view utf8_path);

// Deletes `utf8_dir` and everything in it, never following a link out of it.
// Only for the app's own folders (an add-on version, a download staging
// folder), and a shared folder's trash day its owner empties (serve_trash.h,
// #834); never pointed at anything else of the user's.
[[nodiscard]] expected remove_tree(std::string_view utf8_dir);

// #612: the plain files directly in `utf8_dir` (and, with `with_directories`,
// its child directories), with size and mtime from the listing itself (no
// open per file). Links are always left out, as are "." and "..". A missing
// directory is an empty list, not an error. Worker threads only.
struct dir_child {
  std::string name;
  std::uint64_t size = 0;
  std::int64_t mtime_unix = 0;
  bool is_directory = false;
};
[[nodiscard]] result<std::vector<dir_child>> list_children(std::string_view utf8_dir,
                                                           bool with_directories = false);

// #612 (Settings -> Storage): the bytes and files under `utf8_path`, walked
// without following a link out of it (a link counts as nothing). A file is
// its own size; a missing path is zero, not an error. Worker threads only:
// on a big add-on folder this is thousands of directory entries.
struct tree_usage {
  std::uint64_t bytes = 0;
  std::uint64_t files = 0;
};
[[nodiscard]] tree_usage tree_size(std::string_view utf8_path);

enum class rename_outcome : std::uint8_t { renamed, name_taken };

// Renames within one volume and never replaces: a taken `to` is
// rename_outcome::name_taken, not an error and not an overwrite.
[[nodiscard]] result<rename_outcome> rename_no_replace(std::string_view from_utf8,
                                                       std::string_view to_utf8);

// #498: creates `relative_slash` ('/'-separated) under `base_utf8`, which must
// already be a directory, one part at a time, and never through a link: a
// symlink, junction or other reparse point at any part below the base is
// status::permission_denied (a link already in the folder would otherwise
// carry the files out of it). Returns the directory made or found.
[[nodiscard]] result<std::string> make_directories_beneath(std::string_view base_utf8,
                                                           std::string_view relative_slash);

// #498: marks a file as come from another computer, so the OS checks it
// before it opens or runs (the quarantine attribute on the Mac, which
// Gatekeeper reads; the Mark of the Web on Windows, which SmartScreen and
// Office read). It survives rename_no_replace. `agent` names who received
// it. status::io where the volume keeps no such mark (FAT on Windows).
[[nodiscard]] expected mark_from_elsewhere(std::string_view utf8_path, std::string_view agent);

// #530: hides a file from Explorer and Finder (FILE_ATTRIBUTE_HIDDEN,
// UF_HIDDEN), or shows it again. A transfer's kept temporary is hidden so
// nobody takes it for the finished file; it is shown again before its rename,
// since the flag travels with a rename. status::unsupported_format where the
// OS has no such flag (Linux: there a name that starts with a dot is what file
// managers and ls leave out, so a transfer names its temporary that way).
[[nodiscard]] expected set_hidden(std::string_view utf8_path, bool hidden);
// Whether set_hidden can hide a file on this OS.
#if defined(_WIN32) || defined(__APPLE__)
inline constexpr bool kHasHiddenFlag = true;
#else
inline constexpr bool kHasHiddenFlag = false;
#endif

// A phone's backup: stamps a file with the time its photo was taken, so a file
// manager sorts and dates it by that and not by the day it was copied. Sets the
// modified time, and the created time where the OS lets it be set (Windows; on
// the Mac a modified time before the created one moves the created one back
// too). Never follows a link at the last part. Seconds since 1970, which may be
// negative.
[[nodiscard]] expected set_file_times(std::string_view utf8_path, std::int64_t unix_seconds);

// `driftwire serve`: what `relative_slash` ('/'-separated; empty is `root`
// itself) names under `root`, reached one part at a time from `root` and never
// through a link at any part (status::permission_denied). A part that is ".",
// ".." or empty is status::invalid_arg, and anything missing status::io. Each
// part is resolved against the folder already reached, so swapping a folder
// for a link after it was checked changes nothing (POSIX: openat on open
// descriptors; Windows: every folder of the walk held open, which keeps it
// from being renamed). `root` itself is trusted. A cloud placeholder is not
// downloaded.
[[nodiscard]] result<file_stat> stat_beneath(std::string_view root, std::string_view relative_slash);
[[nodiscard]] result<std::vector<dir_child>> list_beneath(std::string_view root, std::string_view relative_slash,
                                                          bool with_directories = false);

enum class read_mode : std::uint8_t {
  sequential,  // the source read: the OS may read ahead
  uncached,    // the verify read-back: from the device, never the page cache
};

class file_reader {
 public:
  file_reader();
  ~file_reader();
  file_reader(file_reader&&) noexcept;
  file_reader& operator=(file_reader&&) noexcept;
  file_reader(const file_reader&) = delete;
  file_reader& operator=(const file_reader&) = delete;

  // `concurrent`: the file will take several read_at calls at once from
  // different threads (an overlapped handle on Windows; any fd on POSIX).
  [[nodiscard]] expected open(std::string_view utf8_path, read_mode mode,
                              bool concurrent = false);
  // #498: a sequential open of exactly the file identify() (or a walk) saw:
  // a link at the last part is never followed (status::permission_denied),
  // and a file whose id is not `expect` (swapped since, or reached through a
  // folder swapped for a link) is status::corrupt. An unknown `expect` checks
  // only the link.
  [[nodiscard]] expected open_same(std::string_view utf8_path, const file_id& expect);
  // `driftwire serve`: a sequential open of the regular file `relative_slash`
  // names under `root`, as stat_beneath reaches it. Nothing but a regular file
  // opens (a folder, a device or a pipe is status::io, and never blocks).
  [[nodiscard]] expected open_beneath(std::string_view root, std::string_view relative_slash);
  // Fills up to `into.size()` bytes; 0 at end of file. For read_mode::uncached
  // `into` must be an aligned_buffer's memory (aligned, a kIoAlign multiple).
  [[nodiscard]] result<std::size_t> read(std::span<std::uint8_t> into);
  // Positional: does not move read()'s cursor, and calls from several threads
  // run as separate requests (each one a round trip on a network share). For
  // read_mode::uncached `offset` is a kIoAlign multiple too. Short only at
  // end of file.
  [[nodiscard]] result<std::size_t> read_at(std::uint64_t offset, std::span<std::uint8_t> into);
  [[nodiscard]] std::uint64_t size() const noexcept;
  void close() noexcept;

 private:
  struct impl;
  std::unique_ptr<impl> impl_;
};

class file_writer {
 public:
  file_writer();
  ~file_writer();  // closes; does not delete (the caller owns cleanup)
  file_writer(file_writer&&) noexcept;
  file_writer& operator=(file_writer&&) noexcept;
  file_writer(const file_writer&) = delete;
  file_writer& operator=(const file_writer&) = delete;

  // Exclusive create: rename_outcome::name_taken if anything is at the path.
  // `concurrent` as for file_reader::open.
  [[nodiscard]] result<rename_outcome> create_new(std::string_view utf8_path,
                                                  bool concurrent = false);
  // #530: a file already there (a transfer's temporary, kept to resume), cut
  // to `offset` and written on from it. status::not_found when it is gone;
  // status::corrupt when it is shorter than `offset` or not a regular file
  // (a link is never followed).
  [[nodiscard]] expected open_resume(std::string_view utf8_path, std::uint64_t offset);
  [[nodiscard]] expected write(std::span<const std::uint8_t> bytes);
  // Positional, as file_reader::read_at.
  [[nodiscard]] expected write_at(std::uint64_t offset, std::span<const std::uint8_t> bytes);
  // Sets the end of file. Before positional writes it sizes the file up
  // front, so no write extends it (Windows runs extending writes one at a
  // time, whatever the handle).
  [[nodiscard]] expected set_size(std::uint64_t bytes);
  // To stable storage: FlushFileBuffers / F_FULLFSYNC (fsync where refused).
  [[nodiscard]] expected flush_durable();
  // Stamps the source's modification time so a later scan sees the same file.
  [[nodiscard]] expected set_mtime(std::int64_t mtime_unix);
  [[nodiscard]] expected close();

 private:
  struct impl;
  std::unique_ptr<impl> impl_;
};

struct tree_entry {
  std::string path_utf8;      // absolute
  std::string relative_utf8;  // from the walk root, '/'-separated on every OS
  std::string name_utf8;
  std::uint64_t size = 0;
  std::int64_t mtime_unix = 0;
  // Listed, but its bytes are only in the cloud (a OneDrive Files On-Demand
  // placeholder; an iCloud Drive file the Mac has evicted, SF_DATALESS).
  // Opening it for reading downloads it, so a caller that must not touch the
  // network skips it (docs/plans/document-search.md slice 0, 2026-10-05).
  bool cloud_only = false;
  // #498: from the walk's own lstat on POSIX; unknown on Windows (its listing
  // gives none: identify() it when needed).
  file_id id;
};

// Every regular file under `utf8_root`, recursively, hidden and system entries
// (and macOS packages) skipped, sorted by relative path (byte order) so two
// walks of the same card list in the same order. Links and junctions are never
// followed; a cloud provider's files (and folders) are walked like any other,
// with `cloud_only` set on those not on this machine. `max_depth` bounds recursion
// (a card is shallow; a network share might not be). `visit` returning false
// stops the walk and the call returns status::cancelled.
//
// A subfolder that cannot be opened is skipped. `incomplete`, when given, says
// whether the listing can be trusted to be everything there is (2026-11-09):
// it is set when a folder failed to list for any reason but a refused
// permission or a folder that has really gone (a share dropping mid-walk, a
// read error, a timeout). What was listed is still visited, and the call still
// succeeds: the caller decides. One that deletes what the walk did not list
// must not do so while this is set.
[[nodiscard]] expected walk_files(std::string_view utf8_root, int max_depth,
                                  const std::function<bool(const tree_entry&)>& visit,
                                  bool* incomplete = nullptr);

enum class entry_kind : std::uint8_t {
  file,       // a regular file
  directory,  // a real directory, walked into
  other,      // a link, junction, device, or a directory past max_depth: never followed
};

// Every entry under `utf8_root`, recursively, with nothing skipped: hidden and
// system entries included, links and junctions reported as entry_kind::other
// rather than followed or dropped. For checking that a folder holds exactly
// what a manifest lists (src/addon); walk_files is the one for a user's card.
// Unsorted. `visit` returning false stops the walk (status::cancelled).
[[nodiscard]] expected walk_all_entries(
    std::string_view utf8_root, int max_depth,
    const std::function<bool(std::string_view relative_slash, entry_kind kind)>& visit);

// Names of the immediate subdirectories of `utf8_dir` (hidden ones and links
// skipped), sorted byte-wise.
[[nodiscard]] result<std::vector<std::string>> child_directories(std::string_view utf8_dir);

// Parent directory and file name of a UTF-8 path, either separator.
[[nodiscard]] std::string_view parent_of(std::string_view utf8_path) noexcept;
[[nodiscard]] std::string_view file_name_of(std::string_view utf8_path) noexcept;
// `dir` + native separator + `name`, not doubling a trailing separator.
[[nodiscard]] std::string join_path(std::string_view dir, std::string_view name);
// '/'-separated relative path to native separators.
[[nodiscard]] std::string native_relative(std::string_view relative_slash);

namespace detail {
// `relative_slash` split at '/' into parts for the *_beneath calls; false for
// an empty, "." or ".." part or one with a backslash. Empty gives no parts.
[[nodiscard]] bool relative_parts(std::string_view relative_slash, std::vector<std::string_view>& parts);
// Bench only (tools/copybench --rtt-us): each request the port sends (open,
// read, write, flush, rename, stat ...) first waits `micros`, as it would on
// a network share, so the deep copy path's effect shows on a local disk. 0,
// the default, costs one relaxed load per request.
void set_simulated_round_trip_us(std::uint32_t micros) noexcept;
void simulated_round_trip() noexcept;
}  // namespace detail

}  // namespace mv::io
