// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "catalogue/packed.h"

#include <zlib.h>

#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

namespace mv::ai::catalog {

namespace fs = std::filesystem;

namespace {

fs::path fs_path(const std::string& utf8) {
  return fs::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

constexpr std::size_t kBlock = 1 << 20;

}  // namespace

result<bool> pack_file(const std::string& from, const std::string& to) {
  std::error_code ec;
  const auto total = fs::file_size(fs_path(from), ec);
  if (ec) return err(status::io);
  std::ifstream in(fs_path(from), std::ios::binary);
  std::ofstream out(fs_path(to), std::ios::binary | std::ios::trunc);
  if (!in || !out) return err(status::io);
  const auto drop = [&] {
    out.close();
    std::error_code e2;
    fs::remove(fs_path(to), e2);
  };
  z_stream z{};
  if (deflateInit(&z, Z_DEFAULT_COMPRESSION) != Z_OK) {
    drop();
    return err(status::io);
  }
  std::vector<unsigned char> src(kBlock), dst(kBlock);
  std::uint64_t written = 0;
  const std::uint64_t limit = total - total / 10;
  int flush = Z_NO_FLUSH;
  bool ok = true;
  bool worth = true;
  do {
    in.read(reinterpret_cast<char*>(src.data()), static_cast<std::streamsize>(src.size()));
    if (in.bad()) {
      ok = false;
      break;
    }
    z.next_in = src.data();
    z.avail_in = static_cast<uInt>(in.gcount());
    flush = in.eof() ? Z_FINISH : Z_NO_FLUSH;
    do {
      z.next_out = dst.data();
      z.avail_out = static_cast<uInt>(dst.size());
      if (deflate(&z, flush) == Z_STREAM_ERROR) {
        ok = false;
        break;
      }
      const std::size_t n = dst.size() - z.avail_out;
      out.write(reinterpret_cast<const char*>(dst.data()), static_cast<std::streamsize>(n));
      written += n;
      if (!out) ok = false;
      if (written > limit) worth = false;  // no need to finish: it saves too little
    } while (ok && worth && z.avail_out == 0);
  } while (ok && worth && flush != Z_FINISH);
  deflateEnd(&z);
  if (!ok || !worth) {
    drop();
    if (!ok) return err(status::io);
    return false;
  }
  out.close();
  if (!out) {
    drop();
    return err(status::io);
  }
  return true;
}

expected unpack_file(const std::string& from, const std::string& to, std::uint64_t size, const std::atomic<bool>* stop) {
  std::ifstream in(fs_path(from), std::ios::binary);
  std::ofstream out(fs_path(to), std::ios::binary | std::ios::trunc);
  if (!in || !out) return err(status::io);
  z_stream z{};
  if (inflateInit(&z) != Z_OK) return err(status::io);
  std::vector<unsigned char> src(kBlock), dst(kBlock);
  std::uint64_t made = 0;
  int rc = Z_OK;
  status failed = status::ok;
  while (rc != Z_STREAM_END && failed == status::ok) {
    if (stop && stop->load()) {
      failed = status::cancelled;
      break;
    }
    in.read(reinterpret_cast<char*>(src.data()), static_cast<std::streamsize>(src.size()));
    if (in.bad()) {
      failed = status::io;
      break;
    }
    if (in.gcount() == 0) {
      failed = status::corrupt;  // the stream stops short
      break;
    }
    z.next_in = src.data();
    z.avail_in = static_cast<uInt>(in.gcount());
    while (z.avail_in > 0 && rc != Z_STREAM_END) {
      z.next_out = dst.data();
      z.avail_out = static_cast<uInt>(dst.size());
      rc = inflate(&z, Z_NO_FLUSH);
      if (rc != Z_OK && rc != Z_STREAM_END) {
        failed = rc == Z_MEM_ERROR ? status::io : status::corrupt;
        break;
      }
      const std::size_t n = dst.size() - z.avail_out;
      if (n > size - made) {
        failed = status::corrupt;  // more than the manifest says
        break;
      }
      out.write(reinterpret_cast<const char*>(dst.data()), static_cast<std::streamsize>(n));
      if (!out) {
        failed = status::io;
        break;
      }
      made += n;
    }
    // One stream and nothing after it.
    if (rc == Z_STREAM_END && failed == status::ok && (z.avail_in > 0 || in.peek() != std::ifstream::traits_type::eof())) {
      failed = status::corrupt;
    }
  }
  inflateEnd(&z);
  if (failed != status::ok) return err(failed);
  if (made != size) return err(status::corrupt);
  out.close();
  if (!out) return err(status::io);
  return {};
}

}  // namespace mv::ai::catalog
