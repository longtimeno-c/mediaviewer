// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <exiv2/exiv2.hpp>

#include "fixtures.h"
#include "io/paths.h"
#include "io/rename_stop.h"
#include "mediaviewer/mediaviewer.h"

using namespace std::chrono_literals;

namespace {

struct session_guard {
  mv_session_t handle = nullptr;
  explicit session_guard(uint32_t workers = 2) {
    mv_session_config config{};
    config.worker_count = workers;
    config.enable_etw = 0;
    REQUIRE(mv_session_create(&config, &handle) == MV_OK);
  }
  ~session_guard() {
    if (handle) mv_session_release(handle);
  }
  session_guard(const session_guard&) = delete;
  session_guard& operator=(const session_guard&) = delete;
};

// GetTempFileNameW derives its name from the clock and only guarantees the
// name is free of a *file*. These tests leave their directories behind, so a
// later run drew a name whose directory (and its thumbs/ child) already
// existed and the CreateDirectoryW assert failed. Keep trying until we own a
// genuinely fresh directory.
std::wstring temp_dir() {
  wchar_t root[MAX_PATH]{};
  REQUIRE(::GetTempPathW(MAX_PATH, root) > 0);
  static std::atomic<unsigned> counter{0};
  // No statement after a FAIL: Debug /W4 /WX reports it unreachable (C4702).
  std::wstring made;
  for (unsigned attempt = 0; made.empty() && attempt < 512; ++attempt) {
    wchar_t path[MAX_PATH]{};
    std::swprintf(path, MAX_PATH, L"%smvf%lu_%u", root,
                  static_cast<unsigned long>(::GetCurrentProcessId()),
                  counter.fetch_add(1, std::memory_order_relaxed));
    if (::CreateDirectoryW(path, nullptr)) {
      made = path;
    } else {
      REQUIRE(::GetLastError() == ERROR_ALREADY_EXISTS);
    }
  }
  REQUIRE_FALSE(made.empty());  // could not create a unique temp directory
  return made;
}

std::string utf8(const std::wstring& w) {
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string s(static_cast<std::size_t>(n - 1), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
  return s;
}

void write_bmp(const std::wstring& dir, const wchar_t* name) {
  const std::uint8_t rgba[] = {255, 0, 0, 255, 0, 255, 0, 255,
                               0, 0, 255, 255, 255, 255, 0, 255};
  auto bytes = fixtures::bmp_rgba(2, 2, rgba);
  std::ofstream f(dir + L"\\" + name, std::ios::binary);
  REQUIRE(f.good());
  f.write(reinterpret_cast<const char*>(bytes.data()),
          static_cast<std::streamsize>(bytes.size()));
}

bool wait_kind(mv_session_t s, mv_completion_kind kind, mv_completion* out) {
  HANDLE wait = static_cast<HANDLE>(mv_completion_wait_handle(s));
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  mv_completion buf[16]{};
  while (std::chrono::steady_clock::now() < deadline) {
    if (::WaitForSingleObject(wait, 200) == WAIT_OBJECT_0) {
      const uint32_t n = mv_completion_drain(s, buf, 16);
      for (uint32_t i = 0; i < n; ++i) {
        if (buf[i].kind == static_cast<uint32_t>(kind)) {
          if (out) *out = buf[i];
          return true;
        }
      }
    }
  }
  return false;
}

// Every completion kind drained for `span` (wait_kind drops a batch's others).
std::vector<uint32_t> drain_kinds(mv_session_t s, std::chrono::milliseconds span) {
  HANDLE wait = static_cast<HANDLE>(mv_completion_wait_handle(s));
  const auto deadline = std::chrono::steady_clock::now() + span;
  std::vector<uint32_t> kinds;
  mv_completion buf[16]{};
  while (std::chrono::steady_clock::now() < deadline) {
    if (::WaitForSingleObject(wait, 50) == WAIT_OBJECT_0) {
      const uint32_t n = mv_completion_drain(s, buf, 16);
      for (uint32_t i = 0; i < n; ++i) kinds.push_back(buf[i].kind);
    }
  }
  return kinds;
}

// The Windows chrome shows its loading pulse from FOLDER_SELECTED until an
// IMAGE_OPENED / VIDEO_OPENED: each selected must be answered.
bool every_selected_opens(const std::vector<uint32_t>& kinds) {
  bool waiting = false;
  for (uint32_t k : kinds) {
    if (k == MV_COMPLETION_FOLDER_SELECTED) waiting = true;
    if (k == MV_COMPLETION_IMAGE_OPENED || k == MV_COMPLETION_VIDEO_OPENED) waiting = false;
  }
  return !waiting;
}

// drain_kinds for `span`, then on while a FOLDER_SELECTED is still unanswered
// (up to 20 s): the open that answers it is a decode, and a Debug runner can
// take longer than `span` to finish one. A selection never answered still
// fails every_selected_opens.
std::vector<uint32_t> drain_settled(mv_session_t s, std::chrono::milliseconds span) {
  auto kinds = drain_kinds(s, span);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (!every_selected_opens(kinds) && std::chrono::steady_clock::now() < deadline) {
    const auto more = drain_kinds(s, std::chrono::milliseconds(250));
    kinds.insert(kinds.end(), more.begin(), more.end());
  }
  return kinds;
}

}  // namespace

TEST_CASE("a folder of only subfolders does not say it is loading", "[abi][folder]") {
  // 2026-11-14: a library root holding only subfolders pushed FOLDER_SELECTED
  // for item 0 of none, and the pulse ran for good.
  const auto dir = temp_dir();
  REQUIRE(::CreateDirectoryW((dir + L"\\2024").c_str(), nullptr));
  write_bmp(dir + L"\\2024", L"cover.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);
  const auto kinds = drain_kinds(session.handle, 1500ms);
  CHECK(std::find(kinds.begin(), kinds.end(), uint32_t{MV_COMPLETION_FOLDER_READY}) != kinds.end());
  CHECK(std::find(kinds.begin(), kinds.end(), uint32_t{MV_COMPLETION_FOLDER_SELECTED}) == kinds.end());
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("a refresh that keeps the photo on screen leaves nothing loading", "[abi][folder]") {
  // A file landing beside the one on screen (or a re-sort) keeps the selection
  // without decoding it again, so it must not say a load started.
  const auto dir = temp_dir();
  write_bmp(dir, L"b.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\b.bmp").c_str(), &job) == MV_OK);
  auto kinds = drain_settled(session.handle, 1500ms);
  REQUIRE(std::find(kinds.begin(), kinds.end(), uint32_t{MV_COMPLETION_FOLDER_READY}) != kinds.end());
  CHECK(every_selected_opens(kinds));

  const auto changed = [](const std::vector<uint32_t>& k) {
    return std::find(k.begin(), k.end(), uint32_t{MV_COMPLETION_FOLDER_CHANGED}) != k.end();
  };
  write_bmp(dir, L"a.bmp");
  kinds = drain_settled(session.handle, 3000ms);
  REQUIRE(changed(kinds));
  CHECK(every_selected_opens(kinds));
  uint32_t selected = 99;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  CHECK(selected == 1);  // still b.bmp, one later

  REQUIRE(mv_folder_set_sort(session.handle, 8) == MV_OK);  // name, descending
  kinds = drain_settled(session.handle, 1500ms);
  REQUIRE(changed(kinds));
  CHECK(every_selected_opens(kinds));
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open lists stills and serves item names", "[abi][folder]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"one.bmp");
  write_bmp(dir, L"two.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);
  REQUIRE(job != 0);

  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  REQUIRE(c.status == MV_OK);
  REQUIRE(c.payload == 2ll);

  uint32_t count = 0;
  REQUIRE(mv_folder_count(session.handle, &count) == MV_OK);
  REQUIRE(count == 2);

  char name[64]{};
  uint32_t bytes = 0;
  REQUIRE(mv_folder_item_name(session.handle, 0, name, sizeof(name), &bytes) == MV_OK);
  REQUIRE(std::string(name) == "one.bmp");

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open decodes the file it was opened on beside the scan", "[abi][folder]") {
  // The opened file starts decoding before the listing lands (it used to wait
  // for the scan and sort of the whole folder). Whichever finishes first, the
  // listing selects that file and the session ends up showing it.
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  {
    const std::uint8_t rgba[] = {9, 9, 9, 255, 9, 9, 9, 255, 9, 9, 9, 255};
    const auto bytes = fixtures::bmp_rgba(3, 1, rgba);
    std::ofstream f(dir + L"\\b.bmp", std::ios::binary);
    REQUIRE(f.good());
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  write_bmp(dir, L"c.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  const std::string opened = utf8(dir + L"\\b.bmp");
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), opened.c_str(), &job) == MV_OK);
  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  REQUIRE(c.payload == 3ll);
  uint32_t selected = 99;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  REQUIRE(selected == 1);

  mv_image_info info{};
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline) {
    REQUIRE(mv_session_image_info(session.handle, &info) == MV_OK);
    if (info.width != 0) break;
    std::this_thread::sleep_for(10ms);
  }
  REQUIRE(info.width == 3);  // b.bmp, not a neighbour's 2x2
  REQUIRE(info.height == 1);

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open_list shows a result the old folder was prefetching", "[abi][folder][list]") {
  // Issue #435: a search result that was a neighbour of the photo on screen
  // already had a prefetch decode queued or running. open_list moves the folder
  // generation on, so that decode cancels itself; it must not also stand in
  // for the result's own decode, or the canvas keeps the old photo until the
  // user steps away and back.
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  constexpr std::uint32_t big_w = 3000;
  constexpr std::uint32_t big_h = 2000;
  {
    const std::vector<std::uint8_t> rgba(std::size_t{big_w} * big_h * 4, 128);
    const auto bytes = fixtures::bmp_rgba(big_w, big_h, rgba.data());
    std::ofstream f(dir + L"\\b.bmp", std::ios::binary);
    REQUIRE(f.good());
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  const std::string first = utf8(dir + L"\\a.bmp");
  const std::string result = utf8(dir + L"\\b.bmp");
  for (int round = 0; round < 3; ++round) {
    session_guard session;
    uint64_t job = 0;
    REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), first.c_str(), &job) == MV_OK);
    // The listing selects a.bmp and queues b.bmp's prefetch.
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, nullptr));

    const char* paths[] = {result.c_str()};
    REQUIRE(mv_folder_open_list(session.handle, "b", paths, nullptr, 1, 0, &job) == MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, nullptr));

    mv_image_info info{};
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline) {
      REQUIRE(mv_session_image_info(session.handle, &info) == MV_OK);
      if (info.width == big_w) break;
      std::this_thread::sleep_for(10ms);
    }
    REQUIRE(info.width == big_w);  // b.bmp, not a.bmp left on screen
    REQUIRE(info.height == big_h);
    REQUIRE(mv_folder_close(session.handle) == MV_OK);
  }
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open_list moves the view generation on", "[abi][folder][list]") {
  // A clip on screen when a search ran stayed current in the video session
  // (same generation), so a clip opened from the results never replaced it
  // until an arrow key bumped the generation. The list's open is navigation.
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  write_bmp(dir, L"b.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  const std::string first = utf8(dir + L"\\a.bmp");
  const std::string result = utf8(dir + L"\\b.bmp");
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), first.c_str(), &job) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, nullptr));
  uint32_t before = 0;
  REQUIRE(mv_session_current_generation(session.handle, &before) == MV_OK);

  const char* paths[] = {result.c_str()};
  REQUIRE(mv_folder_open_list(session.handle, "b", paths, nullptr, 1, 0, &job) == MV_OK);
  uint32_t after = 0;
  REQUIRE(mv_session_current_generation(session.handle, &after) == MV_OK);
  REQUIRE(static_cast<int32_t>(after - before) > 0);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, nullptr));
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open lists child folders and summarises a tile", "[abi][folder][pr26]") {
  const auto dir = temp_dir();
  REQUIRE(::CreateDirectoryW((dir + L"\\2024").c_str(), nullptr));
  write_bmp(dir + L"\\2024", L"cover.bmp");
  REQUIRE(::CreateDirectoryW((dir + L"\\@eaDir").c_str(), nullptr));
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);

  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  REQUIRE(c.status == MV_OK);
  REQUIRE(c.payload == 0ll);

  uint32_t items = 0, subs = 0;
  REQUIRE(mv_folder_count(session.handle, &items) == MV_OK);
  REQUIRE(items == 0);
  REQUIRE(mv_folder_subfolder_count(session.handle, &subs) == MV_OK);
  REQUIRE(subs == 1);

  char name[64]{};
  uint32_t bytes = 0;
  REQUIRE(mv_folder_subfolder_name(session.handle, 0, name, sizeof(name), &bytes) == MV_OK);
  REQUIRE(std::string(name) == "2024");

  REQUIRE(mv_folder_request_summary(session.handle, 0) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_SUMMARY, &c));
  if (c.status != MV_OK) {
    // A watcher relist can cancel the first request; retry once it has settled.
    REQUIRE(mv_folder_request_summary(session.handle, 0) == MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_SUMMARY, &c));
  }
  REQUIRE(c.status == MV_OK);

  mv_folder_summary summary{};
  REQUIRE(mv_folder_summary_at(session.handle, 0, &summary) == MV_OK);
  REQUIRE((summary.flags & 1u) != 0);
  REQUIRE(summary.media_count == 1);
  REQUIRE(summary.subdir_count == 0);
  REQUIRE((summary.flags & 4u) == 0);  // photos_inside is for a descendant cover
  REQUIRE((summary.flags & 8u) == 0);
  REQUIRE((summary.flags & 16u) == 0);  // nothing but the photo in there

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_folder_open lists the folder's other files (ABI 0.50)", "[abi][folder]") {
  // A setup folder's shape: folders and installers, no photos.
  const auto dir = temp_dir();
  REQUIRE(::CreateDirectoryW((dir + L"\\OBS").c_str(), nullptr));
  {
    std::ofstream f(dir + L"\\OBS\\obs.ini", std::ios::binary);
    f << "x";
  }
  for (const wchar_t* name : {L"NDI 6 Runtime.exe", L"listener5.3.exe"}) {
    std::ofstream f(dir + L"\\" + name, std::ios::binary);
    f << "1234";
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);
  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  REQUIRE(c.status == MV_OK);

  uint32_t items = 0, files = 0;
  REQUIRE(mv_folder_count(session.handle, &items) == MV_OK);
  CHECK(items == 0);
  REQUIRE(mv_folder_file_count(session.handle, &files) == MV_OK);
  REQUIRE(files == 2);
  char name[256]{};
  uint32_t bytes = 0;
  REQUIRE(mv_folder_file_name(session.handle, 0, name, sizeof(name), &bytes) == MV_OK);
  CHECK(std::string(name) == "listener5.3.exe");
  REQUIRE(mv_folder_file_path(session.handle, 1, name, sizeof(name), &bytes) == MV_OK);
  CHECK(std::string(name) == utf8(dir + L"\\NDI 6 Runtime.exe"));
  mv_folder_file info{};
  REQUIRE(mv_folder_file_at(session.handle, 1, &info) == MV_OK);
  CHECK(info.size == 4);
  CHECK(info.mtime_unix > 0);
  CHECK(mv_folder_file_at(session.handle, 2, &info) == MV_ERR_INVALID_ARG);

  // The OBS tile holds a file that is not media: not "Empty".
  uint32_t subs = 0;
  REQUIRE(mv_folder_subfolder_count(session.handle, &subs) == MV_OK);
  REQUIRE(subs == 1);
  REQUIRE(mv_folder_request_summary(session.handle, 0) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_SUMMARY, &c));
  if (c.status != MV_OK) {
    REQUIRE(mv_folder_request_summary(session.handle, 0) == MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_SUMMARY, &c));
  }
  REQUIRE(c.status == MV_OK);
  mv_folder_summary summary{};
  REQUIRE(mv_folder_summary_at(session.handle, 0, &summary) == MV_OK);
  CHECK((summary.flags & 16u) != 0);
  CHECK(summary.media_count == 0);

  // Closing drops them with the rest of the listing.
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  REQUIRE(mv_folder_file_count(session.handle, &files) == MV_OK);
  CHECK(files == 0);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("a listing that ends after mv_folder_close publishes nothing", "[abi][folder]") {
  // The order is forced by size: a few thousand files are still being listed
  // when mv_folder_close returns, an instant after mv_folder_open did. The
  // listing then ran on and wrote the closed folder's other files and stops
  // back (files == 2 after close, msvc-asan Debug, PR #846, 2026-12-19).
  const auto dir = temp_dir();
  for (int i = 0; i < 3000; ++i) {
    std::ofstream f(dir + L"\\notes" + std::to_wstring(i) + L".txt", std::ios::binary);
    f << "x";
  }
  write_bmp(dir, L"a.bmp");
  const auto thumbs = temp_dir();  // outside the folder: its writes wake no watcher
  mv::io::set_thumb_cache_dir_override(utf8(thumbs));

  session_guard session;
  HANDLE wait = static_cast<HANDLE>(mv_completion_wait_handle(session.handle));
  for (int round = 0; round < 5; ++round) {
    uint64_t job = 0;
    REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);
    REQUIRE(mv_folder_close(session.handle) == MV_OK);
    // Every job the open started has run: a worker counts a job only after it
    // returns, so whatever the listing published is in by now.
    mv_job_stats stats{};
    bool idle = false;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!idle && std::chrono::steady_clock::now() < deadline) {
      REQUIRE(mv_session_job_stats(session.handle, &stats) == MV_OK);
      idle = stats.queue_depth == 0 && stats.submitted == stats.completed + stats.cancelled;
      if (!idle) std::this_thread::sleep_for(10ms);
    }
    REQUIRE(idle);
    uint32_t files = 99, items = 99, subs = 99;
    REQUIRE(mv_folder_file_count(session.handle, &files) == MV_OK);
    REQUIRE(mv_folder_count(session.handle, &items) == MV_OK);
    REQUIRE(mv_folder_subfolder_count(session.handle, &subs) == MV_OK);
    CHECK(files == 0);
    CHECK(items == 0);
    CHECK(subs == 0);
    // Only the close's own empty FOLDER_READY: no listing of the closed folder.
    mv_completion buf[16]{};
    while (::WaitForSingleObject(wait, 0) == WAIT_OBJECT_0) {
      const uint32_t n = mv_completion_drain(session.handle, buf, 16);
      if (n == 0) break;
      for (uint32_t i = 0; i < n; ++i) {
        CHECK(buf[i].kind != static_cast<uint32_t>(MV_COMPLETION_FOLDER_CHANGED));
        if (buf[i].kind == static_cast<uint32_t>(MV_COMPLETION_FOLDER_READY)) CHECK(buf[i].payload == 0);
      }
    }
  }
  mv::io::set_thumb_cache_dir_override({});
}

namespace {

std::string item_string(mv_session_t s, uint32_t index,
                        mv_status (MV_CALL* fn)(mv_session_t, uint32_t, char*, uint32_t,
                                                uint32_t*)) {
  char buf[1024]{};
  uint32_t bytes = 0;
  REQUIRE(fn(s, index, buf, sizeof(buf), &bytes) == MV_OK);
  return std::string(buf);
}

std::string base_name(const std::string& path) {
  const auto slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

}  // namespace

TEST_CASE("a RAW+JPEG pair and a Live Photo are one stop each over the ABI",
          "[abi][folder][pairing]") {
  // Renamed BMPs: listing and pairing go by name; nothing here needs a RAW or
  // HEIC decoder.
  const auto dir = temp_dir();
  write_bmp(dir, L"DSC_0001.JPG");
  write_bmp(dir, L"DSC_0001.NEF");
  write_bmp(dir, L"DSC_0002.ARW");
  write_bmp(dir, L"IMG_0003.JPG");
  write_bmp(dir, L"IMG_0003.MOV");
  write_bmp(dir, L"other.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  // Explorer opened the RAW half: the pair's stop is selected.
  const std::string nef = utf8(dir + L"\\DSC_0001.NEF");
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nef.c_str(), &job) == MV_OK);
  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  REQUIRE(c.payload == 4ll);  // stops, not files

  uint32_t count = 0;
  REQUIRE(mv_folder_count(session.handle, &count) == MV_OK);
  REQUIRE(count == 4);

  mv_folder_item item{};
  REQUIRE(mv_folder_item_at(session.handle, 0, &item) == MV_OK);
  REQUIRE(item.pair_kind == MV_PAIR_RAW_JPEG);
  REQUIRE((item.flags & 1u) == 1u);  // selected: the NEF asked for landed here
  REQUIRE((item.flags & 2u) == 0u);  // the primary is the JPEG
  REQUIRE(item_string(session.handle, 0, &mv_folder_item_name) == "DSC_0001.JPG");
  REQUIRE(base_name(item_string(session.handle, 0, &mv_folder_item_path)) == "DSC_0001.JPG");
  REQUIRE(base_name(item_string(session.handle, 0, &mv_folder_item_pair_path)) == "DSC_0001.NEF");
  uint32_t selected = 99;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  REQUIRE(selected == 0);

  REQUIRE(mv_folder_item_at(session.handle, 1, &item) == MV_OK);
  REQUIRE(item.pair_kind == MV_PAIR_NONE);
  REQUIRE((item.flags & 2u) == 2u);  // an unpaired RAW: the badge flag
  REQUIRE(item_string(session.handle, 1, &mv_folder_item_pair_path).empty());

  REQUIRE(mv_folder_item_at(session.handle, 2, &item) == MV_OK);
  REQUIRE(item.pair_kind == MV_PAIR_LIVE_PHOTO);
  REQUIRE((item.flags & 4u) == 0u);  // a Live Photo stop is its still, not a clip
  REQUIRE(item_string(session.handle, 2, &mv_folder_item_name) == "IMG_0003.JPG");
  REQUIRE(base_name(item_string(session.handle, 2, &mv_folder_item_pair_path)) == "IMG_0003.MOV");

  // Issue #226: the one-call listing carries exactly what the per-item calls do.
  {
    uint32_t n = 0;
    uint32_t bytes = 0;
    REQUIRE(mv_folder_entries(session.handle, nullptr, 0, nullptr, 0, &n, &bytes) ==
            MV_ERR_INVALID_ARG);
    REQUIRE(n == 4);
    REQUIRE(bytes > 0);
    std::vector<mv_folder_entry> entries(n);
    std::vector<char> strings(bytes);
    // One byte short is refused whole: nothing half-written.
    REQUIRE(mv_folder_entries(session.handle, entries.data(), n, strings.data(), bytes - 1, &n,
                              &bytes) == MV_ERR_INVALID_ARG);
    REQUIRE(mv_folder_entries(session.handle, entries.data(), n, strings.data(), bytes, &n,
                              &bytes) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) {
      mv_folder_item one{};
      REQUIRE(mv_folder_item_at(session.handle, i, &one) == MV_OK);
      const mv_folder_entry& e = entries[i];
      REQUIRE(e.item.index == one.index);
      REQUIRE(e.item.flags == one.flags);
      REQUIRE(e.item.size_bytes == one.size_bytes);
      REQUIRE(e.item.mtime_unix == one.mtime_unix);
      REQUIRE(e.item.pair_kind == one.pair_kind);
      REQUIRE(e.moment_ms == -1);
      REQUIRE(std::string(strings.data() + e.name_offset) ==
              item_string(session.handle, i, &mv_folder_item_name));
      REQUIRE(std::string(strings.data() + e.path_offset) ==
              item_string(session.handle, i, &mv_folder_item_path));
      // Thumbs land in the background: one may have arrived since the snapshot.
      const std::string thumb(strings.data() + e.thumb_offset);
      REQUIRE((thumb.empty() || thumb == item_string(session.handle, i, &mv_folder_item_thumb_path)));
      REQUIRE(std::string(strings.data() + e.pair_offset) ==
              item_string(session.handle, i, &mv_folder_item_pair_path));
    }
  }

  // Arrow onto the Live Photo, then a file lands in front of it: the watcher
  // refresh keeps the same stop, now one index later.
  REQUIRE(mv_folder_select(session.handle, 2, &job) == MV_OK);
  write_bmp(dir, L"A_new.bmp");
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  // A copy can raise more than one notification; wait for the listing to hold it.
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline) {
    REQUIRE(mv_folder_count(session.handle, &count) == MV_OK);
    if (count == 5) break;
    std::this_thread::sleep_for(20ms);
  }
  REQUIRE(count == 5);
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  REQUIRE(selected == 3);
  REQUIRE(item_string(session.handle, selected, &mv_folder_item_name) == "IMG_0003.JPG");

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

// 0.20 (issue #210): F2. Told before the file moves, the watcher's relist keeps
// the stop under its new name; without it the next one would slide in.
TEST_CASE("mv_folder_renamed keeps the renamed stop selected", "[abi][folder][rename]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  write_bmp(dir, L"b.bmp");
  write_bmp(dir, L"c.bmp");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  mv_completion c{};
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\b.bmp").c_str(), &job) ==
          MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));

  // b.bmp becomes z.bmp: it sorts last now, and the stop goes with it. The
  // session may still hold the file open for a decode or thumb (a sharing
  // violation on Windows), so a refused move is retried briefly.
  const auto told = [&](const std::string& from, const std::string& to) {
    REQUIRE(mv_folder_renamed(session.handle, from.c_str(), to.c_str()) == MV_OK);
  };
  const auto rename_deadline = std::chrono::steady_clock::now() + 4s;
  auto r = mv::io::rename_stop(utf8(dir + L"\\b.bmp"), {}, "z", told);
  while (!r && std::chrono::steady_clock::now() < rename_deadline) {
    std::this_thread::sleep_for(50ms);
    r = mv::io::rename_stop(utf8(dir + L"\\b.bmp"), {}, "z", told);
  }
  REQUIRE(r);
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  std::string name;
  while (std::chrono::steady_clock::now() < deadline) {
    uint32_t selected = 0;
    if (mv_folder_selected(session.handle, &selected) == MV_OK) {
      name = item_string(session.handle, selected, &mv_folder_item_name);
      if (name == "z.bmp") break;
    }
    std::this_thread::sleep_for(20ms);
  }
  CHECK(name == "z.bmp");
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("scrubbing a folder abandons the decodes it passed", "[abi][folder][cancellation]") {
  // The regression: folder decodes were submitted at background_generation, so
  // ctx.cancelled() was always false and nothing a held arrow key queued could
  // ever be abandoned. Forty steps left forty full decodes (plus prefetch) to
  // finish after the key came up — docs/design/02's "chewing gum".
  const auto dir = temp_dir();
  constexpr int files = 40;
  for (int i = 0; i < files; ++i) {
    wchar_t name[32]{};
    std::swprintf(name, 32, L"img%02d.bmp", i);
    write_bmp(dir, name);
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), nullptr, &job) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, nullptr));

  mv_job_stats before{};
  REQUIRE(mv_session_job_stats(session.handle, &before) == MV_OK);

  // A held arrow key, as fast as the message loop can deliver it.
  for (uint32_t i = 1; i < files; ++i) {
    uint64_t select_job = 0;
    REQUIRE(mv_folder_select(session.handle, i, &select_job) == MV_OK);
  }

  mv_job_stats after{};
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  bool drained = false;
  while (std::chrono::steady_clock::now() < deadline) {
    REQUIRE(mv_session_job_stats(session.handle, &after) == MV_OK);
    if (after.queue_depth == 0 && after.completed + after.cancelled >= after.submitted) {
      drained = true;
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  REQUIRE(drained);

  // Something was thrown away. If the count is unchanged, the decodes went back
  // to being uncancellable background work.
  REQUIRE(after.cancelled > before.cancelled);

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

// PR 9: sort order lives in the session, so filmstrip, gallery and arrow keys all
// see one order. set_sort re-sorts in place and keeps the current stop.
TEST_CASE("mv_folder_set_sort re-sorts the listing and keeps the current stop", "[abi][folder][sort]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  write_bmp(dir, L"b.bmp");
  write_bmp(dir, L"c.bmp");
  {  // b is the largest, then c, then a: pad the files so the sizes differ.
    std::ofstream b(dir + L"\\b.bmp", std::ios::binary | std::ios::app);
    b << std::string(4000, 'x');
    std::ofstream c(dir + L"\\c.bmp", std::ios::binary | std::ios::app);
    c << std::string(2000, 'x');
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  int32_t packed = -1;
  REQUIRE(mv_folder_get_sort(session.handle, &packed) == MV_OK);
  CHECK(packed == 0);  // name, ascending

  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\c.bmp").c_str(), &job) ==
          MV_OK);
  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));

  const auto names = [&] {
    std::string out;
    uint32_t n = 0;
    REQUIRE(mv_folder_count(session.handle, &n) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) out += item_string(session.handle, i, mv_folder_item_name) + " ";
    return out;
  };
  CHECK(names() == "a.bmp b.bmp c.bmp ");
  uint32_t selected = 0;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  CHECK(selected == 2);  // c.bmp

  // Size, descending: b (4k+), c (2k+), a. Key 2 = size, bit 3 = descending.
  REQUIRE(mv_folder_set_sort(session.handle, 2 | 8) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names() == "b.bmp c.bmp a.bmp ");
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  CHECK(selected == 1);  // still c.bmp: the current stop followed the file

  REQUIRE(mv_folder_get_sort(session.handle, &packed) == MV_OK);
  CHECK(packed == (2 | 8));
  // An unknown key is name, not undefined behaviour.
  REQUIRE(mv_folder_set_sort(session.handle, 7) == MV_OK);
  REQUIRE(mv_folder_get_sort(session.handle, &packed) == MV_OK);
  CHECK(packed == 0);

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

// 0.19: Settings can leave audio and documents out of the listing. The file a
// folder was opened on and the current stop stay; turning a kind back on
// re-applies the kept scan.
TEST_CASE("mv_folder_set_hidden_kinds leaves audio and documents out", "[abi][folder][settings]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  for (const wchar_t* name : {L"b.mp3", L"c.pdf", L"d.docx"}) {
    std::ofstream f(dir + L"\\" + name, std::ios::binary);
    f << "not really";
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  const auto names = [](mv_session_t s) {
    std::string out;
    uint32_t n = 0;
    REQUIRE(mv_folder_count(s, &n) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) out += item_string(s, i, mv_folder_item_name) + " ";
    return out;
  };
  mv_completion c{};
  uint64_t job = 0;
  {
    session_guard session;
    REQUIRE(mv_folder_set_hidden_kinds(session.handle, MV_FOLDER_HIDE_AUDIO | MV_FOLDER_HIDE_DOCUMENTS) ==
            MV_OK);
    REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\a.bmp").c_str(), &job) ==
            MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
    CHECK(names(session.handle) == "a.bmp ");

    REQUIRE(mv_folder_set_hidden_kinds(session.handle, 0) == MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
    CHECK(names(session.handle) == "a.bmp b.mp3 c.pdf d.docx ");

    REQUIRE(mv_folder_set_hidden_kinds(session.handle, MV_FOLDER_HIDE_AUDIO) == MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
    CHECK(names(session.handle) == "a.bmp c.pdf d.docx ");
    REQUIRE(mv_folder_close(session.handle) == MV_OK);
  }
  {
    // Opening a hidden kind explicitly still shows it.
    session_guard session;
    REQUIRE(mv_folder_set_hidden_kinds(session.handle, MV_FOLDER_HIDE_DOCUMENTS) == MV_OK);
    REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\c.pdf").c_str(), &job) ==
            MV_OK);
    REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
    CHECK(names(session.handle) == "a.bmp b.mp3 c.pdf ");
    uint32_t selected = 0;
    REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
    CHECK(selected == 2);
    REQUIRE(mv_folder_close(session.handle) == MV_OK);
  }
  mv::io::set_thumb_cache_dir_override({});
}

// 0.20 (issue #206): View > Show. A filter's own relist moves off a stop it
// no longer shows; a RAW+JPEG pair is RAW; "Marked" keeps the paths given; a
// filter that leaves nothing keeps the stop on screen.
TEST_CASE("mv_folder_set_kind_filter shows one kind at a time", "[abi][folder][filter]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"a.bmp");
  for (const wchar_t* name : {L"p.jpg", L"p.cr2", L"r.dng", L"v.mp4"}) {
    std::ofstream f(dir + L"\\" + name, std::ios::binary);
    f << "not really";
  }
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  const auto names = [](mv_session_t s) {
    std::string out;
    uint32_t n = 0;
    REQUIRE(mv_folder_count(s, &n) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) out += item_string(s, i, mv_folder_item_name) + " ";
    return out;
  };
  const auto current = [](mv_session_t s) {
    uint32_t selected = 0;
    REQUIRE(mv_folder_selected(s, &selected) == MV_OK);
    return item_string(s, selected, mv_folder_item_name);
  };
  constexpr uint32_t kOnly = MV_FOLDER_HIDE_AUDIO | MV_FOLDER_HIDE_DOCUMENTS;
  mv_completion c{};
  uint64_t job = 0;
  session_guard session;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\a.bmp").c_str(), &job) ==
          MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  CHECK(names(session.handle) == "a.bmp p.jpg r.dng v.mp4 ");

  // Videos: the photo on screen goes, even though the folder was opened on it.
  REQUIRE(mv_folder_set_kind_filter(session.handle,
                                    MV_FOLDER_HIDE_STILLS | MV_FOLDER_HIDE_RAW | kOnly, nullptr, 0) ==
          MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "v.mp4 ");
  CHECK(current(session.handle) == "v.mp4");

  // RAW: the pair (JPEG primary) and the lone DNG.
  REQUIRE(mv_folder_set_kind_filter(session.handle,
                                    MV_FOLDER_HIDE_STILLS | MV_FOLDER_HIDE_CLIPS | kOnly, nullptr, 0) ==
          MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "p.jpg r.dng ");

  // Photos: every still, RAW included.
  REQUIRE(mv_folder_set_kind_filter(session.handle, MV_FOLDER_HIDE_CLIPS | kOnly, nullptr, 0) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "a.bmp p.jpg r.dng ");

  // Marked: only the paths given.
  const std::string kept = utf8(dir + L"\\r.dng");
  const char* kept_paths[] = {kept.c_str()};
  REQUIRE(mv_folder_set_kind_filter(session.handle, MV_FOLDER_HIDE_UNMARKED, kept_paths, 1) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "r.dng ");

  // Nothing passes: the stop on screen stays rather than an empty listing.
  REQUIRE(mv_folder_set_kind_filter(session.handle,
                                    MV_FOLDER_HIDE_STILLS | MV_FOLDER_HIDE_RAW | MV_FOLDER_HIDE_CLIPS,
                                    nullptr, 0) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "r.dng ");

  REQUIRE(mv_folder_set_kind_filter(session.handle, 0, nullptr, 0) == MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_CHANGED, &c));
  CHECK(names(session.handle) == "a.bmp p.jpg r.dng v.mp4 ");
  CHECK(current(session.handle) == "r.dng");
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

// 0.20, stacked on #206 (issue #207): the cull filters. Ratings and labels come
// from the files' XMP sidecars, read on a worker; a filter's own relist waits
// for them, so it lands once, on the right stops. Choosing one again
// re-applies it, after the host names a file it rewrote.
TEST_CASE("mv_folder_set_kind_filter filters on rating and colour label", "[abi][folder][filter][cull]") {
  const auto dir = temp_dir();
  for (const wchar_t* name : {L"a.bmp", L"b.bmp", L"c.bmp"}) write_bmp(dir, name);
  const auto sidecar = [&](const wchar_t* name, const char* attrs) {
    std::ofstream f(dir + L"\\" + name, std::ios::binary | std::ios::trunc);
    REQUIRE(f.good());
    f << "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
         "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"><rdf:Description rdf:about=\"\" "
         "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" "
      << attrs << "/></rdf:RDF></x:xmpmeta>";
  };
  sidecar(L"b.xmp", "xmp:Rating=\"2\" xmp:Label=\"Red\"");
  sidecar(L"c.xmp", "xmp:Rating=\"-1\"");
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  const auto names = [](mv_session_t s) {
    std::string out;
    uint32_t n = 0;
    REQUIRE(mv_folder_count(s, &n) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) out += item_string(s, i, mv_folder_item_name) + " ";
    return out;
  };
  // A sidecar written into the watched folder relists too: wait for the
  // listing rather than for one completion.
  const auto settle = [&](mv_session_t s, const std::string& want) {
    mv_completion c{};
    for (int i = 0; i < 6 && names(s) != want; ++i) (void)wait_kind(s, MV_COMPLETION_FOLDER_CHANGED, &c);
    return names(s);
  };
  mv_completion c{};
  uint64_t job = 0;
  session_guard session;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\a.bmp").c_str(), &job) ==
          MV_OK);
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));
  CHECK(names(session.handle) == "a.bmp b.bmp c.bmp ");

  const uint32_t red = 1u << MV_FOLDER_LABEL_SHIFT;
  REQUIRE(mv_folder_set_kind_filter(session.handle, red, nullptr, 0) == MV_OK);
  CHECK(settle(session.handle, "b.bmp ") == "b.bmp ");
  uint32_t selected = 0;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  CHECK(item_string(session.handle, selected, mv_folder_item_name) == "b.bmp");

  REQUIRE(mv_folder_set_kind_filter(session.handle, MV_FOLDER_HIDE_REJECTED, nullptr, 0) == MV_OK);
  CHECK(settle(session.handle, "a.bmp b.bmp ") == "a.bmp b.bmp ");

  REQUIRE(mv_folder_set_kind_filter(session.handle, MV_FOLDER_HIDE_UNPICKED, nullptr, 0) == MV_OK);
  CHECK(settle(session.handle, "b.bmp ") == "b.bmp ");

  // c.bmp is relabelled (as the writer would, in its sidecar): the host names
  // it, and Red chosen again shows it.
  sidecar(L"c.xmp", "xmp:Rating=\"-1\" xmp:Label=\"red\"");
  REQUIRE(mv_folder_note_metadata_written(session.handle, utf8(dir + L"\\c.bmp").c_str()) == MV_OK);
  REQUIRE(mv_folder_set_kind_filter(session.handle, red, nullptr, 0) == MV_OK);
  CHECK(settle(session.handle, "b.bmp c.bmp ") == "b.bmp c.bmp ");

  REQUIRE(mv_folder_set_kind_filter(session.handle, 0, nullptr, 0) == MV_OK);
  CHECK(settle(session.handle, "a.bmp b.bmp c.bmp ") == "a.bmp b.bmp c.bmp ");
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("mv_list_subdirectories lists visible folders only, sorted", "[abi][folder][tree]") {
  const auto dir = temp_dir();
  REQUIRE(::CreateDirectoryW((dir + L"\\beta").c_str(), nullptr));
  REQUIRE(::CreateDirectoryW((dir + L"\\Alpha").c_str(), nullptr));
  REQUIRE(::CreateDirectoryW((dir + L"\\.git").c_str(), nullptr));
  REQUIRE(::CreateDirectoryW((dir + L"\\hidden").c_str(), nullptr));
  REQUIRE(::SetFileAttributesW((dir + L"\\hidden").c_str(), FILE_ATTRIBUTE_HIDDEN));
  write_bmp(dir, L"not-a-folder.bmp");

  char buf[1024]{};
  uint32_t bytes = 0;
  REQUIRE(mv_list_subdirectories(utf8(dir).c_str(), buf, sizeof(buf), &bytes) == MV_OK);
  const std::string got(buf);
  const std::string root = utf8(dir);
  CHECK(got == "Alpha\t" + root + "\\Alpha\n" + "beta\t" + root + "\\beta\n");
  CHECK(bytes == got.size() + 1);

  // A directory that is not there is an I/O error, not an empty tree.
  CHECK(mv_list_subdirectories((root + "\\nope").c_str(), buf, sizeof(buf), &bytes) == MV_ERR_IO);
}

// PR 9: sort by EXIF date taken through the session. The files are named and
// stamped so that name order, mtime order and date-taken order are all different:
// if the date path were not used, the listing would stay in mtime order.
namespace {

std::vector<std::uint8_t> jpeg_taken_at(const char* stamp) {
  const std::vector<std::uint8_t> rgb(16 * 16 * 3, 128);
  auto jpeg = fixtures::jpeg_rgb(16, 16, rgb.data());
  auto image = Exiv2::ImageFactory::open(jpeg.data(), jpeg.size());
  Exiv2::ExifData exif;
  exif["Exif.Photo.DateTimeOriginal"] = stamp;
  image->setExifData(exif);
  image->writeMetadata();
  Exiv2::BasicIo& io = image->io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

void write_taken(const std::wstring& dir, const wchar_t* name, const char* stamp, std::int64_t mtime) {
  const auto bytes = jpeg_taken_at(stamp);
  const std::wstring path = dir + L"\\" + name;
  {
    std::ofstream f(path, std::ios::binary);
    REQUIRE(f.good());
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  // FILETIME is 100 ns ticks since 1601; `mtime` is seconds after the Unix epoch.
  const std::uint64_t ticks = (static_cast<std::uint64_t>(mtime) + 11644473600ull) * 10000000ull;
  FILETIME ft{static_cast<DWORD>(ticks & 0xFFFFFFFFu), static_cast<DWORD>(ticks >> 32)};
  HANDLE h = ::CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(h != INVALID_HANDLE_VALUE);
  REQUIRE(::SetFileTime(h, nullptr, nullptr, &ft));
  ::CloseHandle(h);
}

}  // namespace

TEST_CASE("mv_folder_set_sort by date taken orders by EXIF, not by name or mtime",
          "[abi][folder][sort][datetaken]") {
  const auto dir = temp_dir();
  // name a < b < c;  mtime a < b < c;  taken:  b (May 1) < c (May 2) < a (May 3)
  write_taken(dir, L"a.jpg", "2024:05:03 09:00:00", 1'700'000'100);
  write_taken(dir, L"b.jpg", "2024:05:01 09:00:00", 1'700'000'200);
  write_taken(dir, L"c.jpg", "2024:05:02 09:00:00", 1'700'000'300);
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));

  session_guard session;
  uint64_t job = 0;
  REQUIRE(mv_folder_open(session.handle, utf8(dir).c_str(), utf8(dir + L"\\a.jpg").c_str(), &job) ==
          MV_OK);
  mv_completion c{};
  REQUIRE(wait_kind(session.handle, MV_COMPLETION_FOLDER_READY, &c));

  const auto names = [&] {
    std::string out;
    uint32_t n = 0;
    REQUIRE(mv_folder_count(session.handle, &n) == MV_OK);
    for (uint32_t i = 0; i < n; ++i) out += item_string(session.handle, i, mv_folder_item_name) + " ";
    return out;
  };
  // The stamps are read on a background job and the listing re-sorts when they
  // land, so the final order is polled for; the first apply is the mtime fallback.
  const auto settles_to = [&](const std::string& want) {
    for (int i = 0; i < 80; ++i) {
      if (names() == want) return true;
      std::this_thread::sleep_for(100ms);
    }
    return false;
  };

  CHECK(names() == "a.jpg b.jpg c.jpg ");  // name order to begin with
  REQUIRE(mv_folder_set_sort(session.handle, 4) == MV_OK);  // date taken, ascending
  CHECK(settles_to("b.jpg c.jpg a.jpg "));
  uint32_t selected = 99;
  REQUIRE(mv_folder_selected(session.handle, &selected) == MV_OK);
  CHECK(selected == 2);  // a.jpg was open, and it is now last

  REQUIRE(mv_folder_set_sort(session.handle, 4 | 8) == MV_OK);  // date taken, descending
  CHECK(settles_to("a.jpg c.jpg b.jpg "));

  // The other keys still work after date taken has filled the stamps.
  REQUIRE(mv_folder_set_sort(session.handle, 1) == MV_OK);  // modified, ascending
  CHECK(settles_to("a.jpg b.jpg c.jpg "));

  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

namespace {

// A folder of `count` copies of one noisy JPEG, named p0000.jpg on: every copy
// is its own thumbnail (the cache key is the path), and each costs a real decode.
std::wstring thumb_folder(std::uint32_t count, std::uint32_t w, std::uint32_t h) {
  const auto dir = temp_dir();
  std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * h * 3);
  std::uint32_t seed = 12345;
  for (auto& b : rgb) {
    seed = seed * 1664525u + 1013904223u;
    b = static_cast<std::uint8_t>(seed >> 24);
  }
  const auto bytes = fixtures::jpeg_rgb(w, h, rgb.data());
  const std::wstring original = dir + L"\\p0000.jpg";
  for (std::uint32_t i = 0; i < count; ++i) {
    wchar_t name[32]{};
    std::swprintf(name, 32, L"\\p%04u.jpg", i);
    // Hard links where the volume has them: a big folder for one file's bytes.
    if (i > 0 && ::CreateHardLinkW((dir + name).c_str(), original.c_str(), nullptr)) continue;
    std::ofstream f(dir + name, std::ios::binary);
    REQUIRE(f.good());
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  REQUIRE(::CreateDirectoryW((dir + L"\\thumbs").c_str(), nullptr));
  mv::io::set_thumb_cache_dir_override(utf8(dir + L"\\thumbs"));
  return dir;
}

struct thumb_run {
  std::vector<std::int64_t> order;        // THUMB_READY indices, as they landed
  std::chrono::milliseconds first_visible{-1};
  std::chrono::milliseconds all_visible{-1};
};

// Opens `dir` on item `open_on`, and at FOLDER_READY reports [first, first +
// count) on screen when `report` (the chrome's mv_folder_thumbs_visible), then
// waits until those tiles have their thumbnails. Times are from the open.
thumb_run open_scrolled(mv_session_t s, const std::wstring& dir, std::uint32_t open_on,
                        std::uint32_t first, std::uint32_t count, bool report) {
  wchar_t name[32]{};
  std::swprintf(name, 32, L"\\p%04u.jpg", open_on);
  thumb_run run;
  const auto start = std::chrono::steady_clock::now();
  uint64_t job = 0;
  REQUIRE(mv_folder_open(s, utf8(dir).c_str(), utf8(dir + name).c_str(), &job) == MV_OK);
  HANDLE wait = static_cast<HANDLE>(mv_completion_wait_handle(s));
  const auto deadline = start + 120s;
  std::uint32_t visible_done = 0;
  mv_completion buf[64]{};
  while (visible_done < count && std::chrono::steady_clock::now() < deadline) {
    if (::WaitForSingleObject(wait, 50) != WAIT_OBJECT_0) continue;
    const uint32_t n = mv_completion_drain(s, buf, 64);
    for (uint32_t i = 0; i < n; ++i) {
      if (buf[i].kind == MV_COMPLETION_FOLDER_READY && report) {
        REQUIRE(mv_folder_thumbs_visible(s, first, count) == MV_OK);
      }
      if (buf[i].kind != MV_COMPLETION_THUMB_READY || buf[i].status != MV_OK) continue;
      run.order.push_back(buf[i].payload);
      if (buf[i].payload >= first && buf[i].payload < first + count) {
        const auto at = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (visible_done++ == 0) run.first_visible = at;
        if (visible_done == count) run.all_visible = at;
      }
    }
  }
  return run;
}

}  // namespace

TEST_CASE("the tiles on screen get their thumbnails before the folder's backlog",
          "[abi][folder][thumbs]") {
  // docs/design/04 "Thumbnails / filmstrip": opening a folder queues a
  // thumbnail per file in folder order; the tiles the chrome reports on screen
  // jump that queue. Two workers leave one for the background lane, so the
  // order is the queue's.
  const auto dir = thumb_folder(120, 640, 480);
  session_guard session(2);
  const thumb_run run = open_scrolled(session.handle, dir, 100, 98, 5, true);
  REQUIRE(run.all_visible.count() >= 0);

  // Each of the five landed before the backlog got anywhere near them: well
  // inside the first 30 thumbnails, where folder order would have put them
  // after 98 others.
  std::size_t last_visible = 0;
  for (std::size_t i = 0; i < run.order.size(); ++i) {
    if (run.order[i] >= 98 && run.order[i] < 103) last_visible = i;
  }
  CHECK(last_visible < 30);

  // The backlog's own jobs for those tiles find them made: one THUMB_READY each.
  (void)drain_kinds(session.handle, 300ms);
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

TEST_CASE("a backlog job for a tile already made reports nothing", "[abi][folder][thumbs]") {
  const auto dir = thumb_folder(40, 320, 240);
  session_guard session(2);
  const thumb_run run = open_scrolled(session.handle, dir, 30, 30, 8, true);
  REQUIRE(run.all_visible.count() >= 0);
  // Let the backlog finish, then every index has landed exactly once.
  std::vector<std::int64_t> order = run.order;
  HANDLE wait = static_cast<HANDLE>(mv_completion_wait_handle(session.handle));
  mv_completion buf[64]{};
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (order.size() < 40 && std::chrono::steady_clock::now() < deadline) {
    if (::WaitForSingleObject(wait, 50) != WAIT_OBJECT_0) continue;
    const uint32_t n = mv_completion_drain(session.handle, buf, 64);
    for (uint32_t i = 0; i < n; ++i) {
      if (buf[i].kind == MV_COMPLETION_THUMB_READY && buf[i].status == MV_OK) order.push_back(buf[i].payload);
    }
  }
  (void)drain_kinds(session.handle, 300ms);
  std::sort(order.begin(), order.end());
  CHECK(order.size() == 40);
  CHECK(std::adjacent_find(order.begin(), order.end()) == order.end());
  REQUIRE(mv_folder_close(session.handle) == MV_OK);
  mv::io::set_thumb_cache_dir_override({});
}

// Not run by default: the before/after numbers for docs/design/04. A camera
// dump's size and shape: 1500 12-megapixel JPEGs, opened on the middle one
// with a gallery's worth (40 tiles) on screen around it. "Before" does not
// report the tiles, which is what the old mv_folder_thumbs_visible amounted
// to (it queued them again behind the backlog).
TEST_CASE("bench: time to the first on-screen thumbnail in a big folder", "[.][bench][thumbs]") {
  const std::uint32_t files = 1500;
  const std::uint32_t mid = files / 2;
  for (const bool report : {false, true}) {
    const auto dir = thumb_folder(files, 4000, 3000);
    session_guard session(0);
    const thumb_run run = open_scrolled(session.handle, dir, mid, mid - 20, 40, report);
    std::printf("%s: first on-screen tile %lld ms, all 40 %lld ms (%zu thumbnails landed)\n",
                report ? "after " : "before", static_cast<long long>(run.first_visible.count()),
                static_cast<long long>(run.all_visible.count()), run.order.size());
    REQUIRE(mv_folder_close(session.handle) == MV_OK);
    mv::io::set_thumb_cache_dir_override({});
  }
}
