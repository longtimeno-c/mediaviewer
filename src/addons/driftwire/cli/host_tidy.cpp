// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "addons/driftwire/cli/host_tidy.h"

#include <chrono>
#include <filesystem>
#include <system_error>
#include <utility>

namespace mv::driftwire::cli {

namespace fs = std::filesystem;

namespace {

fs::path path_of(const std::string& utf8) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

// A link (or, on Windows, a junction) is never walked into: it may lead out of the folder.
bool is_link(const fs::directory_entry& e) {
  std::error_code ec;
  const fs::file_status st = e.symlink_status(ec);
  if (ec) return true;
#if defined(_MSC_VER)
  if (st.type() == fs::file_type::junction) return true;
#endif
  return st.type() == fs::file_type::symlink;
}

}  // namespace

std::uint64_t remove_ds_store(const std::vector<std::string>& folders, const std::atomic<bool>* stop) {
  const fs::path name(".DS_Store");
  std::uint64_t removed = 0;
  const auto remove_if_litter = [&](const fs::directory_entry& e) {
    if (e.path().filename() != name || is_link(e)) return;
    std::error_code ec;
    if (!e.is_regular_file(ec) || ec) return;
    if (fs::remove(e.path(), ec) && !ec) ++removed;
  };
  for (const auto& f : folders) {
    if (stop && stop->load()) break;
    std::error_code ec;
    fs::recursive_directory_iterator it(path_of(f), fs::directory_options::skip_permission_denied, ec);
    if (ec) continue;  // not there now (a drive asleep or unplugged): the next sweep
    for (const fs::recursive_directory_iterator end; it != end;) {
      if (stop && stop->load()) break;
      const fs::directory_entry& e = *it;
      if (is_link(e)) {
        it.disable_recursion_pending();
      } else {
        remove_if_litter(e);
      }
      it.increment(ec);
      if (ec) break;  // the folder went away under the walk
    }
  }
  return removed;
}

mac_tidy::mac_tidy(int every_ms) : every_ms_(every_ms) {
  t_ = std::thread([this] { run(); });
}

mac_tidy::~mac_tidy() {
  {
    std::lock_guard g(m_);
    stop_.store(true);
  }
  cv_.notify_all();
  if (t_.joinable()) t_.join();
}

void mac_tidy::want(bool on, std::vector<std::string> folders) {
  {
    std::lock_guard g(m_);
    if (on == on_ && folders == folders_) return;
    on_ = on;
    folders_ = std::move(folders);
    changed_ = true;
  }
  cv_.notify_all();
}

void mac_tidy::run() {
  std::unique_lock lock(m_);
  while (!stop_.load()) {
    cv_.wait_for(lock, std::chrono::milliseconds(every_ms_), [this] { return stop_.load() || changed_; });
    if (stop_.load()) break;
    changed_ = false;
    if (!on_ || folders_.empty()) continue;
    const std::vector<std::string> folders = folders_;
    lock.unlock();
    removed_ += remove_ds_store(folders, &stop_);
    lock.lock();
  }
}

}  // namespace mv::driftwire::cli
