// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A generation file's compressed copy (catalogue/packed.h): what the publisher writes, and what a
// phone inflates. The phone's sync over it is test_mobile_link.cpp's.

#include <catch2/catch_test_macros.hpp>

#include <sodium.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "catalogue/packed.h"

namespace cat = mv::ai::catalog;
namespace fs = std::filesystem;

namespace {

struct temp_dir {
  fs::path p;
  temp_dir() {
    p = fs::temp_directory_path() / ("mv_packed_" + std::to_string(randombytes_random()));
    fs::create_directories(p);
  }
  ~temp_dir() {
    std::error_code ec;
    fs::remove_all(p, ec);
  }
  [[nodiscard]] std::string at(const char* name) const { return (p / name).string(); }
};

void put(const std::string& path, const std::string& bytes) {
  std::ofstream f(fs::path(path), std::ios::binary | std::ios::trunc);
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string get(const std::string& path) {
  std::ifstream f(fs::path(path), std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// A database's shape: text rows and runs of zeros, over more than one 1 MB block.
std::string compressible() {
  std::string s;
  for (int i = 0; s.size() < 3 * 1024 * 1024; ++i) {
    s += "/root-uuid/2024/IMG_" + std::to_string(i) + ".JPG|";
    if (i % 7 == 0) s.append(300, '\0');
  }
  return s;
}

std::string random_bytes(std::size_t n) {
  std::string s(n, '\0');
  randombytes_buf(s.data(), s.size());
  return s;
}

}  // namespace

TEST_CASE("packed: a compressible file's copy inflates to the same bytes", "[catalogue][packed]") {
  REQUIRE(sodium_init() >= 0);
  temp_dir d;
  const std::string text = compressible();
  put(d.at("catalog.db"), text);
  auto made = cat::pack_file(d.at("catalog.db"), d.at("catalog.db.z"));
  REQUIRE(made);
  REQUIRE(*made);
  CHECK(fs::file_size(d.p / "catalog.db.z") < text.size() / 4);
  REQUIRE(cat::unpack_file(d.at("catalog.db.z"), d.at("out"), text.size()));
  CHECK(get(d.at("out")) == text);
}

TEST_CASE("packed: a file that hardly shrinks gets no copy", "[catalogue][packed]") {
  REQUIRE(sodium_init() >= 0);
  temp_dir d;
  put(d.at("labels.f32"), random_bytes(512 * 1024));
  auto made = cat::pack_file(d.at("labels.f32"), d.at("labels.f32.z"));
  REQUIRE(made);
  CHECK_FALSE(*made);
  CHECK_FALSE(fs::exists(d.p / "labels.f32.z"));
}

TEST_CASE("packed: a copy that is not one whole stream of the stated size is refused", "[catalogue][packed]") {
  REQUIRE(sodium_init() >= 0);
  temp_dir d;
  const std::string text = compressible();
  put(d.at("f"), text);
  REQUIRE(*cat::pack_file(d.at("f"), d.at("f.z")));
  const std::string z = get(d.at("f.z"));

  SECTION("more than the manifest says: refused, and nothing past the size is written") {
    const auto r = cat::unpack_file(d.at("f.z"), d.at("out"), text.size() - 1);
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::corrupt);
    CHECK(fs::file_size(d.p / "out") <= text.size() - 1);
  }
  SECTION("less than the manifest says") {
    const auto r = cat::unpack_file(d.at("f.z"), d.at("out"), text.size() + 1);
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::corrupt);
  }
  SECTION("a stream cut short") {
    put(d.at("cut.z"), z.substr(0, z.size() / 2));
    const auto r = cat::unpack_file(d.at("cut.z"), d.at("out"), text.size());
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::corrupt);
  }
  SECTION("bytes after the stream") {
    put(d.at("tail.z"), z + "x");
    const auto r = cat::unpack_file(d.at("tail.z"), d.at("out"), text.size());
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::corrupt);
  }
  SECTION("not a stream at all") {
    put(d.at("junk.z"), random_bytes(4096));
    const auto r = cat::unpack_file(d.at("junk.z"), d.at("out"), text.size());
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::corrupt);
  }
  SECTION("stopped: cancelled") {
    std::atomic<bool> stop{true};
    const auto r = cat::unpack_file(d.at("f.z"), d.at("out"), text.size(), &stop);
    REQUIRE_FALSE(r);
    CHECK(r.error() == mv::status::cancelled);
  }
}
