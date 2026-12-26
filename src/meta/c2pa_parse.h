// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The bounded CBOR, JUMBF and DER walkers behind the C2PA reader (c2pa.cpp, #290)
// and the C2PA verifier (c2pa_verify.cpp, #605), so both see one structure. Not
// part of the meta API. Every structure is bounded: nesting, items, boxes.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "meta/parse_util.h"

namespace mv::meta::parse::c2pa_detail {

using util::bytes;

inline constexpr int kMaxCborDepth = 24;
inline constexpr std::size_t kMaxCborItems = 20000;
inline constexpr std::size_t kMaxManifests = 64;
inline constexpr std::size_t kMaxBoxes = 512;
// A key or label as part of a flattened path. Each leaf copies its whole path, so
// an uncapped multi-megabyte key over 1 500 leaves cost seconds; nothing real is
// near this.
inline constexpr std::size_t kMaxKeyChars = 128;

// ---- CBOR ---------------------------------------------------------------------

struct cbor {
  enum class type : std::uint8_t { uint, nint, bytes, text, array, map, tag, simple, real, invalid };
  type t = type::invalid;
  std::uint64_t u = 0;    // uint / nint argument, tag number, simple value
  double f = 0;
  std::string_view s;     // bytes / text, a view into the decoded buffer
  std::vector<cbor> items;  // array elements; map keys and values interleaved; a tag's one value

  [[nodiscard]] const cbor* get(std::string_view key) const noexcept {
    if (t != type::map) return nullptr;
    for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
      if (items[i].t == type::text && items[i].s == key) return &items[i + 1];
    }
    return nullptr;
  }
  [[nodiscard]] const cbor* get(std::int64_t key) const noexcept {
    if (t != type::map) return nullptr;
    for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
      const cbor& k = items[i];
      if ((k.t == type::uint && key >= 0 && k.u == static_cast<std::uint64_t>(key)) ||
          (k.t == type::nint && key < 0 && k.u == static_cast<std::uint64_t>(-1 - key))) {
        return &items[i + 1];
      }
    }
    return nullptr;
  }
  // Through any tags to the value they wrap.
  [[nodiscard]] const cbor& untagged() const noexcept {
    const cbor* c = this;
    for (int i = 0; i < 8 && c->t == type::tag && !c->items.empty(); ++i) c = &c->items[0];
    return *c;
  }
  [[nodiscard]] std::string_view text() const noexcept {
    const cbor& c = untagged();
    return c.t == type::text ? c.s : std::string_view{};
  }
};

class cbor_decoder {
 public:
  explicit cbor_decoder(bytes b) noexcept : b_(b) {}

  bool decode(cbor& out) { return item(out, 0) && at_ <= b_.size(); }
  [[nodiscard]] std::size_t position() const noexcept { return at_; }

 private:
  bool head(std::uint8_t& major, std::uint8_t& info, std::uint64_t& arg) noexcept {
    if (at_ >= b_.size()) return false;
    const std::uint8_t ib = b_[at_++];
    major = static_cast<std::uint8_t>(ib >> 5);
    info = static_cast<std::uint8_t>(ib & 0x1F);
    if (info < 24) {
      arg = info;
      return true;
    }
    std::size_t n = 0;
    switch (info) {
      case 24: n = 1; break;
      case 25: n = 2; break;
      case 26: n = 4; break;
      case 27: n = 8; break;
      case 31: arg = 0; return true;  // indefinite
      default: return false;
    }
    if (!util::has(b_, at_, n)) return false;
    arg = 0;
    for (std::size_t i = 0; i < n; ++i) arg = (arg << 8) | b_[at_ + i];
    at_ += n;
    return true;
  }

  bool item(cbor& out, int depth) {
    if (depth > kMaxCborDepth || ++count_ > kMaxCborItems) return false;
    std::uint8_t major = 0, info = 0;
    std::uint64_t arg = 0;
    if (!head(major, info, arg)) return false;
    const bool indefinite = info == 31;
    switch (major) {
      case 0: out.t = cbor::type::uint; out.u = arg; return !indefinite;
      case 1: out.t = cbor::type::nint; out.u = arg; return !indefinite;
      case 2:
      case 3: {
        if (indefinite) return false;  // chunked strings: not used by C2PA, refused
        if (arg > b_.size() - std::min(at_, b_.size()) || !util::has(b_, at_, static_cast<std::size_t>(arg))) {
          return false;
        }
        out.t = major == 2 ? cbor::type::bytes : cbor::type::text;
        out.s = std::string_view(reinterpret_cast<const char*>(b_.data() + at_), static_cast<std::size_t>(arg));
        at_ += static_cast<std::size_t>(arg);
        return true;
      }
      case 4:
      case 5: {
        out.t = major == 4 ? cbor::type::array : cbor::type::map;
        const std::uint64_t per = major == 4 ? 1 : 2;
        if (indefinite) {
          for (;;) {
            if (at_ >= b_.size()) return false;
            if (b_[at_] == 0xFF) {
              ++at_;
              return out.t == cbor::type::array || out.items.size() % 2 == 0;
            }
            if (out.items.size() >= kMaxCborItems) return false;
            out.items.emplace_back();
            if (!item(out.items.back(), depth + 1)) return false;
          }
        }
        // Every item takes at least one byte: a count past the bytes left is a lie.
        if (arg > (b_.size() - std::min(at_, b_.size())) || arg * per > kMaxCborItems) return false;
        out.items.reserve(static_cast<std::size_t>(arg * per));
        for (std::uint64_t i = 0; i < arg * per; ++i) {
          out.items.emplace_back();
          if (!item(out.items.back(), depth + 1)) return false;
        }
        return true;
      }
      case 6:
        if (indefinite) return false;
        out.t = cbor::type::tag;
        out.u = arg;
        out.items.emplace_back();
        return item(out.items.back(), depth + 1);
      default: {  // 7: simple values and floats
        if (indefinite) return false;  // a stray break
        if (info == 25) {
          const auto h = static_cast<std::uint16_t>(arg);
          const int e = (h >> 10) & 0x1F, m = h & 0x3FF;
          double v = e == 0 ? std::ldexp(m, -24) : e == 31 ? (m ? 0.0 : 1e300) : std::ldexp(m + 1024, e - 25);
          out.t = cbor::type::real;
          out.f = (h & 0x8000) ? -v : v;
          return true;
        }
        if (info == 26) {
          float v = 0;
          const auto w = static_cast<std::uint32_t>(arg);
          std::memcpy(&v, &w, sizeof(v));
          out.t = cbor::type::real;
          out.f = static_cast<double>(v);
          return true;
        }
        if (info == 27) {
          double v = 0;
          std::memcpy(&v, &arg, sizeof(v));
          out.t = cbor::type::real;
          out.f = v;
          return true;
        }
        out.t = cbor::type::simple;
        out.u = arg;
        return true;
      }
    }
  }

  bytes b_;
  std::size_t at_ = 0;
  std::size_t count_ = 0;
};

[[nodiscard]] inline bool decode_cbor(bytes b, cbor& out) {
  cbor_decoder d(b);
  return d.decode(out);
}

// A COSE header's x5chain (33, or "x5chain" from older writers), protected first:
// whatever the unprotected header holds, anyone can rewrite. The reader's signer and the verifier's key are this one chain.
[[nodiscard]] inline const cbor* x5chain_of(const cbor& protected_map, const cbor& unprotected) noexcept {
  if (const cbor* c = protected_map.get(33)) return c;
  if (const cbor* c = protected_map.get("x5chain")) return c;
  if (const cbor* c = unprotected.get(33)) return c;
  return unprotected.get("x5chain");
}

// ---- JUMBF ------------------------------------------------------------------------

struct box {
  std::uint32_t type = 0;
  bytes payload;
};

constexpr std::uint32_t code(const char (&c)[5]) noexcept {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(c[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(c[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(c[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(c[3]));
}

// One ISO box at `at` (32- or 64-bit size, 0 = to the end).
[[nodiscard]] inline bool next_box(bytes b, std::size_t& at, box& out) noexcept {
  if (!util::has(b, at, 8)) return false;
  std::uint64_t size = util::be32(b, at);
  out.type = util::be32(b, at + 4);
  std::size_t header = 8;
  if (size == 1) {
    if (!util::has(b, at, 16)) return false;
    size = util::be64(b, at + 8);
    header = 16;
  } else if (size == 0) {
    size = b.size() - at;
  }
  if (size < header || size > b.size() - at) return false;
  out.payload = b.subspan(at + header, static_cast<std::size_t>(size) - header);
  at += static_cast<std::size_t>(size);
  return true;
}

struct superbox {
  std::string label;
  std::vector<box> content;  // every box after the description box
  bool cut = false;          // a cap dropped boxes or part of the label
};

[[nodiscard]] inline bool read_superbox(bytes payload, superbox& out) {
  std::size_t at = 0;
  box d;
  if (!next_box(payload, at, d) || d.type != code("jumd") || d.payload.size() < 17) return false;
  const std::uint8_t toggles = d.payload[16];
  if (toggles & 0x02) {
    std::size_t next = 0;
    const std::string_view label = util::cstr(d.payload, 17, next);
    out.label = std::string(label.substr(0, kMaxKeyChars));
    out.cut = label.size() > kMaxKeyChars;
  }
  box b;
  while (out.content.size() < kMaxBoxes && next_box(payload, at, b)) out.content.push_back(b);
  if (out.content.size() >= kMaxBoxes && next_box(payload, at, b)) out.cut = true;
  return true;
}

// ---- DER ------------------------------------------------------------------------

struct der {
  std::uint8_t tag = 0;
  bytes content;
};

[[nodiscard]] inline bool der_next(bytes b, std::size_t& at, der& out) noexcept {
  if (!util::has(b, at, 2)) return false;
  out.tag = b[at];
  if ((out.tag & 0x1F) == 0x1F) return false;  // high tag numbers: not in these structures
  std::size_t len = b[at + 1];
  std::size_t p = at + 2;
  if (len & 0x80) {
    const std::size_t n = len & 0x7F;
    if (n == 0 || n > 4 || !util::has(b, p, n)) return false;  // indefinite or absurd
    len = 0;
    for (std::size_t i = 0; i < n; ++i) len = (len << 8) | b[p + i];
    p += n;
  }
  if (!util::has(b, p, len)) return false;
  out.content = b.subspan(p, len);
  at = p + len;
  return true;
}

}  // namespace mv::meta::parse::c2pa_detail
