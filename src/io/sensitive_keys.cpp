// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "io/sensitive_keys.h"

#include <algorithm>
#include <cstring>
#include <random>

#include "io/content_hash.h"
#include "io/replace.h"

namespace mv::io::sensitive_keys {
namespace {

// The keys file: a 24-byte header, then the keys, sorted.
//   0  "MVSK"
//   4  version (1)
//   5  kind
//   6  two zero bytes
//   8  the salt's check (8 bytes): which salt the keys were made with
//   16 the count, little-endian u32
//   20 four zero bytes
constexpr std::uint8_t kMagic[4] = {'M', 'V', 'S', 'K'};
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeader = 24;

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::array<std::uint8_t, 8> salt_check(const salt& s) {
  std::vector<std::uint8_t> m(s.begin(), s.end());
  static constexpr char kTag[] = "mvsk-salt-check";
  m.insert(m.end(), kTag, kTag + sizeof(kTag) - 1);
  const content_hash h = hash_bytes(m);
  std::array<std::uint8_t, 8> out{};
  std::memcpy(out.data(), h.bytes.data(), out.size());
  return out;
}

// A small file, read whole (a key file, a salt). not_found when it is not there.
result<std::vector<std::uint8_t>> read_small(const std::string& path, std::uint64_t cap) {
  MV_TRY(file_stat st, stat_path(path));
  if (st.is_directory || st.size > cap) return err(status::corrupt);
  file_reader r;
  MV_TRY_VOID(r.open(path, read_mode::sequential));
  std::vector<std::uint8_t> out(static_cast<std::size_t>(r.size()));
  std::size_t got = 0;
  while (got < out.size()) {
    MV_TRY(std::size_t n, r.read(std::span<std::uint8_t>(out).subspan(got)));
    if (n == 0) break;
    got += n;
  }
  out.resize(got);
  return out;
}

// Writes `bytes` at `path` in one step, replacing what is there.
expected put_file(const std::string& path, std::span<const std::uint8_t> bytes) {
  auto st = stat_path(path);
  if (st) return replace_atomic(path, bytes);
  if (st.error() != status::not_found) return err(st.error());
  return write_new_atomic(path, bytes);
}

}  // namespace

key content_key(const salt& s, std::uint64_t size, std::span<const std::uint8_t> head,
                std::span<const std::uint8_t> tail) {
  std::vector<std::uint8_t> m;
  m.reserve(s.size() + 16 + head.size() + tail.size());
  m.insert(m.end(), s.begin(), s.end());
  static constexpr char kTag[] = "mvsk-content1";
  m.insert(m.end(), kTag, kTag + sizeof(kTag) - 1);
  put_u64(m, size);
  m.insert(m.end(), head.begin(), head.end());
  m.insert(m.end(), tail.begin(), tail.end());
  return hash_bytes(m).bytes;
}

key file_key(const salt& s, const file_id& id, std::int64_t mtime_ns, std::uint64_t size) {
  std::vector<std::uint8_t> m(s.begin(), s.end());
  static constexpr char kTag[] = "mvsk-file1";
  m.insert(m.end(), kTag, kTag + sizeof(kTag) - 1);
  put_u64(m, id.volume);
  put_u64(m, id.high);
  put_u64(m, id.low);
  put_u64(m, static_cast<std::uint64_t>(mtime_ns));
  put_u64(m, size);
  return hash_bytes(m).bytes;
}

result<key> key_of_file(const salt& s, std::string_view path, kind k) {
  if (k == kind::file) {
    MV_TRY(file_id id, identify(path));
    MV_TRY(file_stat st, stat_path(path));
    if (st.is_directory) return err(status::io);
    return file_key(s, id, st.mtime_ns, st.size);
  }
  file_reader r;
  MV_TRY_VOID(r.open(path, read_mode::sequential));
  const std::uint64_t size = r.size();
  const std::size_t edge = static_cast<std::size_t>(std::min<std::uint64_t>(size, kEdgeBytes));
  std::vector<std::uint8_t> head(edge);
  std::vector<std::uint8_t> tail(edge);
  MV_TRY(std::size_t h, r.read_at(0, head));
  MV_TRY(std::size_t t, r.read_at(size - edge, tail));
  if (h != edge || t != edge) return err(status::io);
  return content_key(s, size, head, tail);
}

result<salt> load_salt(std::string_view dir) {
  MV_TRY(std::vector<std::uint8_t> bytes, read_small(join_path(dir, kSaltName), 64));
  salt out{};
  if (bytes.size() != out.size()) return err(status::corrupt);
  std::memcpy(out.data(), bytes.data(), out.size());
  return out;
}

result<salt> load_or_make_salt(std::string_view dir) {
  auto have = load_salt(dir);
  if (have || have.error() != status::not_found) return have;
  MV_TRY_VOID(make_directories(dir));
  salt s{};
  std::random_device rd;  // the OS's generator (BCryptGenRandom, arc4random, getrandom)
  for (std::size_t i = 0; i < s.size(); i += 4) {
    const std::uint32_t v = rd();
    std::memcpy(s.data() + i, &v, 4);
  }
  if (auto w = write_new_atomic(join_path(dir, kSaltName), s); !w) {
    // Another writer made one first: use theirs.
    return load_salt(dir);
  }
  return s;
}

expected write_keys(std::string_view dir, const salt& s, kind k, std::vector<key> keys) {
  std::sort(keys.begin(), keys.end());
  keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
  if (keys.size() > kMaxKeys) keys.resize(kMaxKeys);
  std::vector<std::uint8_t> out;
  out.reserve(kHeader + keys.size() * sizeof(key));
  out.insert(out.end(), kMagic, kMagic + 4);
  out.push_back(kVersion);
  out.push_back(static_cast<std::uint8_t>(k));
  out.push_back(0);
  out.push_back(0);
  const auto check = salt_check(s);
  out.insert(out.end(), check.begin(), check.end());
  const auto n = static_cast<std::uint32_t>(keys.size());
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
  out.insert(out.end(), 4, 0);
  for (const key& x : keys) out.insert(out.end(), x.begin(), x.end());
  MV_TRY_VOID(make_directories(dir));
  return put_file(join_path(dir, kKeysName), out);
}

expected remove_keys(std::string_view dir) {
  auto r = remove_file(join_path(dir, kKeysName));
  if (!r && r.error() == status::not_found) return {};
  return r;
}

result<key_set> key_set::load(std::string_view dir) {
  MV_TRY(std::vector<std::uint8_t> bytes,
         read_small(join_path(dir, kKeysName), kHeader + std::uint64_t{kMaxKeys} * sizeof(key)));
  MV_TRY(salt s, load_salt(dir));
  if (bytes.size() < kHeader || std::memcmp(bytes.data(), kMagic, 4) != 0 || bytes[4] != kVersion) {
    return err(status::corrupt);
  }
  const auto k = static_cast<kind>(bytes[5]);
  if (k != kind::content && k != kind::file) return err(status::corrupt);
  const auto check = salt_check(s);
  if (std::memcmp(bytes.data() + 8, check.data(), check.size()) != 0) return err(status::corrupt);
  std::uint32_t n = 0;
  for (int i = 0; i < 4; ++i) n |= static_cast<std::uint32_t>(bytes[16 + i]) << (8 * i);
  if (n > kMaxKeys || bytes.size() != kHeader + std::size_t{n} * sizeof(key)) return err(status::corrupt);
  key_set out;
  out.kind_ = k;
  out.salt_ = s;
  out.keys_.resize(n);
  for (std::uint32_t i = 0; i < n; ++i) {
    std::memcpy(out.keys_[i].data(), bytes.data() + kHeader + std::size_t{i} * sizeof(key), sizeof(key));
  }
  if (!std::is_sorted(out.keys_.begin(), out.keys_.end())) std::sort(out.keys_.begin(), out.keys_.end());
  return out;
}

bool key_set::contains(const key& k) const noexcept {
  return std::binary_search(keys_.begin(), keys_.end(), k);
}

}  // namespace mv::io::sensitive_keys
