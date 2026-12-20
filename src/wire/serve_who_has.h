// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Who has which photo, in a backup folder two devices back up into at once (issue #818;
// docs/design/26 "The Mac and the iPhone at once"; docs/plans/mobile.md §10b "Together").
//
// A Mac and an iPhone signed in to one iCloud library both back up every photo in it. Each knows
// only what it sent itself (the Mac's manifest, the phone's ledger), so before this each fetched
// every original from iCloud, hashed it and offered it, and two devices on the same photo at the
// same moment both sent all of its bytes. The service is where they meet, so it keeps:
//
//   - what was delivered, by Photos identity (iCloud's id for the photo, which both devices
//     share, and the file's original name): where it went, its size and hash, and which device
//     sent it. Kept in the folder's `.mediaviewer-phone-backup/delivered.jsonl`, one line per
//     delivery appended (the service's own record, never a photo's), so a restart keeps it.
//     An answer "done" is given only for a file that is still there and still those bytes
//     (its size, then its time or, when that moved, its hash through the book's cache):
//     a copy someone deleted from the folder is sent again, as both backups promise;
//   - who is on what now: a device asks before it fetches ("claims") and is told, per file,
//     mine (go on), done (record it, fetch nothing) or busy (another device has it now: come
//     back to it at the end of the run). A claim lasts kClaimSeconds from the last sign of
//     life (a claim, a write's bytes) and ends when the file is delivered or dropped;
//   - copies whose file time could not be set to when the photo was taken (a volume that
//     keeps no such time, a refused change): tried again at each claim and each delivery into
//     that folder until they take it, and counted in every claims answer, so both devices can
//     say so in plain words.
//
// Nothing here names a path or a photo in a log (rule 6). Portable (D9).
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "io/file_port.h"
#include "wire/serve_wire.h"

namespace mv::driftwire::serve::backup {

class book;

// The longest a claim lasts with no sign of the device that made it.
inline constexpr int kClaimSeconds = 300;
// A delivered file's time is set again at most this many times in one go (claims, a delivery).
inline constexpr std::size_t kStampsAtOnce = 64;
// Bytes hashed at most to answer one claims question (the rest are "busy", asked again later), so
// it is answered well within the client's wait.
inline constexpr std::uint64_t kHashBytesAtOnce = 1ull << 30;
// Past this many claims held in a folder, the expired ones are forgotten.
inline constexpr std::size_t kClaimsHeld = 4096;

class who_has {
 public:
  using device_key = std::array<std::uint8_t, 32>;

  // Tests: the clock claims run by. Empty: steady_clock.
  std::function<std::chrono::steady_clock::time_point()> now;
  // Sets a file's time (io::set_file_times; the tests make it fail).
  std::function<bool(const std::string& path, std::int64_t taken)> stamp;

  // One answer per ask, in order. `drops`: this device's own claims it gave up (a fetch that
  // failed). `label`: this device's name, which the other device is told while it is busy.
  [[nodiscard]] std::vector<asset_claim> claim(const root_config& root, const device_key& device,
                                                std::string_view label, const std::vector<asset_ref>& asks,
                                                const std::vector<asset_ref>& drops, book* cache);
  // A write of this file opened, or sent more: the claim lives on (made if there is none).
  void alive(const root_config& root, const asset_ref& ref, const device_key& device, std::string_view label);
  // It is in the folder at `rel` (placed by a write, or there already when it was offered).
  void delivered(const root_config& root, const asset_ref& ref, const std::string& rel, std::uint64_t size,
                 const std::string& hash, const device_key& device, std::string_view label);
  // Sets `rel`'s time to `taken`. False when it could not: it is kept to try again and counted.
  bool stamp_file(const root_config& root, const std::string& rel, std::int64_t taken);
  // Tries again the times not set yet; how many are still not set.
  std::uint64_t retry_stamps(const root_config& root);

 private:
  struct entry {
    std::string rel, hash, by;
    std::uint64_t size = 0;
    // The file as it was when recorded, or last hashed: no hash is needed while all of these are
    // still the same. A time alone is not enough: a copy deleted and another of the same name and
    // size put there is dated to its own capture second, which may be the same. Not kept across a
    // restart (the first question after one hashes).
    std::int64_t mtime_ns = 0;  // 0: unknown
    std::int64_t created = 0;
    io::file_id id{};
    device_key device{};
  };
  struct held {
    device_key device{};
    std::string label;
    std::chrono::steady_clock::time_point until{};
  };
  struct folder {
    bool loaded = false;
    std::map<std::string, entry> done;           // by asset '\n' name
    std::map<std::string, held> claims;          // by asset '\n' name
    std::map<std::string, std::int64_t> stamps;  // rel -> taken, not set yet
  };
  [[nodiscard]] std::chrono::steady_clock::time_point clock() const;
  folder& load(const root_config& root);  // m_ held
  void append(const root_config& root, const std::string& line);  // m_ held
  bool set_time(const std::string& path, std::int64_t taken) const;
  std::uint64_t retry_locked(const root_config& root, folder& f);
  void follow_time(const root_config& root, folder& f, const std::string& rel, std::int64_t before_ns);  // m_ held

  std::mutex m_;
  std::map<std::string, folder> folders_;  // by root id + '\n' + path
};

// The register's file under a backup folder.
inline constexpr const char* kDeliveredFile = "delivered.jsonl";

}  // namespace mv::driftwire::serve::backup
