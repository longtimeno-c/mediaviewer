// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cwchar>
#include <fstream>
#include <string>

#include "fixtures.h"
#include "io/dir.h"
#include "io/pairing.h"

namespace {

// See the note in test_folder.cpp: GetTempFileNameW's clock-derived names
// collide with the directories these tests leave behind.
std::wstring temp_dir() {
  wchar_t root[MAX_PATH]{};
  REQUIRE(::GetTempPathW(MAX_PATH, root) > 0);
  static std::atomic<unsigned> counter{0};
  // No statement after a FAIL: Debug /W4 /WX reports it unreachable (C4702).
  std::wstring made;
  for (unsigned attempt = 0; made.empty() && attempt < 512; ++attempt) {
    wchar_t path[MAX_PATH]{};
    std::swprintf(path, MAX_PATH, L"%smvd%lu_%u", root,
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
  std::wstring path = dir + L"\\" + name;
  std::ofstream f(path, std::ios::binary);
  REQUIRE(f.good());
  f.write(reinterpret_cast<const char*>(bytes.data()),
          static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

TEST_CASE("list_still_files returns sorted jpeg/png/bmp names") {
  const auto dir = temp_dir();
  write_bmp(dir, L"b.bmp");
  write_bmp(dir, L"a.bmp");
  {
    std::ofstream skip(dir + L"\\notes.txt");
    skip << "no";
  }

  auto listed = mv::io::list_still_files(utf8(dir));
  REQUIRE(listed);
  REQUIRE(listed->size() == 2);
  REQUIRE(listed.value()[0].name_utf8 == "a.bmp");
  REQUIRE(listed.value()[1].name_utf8 == "b.bmp");

  auto is_dir = mv::io::is_directory(utf8(dir));
  REQUIRE(is_dir);
  REQUIRE(is_dir.value());

  auto parent = mv::io::containing_dir(listed.value()[0].path_utf8);
  REQUIRE(parent);
}

TEST_CASE("list_still_files hands back the folder's other files from the same pass", "[io][dir]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"photo.bmp");
  for (const wchar_t* name : {L"Setup.exe", L"b notes.txt", L"README", L"photo.xmp", L"clip.THM",
                              L"IMG_0002.AAE", L"Thumbs.db", L"desktop.ini", L"._photo.bmp"}) {
    std::ofstream f(dir + L"\\" + name, std::ios::binary);
    f << "12345";
  }
  {
    std::ofstream f(dir + L"\\hidden.zip", std::ios::binary);
    f << "x";
  }
  REQUIRE(::SetFileAttributesW((dir + L"\\hidden.zip").c_str(), FILE_ATTRIBUTE_HIDDEN));
  REQUIRE(::CreateDirectoryW((dir + L"\\folder.txt").c_str(), nullptr));

  std::vector<mv::io::dir_entry> other;
  auto listed = mv::io::list_still_files(utf8(dir), &other);
  REQUIRE(listed);
  REQUIRE(listed->size() == 1);
  CHECK(listed.value()[0].name_utf8 == "photo.bmp");
  // Not media, not folders, not junk, not a photo's sidecar; sorted by name.
  REQUIRE(other.size() == 3);
  CHECK(other[0].name_utf8 == "b notes.txt");
  CHECK(other[1].name_utf8 == "README");
  CHECK(other[2].name_utf8 == "Setup.exe");
  CHECK(other[2].path_utf8 == utf8(dir + L"\\Setup.exe"));
  CHECK(other[2].size == 5);
  CHECK(other[2].mtime_unix > 0);

  // Without the out-parameter the listing is the media alone, as before.
  auto media_only = mv::io::list_still_files(utf8(dir));
  REQUIRE(media_only);
  CHECK(media_only->size() == 1);
}

TEST_CASE("a folder tile says it holds other files", "[io][dir]") {
  const auto dir = temp_dir();
  REQUIRE(::CreateDirectoryW((dir + L"\\Setup").c_str(), nullptr));
  {
    std::ofstream f(dir + L"\\Setup\\installer.exe", std::ios::binary);
    f << "x";
  }
  REQUIRE(::CreateDirectoryW((dir + L"\\Empty").c_str(), nullptr));

  auto setup = mv::io::summarize_dir(utf8(dir + L"\\Setup"));
  REQUIRE(setup);
  CHECK(setup->has_other_files);
  CHECK(setup->media_count == 0);
  CHECK_FALSE(setup->has_cover);

  auto empty = mv::io::summarize_dir(utf8(dir + L"\\Empty"));
  REQUIRE(empty);
  CHECK_FALSE(empty->has_other_files);
}

TEST_CASE("companion files are never listed (docs/design/04)", "[io][dir][pairing]") {
  const auto dir = temp_dir();
  write_bmp(dir, L"DSC_0001.JPG");
  write_bmp(dir, L"DSC_0001.NEF");  // decode not needed to list or pair
  for (const wchar_t* junk : {L"DSC_0001.xmp", L"DSC_0001.THM", L"IMG_0002.AAE", L"DSC_0001.WAV",
                              L"Thumbs.db", L"desktop.ini", L".DS_Store", L"._DSC_0001.JPG"}) {
    std::ofstream f(dir + L"\\" + junk, std::ios::binary);
    f << "x";
  }
  write_bmp(dir, L"hidden.jpg");
  REQUIRE(::SetFileAttributesW((dir + L"\\hidden.jpg").c_str(), FILE_ATTRIBUTE_HIDDEN));
  write_bmp(dir, L"system.jpg");
  REQUIRE(::SetFileAttributesW((dir + L"\\system.jpg").c_str(), FILE_ATTRIBUTE_SYSTEM));

  auto listed = mv::io::list_still_files(utf8(dir));
  REQUIRE(listed);
  REQUIRE(listed->size() == 2);
  REQUIRE(listed.value()[0].name_utf8 == "DSC_0001.JPG");
  REQUIRE(listed.value()[1].name_utf8 == "DSC_0001.NEF");

  const auto stops = mv::io::pair_listing(std::move(listed).value());
  REQUIRE(stops.size() == 1);
  REQUIRE(stops[0].kind == mv::io::pair_kind::raw_jpeg);
}
