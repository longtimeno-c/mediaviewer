// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// `host tidy-mac on|off` (docs/design/28 "On your own computer"): a Mac that
// opens a shared folder over the network leaves a .DS_Store (Finder's view
// settings) in every folder it looks at. With the switch on, the host removes
// them from its shared folders: once when turned on or when the folders
// change, then every kHostTidyEveryMs. Off by default: it is the one thing the
// host deletes in a shared folder, and only a file named exactly ".DS_Store"
// (not ._ files, which can hold a file's own data).
//
// The walk is on a thread of its own, never under the host loop's lock: a
// sleeping or slow drive delays only the next sweep. It never follows a link
// out of a folder, and never logs a path or a name (rule 6).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mv::driftwire::cli {

inline constexpr int kHostTidyEveryMs = 10 * 60 * 1000;

// Removes every regular file named ".DS_Store" under each folder (the folder's
// own included), without following a link. Stops early when `stop` is set.
// Returns how many it removed; one it cannot remove is left and not counted.
[[nodiscard]] std::uint64_t remove_ds_store(const std::vector<std::string>& folders,
                                            const std::atomic<bool>* stop = nullptr);

class mac_tidy {
 public:
  explicit mac_tidy(int every_ms = kHostTidyEveryMs);
  ~mac_tidy();  // stops the thread, within one file's removal
  mac_tidy(const mac_tidy&) = delete;
  mac_tidy& operator=(const mac_tidy&) = delete;

  // On (and the folders), or off. A change sweeps now; the same again does
  // nothing. Never blocks on a sweep.
  void want(bool on, std::vector<std::string> folders);
  // Removed since it started.
  [[nodiscard]] std::uint64_t removed() const noexcept { return removed_.load(); }

 private:
  void run();

  const int every_ms_;
  std::mutex m_;
  std::condition_variable cv_;
  bool on_ = false;                   // under m_
  std::vector<std::string> folders_;  // under m_
  bool changed_ = false;              // under m_: sweep now
  std::atomic<bool> stop_{false};
  std::atomic<std::uint64_t> removed_{0};
  std::thread t_;
};

}  // namespace mv::driftwire::cli
