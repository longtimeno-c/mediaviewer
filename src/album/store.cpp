// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "album/store.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>

#include "core/json.h"
#include "io/content_hash.h"
#include "io/file.h"
#include "io/replace.h"

namespace mv::album {

namespace {

std::filesystem::path fs_path(const std::string& utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

void le64(std::uint64_t v, std::uint8_t out[8]) {
  for (int i = 0; i < 8; ++i) out[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

}  // namespace

std::string fingerprint_bytes(std::uint64_t size, std::span<const std::uint8_t> head,
                              std::span<const std::uint8_t> tail) {
  io::hasher h;
  std::uint8_t n[8];
  le64(size, n);
  h.update({n, 8});
  h.update(head.first(std::min(head.size(), kPrintSpan)));
  h.update(tail.last(std::min(tail.size(), kPrintSpan)));
  return h.finish().hex();
}

std::string fingerprint_file(const std::string& utf8_path) {
  std::ifstream in(fs_path(utf8_path), std::ios::binary);
  if (!in) return {};
  in.seekg(0, std::ios::end);
  const auto end = in.tellg();
  if (end < 0) return {};
  const auto size = static_cast<std::uint64_t>(end);
  const std::size_t head_n = static_cast<std::size_t>(std::min<std::uint64_t>(size, kPrintSpan));
  std::vector<std::uint8_t> head(head_n), tail;
  in.seekg(0);
  if (head_n && !in.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head_n))) return {};
  if (size > kPrintSpan) {
    // The tail may overlap the head for a file under 128 KiB: the same bytes count twice, which
    // is fine as long as every reader does it the same way.
    const std::size_t tail_n = static_cast<std::size_t>(std::min<std::uint64_t>(size, kPrintSpan));
    tail.resize(tail_n);
    in.seekg(static_cast<std::streamoff>(size - tail_n));
    if (!in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tail_n))) return {};
  }
  return fingerprint_bytes(size, head, tail);
}

std::string random_hex(std::size_t digits) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::random_device rd;
  std::string out;
  out.reserve(digits);
  std::uint32_t pool = 0;
  int left = 0;
  for (std::size_t i = 0; i < digits; ++i) {
    if (left == 0) {
      pool = rd();
      left = 8;
    }
    out.push_back(kHex[pool & 0xF]);
    pool >>= 4;
    --left;
  }
  return out;
}

store::store(std::string file_utf8) : file_(std::move(file_utf8)) {}

expected store::load() {
  std::lock_guard lock(m_);
  std::error_code ec;
  if (!std::filesystem::exists(fs_path(file_), ec)) {
    s_ = {};
    clock_ = clock(random_hex(16));
    read_only_ = false;
    ++gen_;
    return {};
  }
  auto bytes = io::read_all(file_);
  if (!bytes) {
    read_only_ = true;
    return err(status::io);
  }
  const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  auto st = decode(text);
  const auto doc = json::parse(text, 8);
  const std::string* dev = doc ? doc->str("device") : nullptr;
  if (!st || !dev || dev->size() != 16) {
    read_only_ = true;
    return err(status::corrupt);
  }
  s_ = std::move(*st);
  clock_ = clock(*dev);
  clock_.observe(newest(s_));
  sent_ = {};
  if (const json::value* v = doc->find("sent"); v && v->k == json::kind::array && v->a.size() == 3 &&
                                                 v->a[0].is_integer && v->a[1].is_integer &&
                                                 v->a[2].k == json::kind::string) {
    sent_ = {v->a[0].i, static_cast<std::uint32_t>(v->a[1].i), v->a[2].s};
  }
  read_only_ = false;
  ++gen_;
  return {};
}

bool store::read_only() const {
  std::lock_guard lock(m_);
  return read_only_;
}

expected store::save_locked() {
  // The state's own encoding, with the device and `sent` spliced in front of "albums".
  std::string body = encode(s_);
  json::writer head;
  head.begin_object().key("format").integer(kFormat).key("device").string(clock_.device());
  head.key("sent").begin_array().integer(sent_.ms).integer(sent_.n).string(sent_.dev).end_array();
  head.end_object();
  std::string prefix = head.take();
  prefix.pop_back();  // drop '}'
  const std::string lead = "{\"format\":" + std::to_string(kFormat);
  if (body.compare(0, lead.size(), lead) != 0) return err(status::internal);
  const std::string text = prefix + body.substr(lead.size());
  std::error_code ec;
  const auto path = fs_path(file_);
  std::filesystem::create_directories(path.parent_path(), ec);
  const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  if (std::filesystem::exists(path, ec)) return io::replace_atomic(file_, bytes);
  return io::write_new_atomic(file_, bytes);
}

expected store::edit(std::int64_t now_ms, const std::function<bool(editor&)>& fn) {
  std::lock_guard lock(m_);
  if (read_only_) return err(status::permission_denied);
  const state before = s_;
  const clock clock_before = clock_;
  editor e{s_, clock_, now_ms, random_hex};
  if (!fn(e)) {
    s_ = before;
    clock_ = clock_before;
    return err(status::invalid_arg);
  }
  if (auto r = save_locked(); !r) {
    s_ = before;
    clock_ = clock_before;
    return r;
  }
  ++gen_;
  return {};
}

result<merge_report> store::merge_in(const state& other) {
  std::lock_guard lock(m_);
  if (read_only_) return err(status::permission_denied);
  const state before = s_;
  merge_report rep = merge(s_, other);
  clock_.observe(newest(other));
  if (!rep.changed.empty()) {
    if (auto r = save_locked(); !r) {
      s_ = before;
      return err(r.error());
    }
    ++gen_;
  }
  return rep;
}

void store::read(const std::function<void(const state&)>& fn) const {
  std::lock_guard lock(m_);
  fn(s_);
}

expected store::touch(const std::function<bool(state&)>& fn) {
  std::lock_guard lock(m_);
  if (read_only_) return err(status::permission_denied);
  const state before = s_;
  if (!fn(s_)) return {};
  if (auto r = save_locked(); !r) {
    s_ = before;
    return r;
  }
  ++gen_;
  return {};
}

stamp store::sent() const {
  std::lock_guard lock(m_);
  return sent_;
}

expected store::set_sent(const stamp& s) {
  std::lock_guard lock(m_);
  if (read_only_) return err(status::permission_denied);
  sent_ = s;
  return save_locked();
}

std::uint64_t store::generation() const {
  std::lock_guard lock(m_);
  return gen_;
}

}  // namespace mv::album
