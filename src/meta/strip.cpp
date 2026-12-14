// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604: in-place metadata removal for a copy (strip.h). Nothing here moves a
// byte that any offset in the file points at.
#include "meta/strip.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string_view>

#include "meta/parse_util.h"

namespace mv::meta::strip {
namespace {

using parse::util::be16;
using parse::util::be32;
using parse::util::be64;

constexpr std::uint16_t kTagExifIfd = 0x8769;
constexpr std::uint16_t kTagGpsIfd = 0x8825;
constexpr std::uint16_t kTagXmp = 0x02BC;
constexpr std::uint16_t kTagMakerNote = 0x927C;
constexpr std::uint16_t kTagThumbOffset = 0x0201;
constexpr std::uint16_t kTagThumbLength = 0x0202;
constexpr std::uint32_t kMaxIfdEntries = 4096;

// ---- TIFF -------------------------------------------------------------------

struct tiff {
  std::uint8_t* d = nullptr;
  std::size_t n = 0;
  bool le = false;

  [[nodiscard]] bool has(std::uint64_t off, std::uint64_t len) const noexcept { return off <= n && len <= n - off; }
  [[nodiscard]] std::uint16_t u16(std::size_t o) const noexcept {
    return le ? static_cast<std::uint16_t>(d[o] | d[o + 1] << 8) : static_cast<std::uint16_t>(d[o] << 8 | d[o + 1]);
  }
  [[nodiscard]] std::uint32_t u32(std::size_t o) const noexcept {
    const std::uint32_t a = d[o], b = d[o + 1], c = d[o + 2], e = d[o + 3];
    return le ? (a | b << 8 | c << 16 | e << 24) : (a << 24 | b << 16 | c << 8 | e);
  }
  void put16(std::size_t o, std::uint16_t v) const noexcept {
    d[o + (le ? 0 : 1)] = static_cast<std::uint8_t>(v);
    d[o + (le ? 1 : 0)] = static_cast<std::uint8_t>(v >> 8);
  }
  void put32(std::size_t o, std::uint32_t v) const noexcept {
    for (int i = 0; i < 4; ++i) d[o + (le ? i : 3 - i)] = static_cast<std::uint8_t>(v >> (8 * i));
  }
};

std::optional<tiff> open_tiff(std::span<std::uint8_t> b) noexcept {
  if (b.size() < 8) return std::nullopt;
  tiff t{b.data(), b.size(), false};
  if (b[0] == 'I' && b[1] == 'I') t.le = true;
  else if (!(b[0] == 'M' && b[1] == 'M')) return std::nullopt;
  // 42 for TIFF and its RAWs; ORF "RO" / "SR" and RW2 0x55 keep TIFF's layout.
  const std::uint16_t magic = t.u16(2);
  if (magic != 42 && magic != 0x55 && magic != 0x4F52 && magic != 0x5352) return std::nullopt;
  return t;
}

std::uint64_t type_size(std::uint16_t type) noexcept {
  switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: case 13: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
  }
}

// The value bytes of the entry at `e`, inline or out of line; empty when they
// do not fit the block.
std::span<std::uint8_t> value_of(const tiff& t, std::size_t e) noexcept {
  const std::uint64_t bytes = type_size(t.u16(e + 2)) * t.u32(e + 4);
  if (bytes <= 4) return {t.d + e + 8, static_cast<std::size_t>(bytes)};
  const std::uint32_t off = t.u32(e + 8);
  if (!t.has(off, bytes)) return {};
  return {t.d + off, static_cast<std::size_t>(bytes)};
}

// The entry count of the IFD at `ifd` when the directory and its next-IFD
// offset fit; nullopt otherwise.
std::optional<std::uint32_t> ifd_count(const tiff& t, std::uint64_t ifd) noexcept {
  if (ifd < 8 || !t.has(ifd, 2)) return std::nullopt;
  const std::uint32_t count = t.u16(static_cast<std::size_t>(ifd));
  if (count > kMaxIfdEntries || !t.has(ifd + 2, 12ull * count + 4)) return std::nullopt;
  return count;
}

std::optional<std::size_t> find_entry(const tiff& t, std::uint32_t ifd, std::uint16_t tag) noexcept {
  const auto count = ifd_count(t, ifd);
  if (!count) return std::nullopt;
  for (std::uint32_t i = 0; i < *count; ++i) {
    const std::size_t e = ifd + 2 + 12 * static_cast<std::size_t>(i);
    if (t.u16(e) == tag) return e;
  }
  return std::nullopt;
}

// Takes the entry at `e` out of the IFD at `ifd`: its value is zeroed, the
// entries after it and the next-IFD offset move up a slot, the freed slot is
// zeroed. The directory only shrinks.
void remove_entry(const tiff& t, std::uint32_t ifd, std::size_t e) noexcept {
  const auto count = ifd_count(t, ifd);
  if (!count || *count == 0) return;
  const std::span<std::uint8_t> v = value_of(t, e);
  if (!v.empty()) std::memset(v.data(), 0, v.size());
  const std::size_t end = ifd + 2 + 12 * static_cast<std::size_t>(*count) + 4;
  std::memmove(t.d + e, t.d + e + 12, end - (e + 12));
  std::memset(t.d + end - 12, 0, 12);
  t.put16(ifd, static_cast<std::uint16_t>(*count - 1));
}

// Zeroes the IFD at `ifd`, every out-of-line value it points at, and (when
// `with_strips`) the bytes a thumbnail's offset / length pair names.
void blank_ifd(const tiff& t, std::uint32_t ifd, bool thumbnail_data) noexcept {
  const auto count = ifd_count(t, ifd);
  if (!count) return;
  std::uint32_t thumb_off = 0, thumb_len = 0;
  for (std::uint32_t i = 0; i < *count; ++i) {
    const std::size_t e = ifd + 2 + 12 * static_cast<std::size_t>(i);
    const std::uint16_t tag = t.u16(e);
    if (tag == kTagThumbOffset) thumb_off = t.u32(e + 8);
    if (tag == kTagThumbLength) thumb_len = t.u32(e + 8);
    if (type_size(t.u16(e + 2)) * t.u32(e + 4) > 4) {
      const std::span<std::uint8_t> v = value_of(t, e);
      if (!v.empty()) std::memset(v.data(), 0, v.size());
    }
  }
  if (thumbnail_data && thumb_len > 0 && t.has(thumb_off, thumb_len)) std::memset(t.d + thumb_off, 0, thumb_len);
  std::memset(t.d + ifd, 0, 2 + 12 * static_cast<std::size_t>(*count) + 4);
}

bool listed(const std::vector<std::uint16_t>& tags, std::uint16_t tag) noexcept {
  return std::find(tags.begin(), tags.end(), tag) != tags.end();
}

void remove_listed(const tiff& t, std::uint32_t ifd, const plan& p, bool maker_note, report& r) noexcept {
  for (int guard = 0; guard < static_cast<int>(kMaxIfdEntries); ++guard) {
    const auto count = ifd_count(t, ifd);
    if (!count) return;
    bool removed = false;
    for (std::uint32_t i = 0; i < *count; ++i) {
      const std::size_t e = ifd + 2 + 12 * static_cast<std::size_t>(i);
      const std::uint16_t tag = t.u16(e);
      if (listed(p.tags, tag) || (maker_note && tag == kTagMakerNote)) {
        remove_entry(t, ifd, e);
        ++r.entries_removed;
        removed = true;
        break;
      }
    }
    if (!removed) return;
  }
}

void hand_xmp(std::span<std::uint8_t> packet, const plan& p, report& r) noexcept {
  if (p.xmp == nullptr || packet.empty()) return;
  ++r.xmp_packets;
  if (!p.xmp(p.xmp_ctx, packet)) ++r.xmp_failed;
}

// ---- BMFF -------------------------------------------------------------------

constexpr std::array<std::uint8_t, 16> kC2paUuid = {0xD8, 0xFE, 0xC3, 0xD6, 0x1B, 0x0E, 0x48, 0x3C,
                                                    0x92, 0x97, 0x58, 0x28, 0x87, 0x7E, 0xC4, 0x81};
constexpr std::array<std::uint8_t, 16> kXmpUuid = {0xBE, 0x7A, 0xCF, 0xCB, 0x97, 0xA9, 0x42, 0xE8,
                                                   0x9C, 0x71, 0x99, 0x94, 0x91, 0xE3, 0xAF, 0xAC};
constexpr std::array<std::uint8_t, 16> kCanonUuid = {0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0,
                                                     0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48};
constexpr std::uint64_t kMaxReadBytes = 8u << 20;  // a meta box, an XMP packet, a CMT block
constexpr int kMaxBoxes = 200000;

constexpr std::uint32_t fourcc(const char (&c)[5]) noexcept {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(c[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(c[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(c[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(c[3]));
}
constexpr std::uint32_t kXyz = 0xA978797Au;   // ©xyz
constexpr std::uint32_t kAut = 0xA9617574u;   // ©aut
constexpr std::uint32_t kArt = 0xA9415254u;   // ©ART
constexpr std::uint32_t kCpy = 0xA9637079u;   // ©cpy

struct bbox {
  std::uint64_t start = 0, size = 0;
  std::uint32_t header = 8;
  std::uint32_t type = 0;
  [[nodiscard]] std::uint64_t payload() const noexcept { return start + header; }
  [[nodiscard]] std::uint64_t end() const noexcept { return start + size; }
  [[nodiscard]] std::uint64_t payload_size() const noexcept { return size - header; }
};

struct walker {
  parse::byte_source& f;
  const plan& p;
  std::vector<patch>& out;
  report& r;
  int boxes = 0;

  bool read(std::uint64_t at, std::size_t n, std::vector<std::uint8_t>& into) noexcept {
    try {
      into.assign(n, 0);
    } catch (...) {
      return false;
    }
    return f.read_at(at, into) == n;
  }

  // The box at `at`, inside [.., end).
  bool box_at(std::uint64_t at, std::uint64_t end, bbox& b) noexcept {
    if (++boxes > kMaxBoxes || at + 8 > end || end > f.size()) return false;
    std::array<std::uint8_t, 16> h{};
    if (f.read_at(at, std::span<std::uint8_t>(h.data(), 8)) != 8) return false;
    std::uint64_t size = be32(h, 0);
    b.type = be32(h, 4);
    b.header = 8;
    if (size == 1) {
      if (at + 16 > end || f.read_at(at + 8, std::span<std::uint8_t>(h.data() + 8, 8)) != 8) return false;
      size = be64(h, 8);
      b.header = 16;
    } else if (size == 0) {
      size = end - at;
    }
    if (size < b.header || size > end - at) return false;
    b.start = at;
    b.size = size;
    return true;
  }

  // The box becomes `free`, its content zeros.
  void make_free(const bbox& b) {
    patch t;
    t.offset = b.start + 4;
    t.bytes = {'f', 'r', 'e', 'e'};
    out.push_back(std::move(t));
    if (b.header == 16) {  // the 64-bit size stays; only what follows it is zeroed
      patch z;
      z.offset = b.payload();
      z.zeros = b.payload_size();
      if (z.zeros > 0) out.push_back(std::move(z));
    } else if (b.payload_size() > 0) {
      patch z;
      z.offset = b.payload();
      z.zeros = b.payload_size();
      out.push_back(std::move(z));
    }
  }

  bool uuid_is(const bbox& b, const std::array<std::uint8_t, 16>& id) noexcept {
    if (b.type != fourcc("uuid") || b.payload_size() < 16) return false;
    std::array<std::uint8_t, 16> got{};
    return f.read_at(b.payload(), got) == 16 && got == id;
  }

  // Reads [at, at + n), lets `edit` change it in place, and emits the bytes
  // that changed as one patch.
  template <typename Edit>
  void rewrite(std::uint64_t at, std::uint64_t n, Edit&& edit) {
    if (n == 0 || n > kMaxReadBytes) {
      if (n > kMaxReadBytes) r.damaged = true;
      return;
    }
    std::vector<std::uint8_t> before;
    if (!read(at, static_cast<std::size_t>(n), before)) {
      r.damaged = true;
      return;
    }
    std::vector<std::uint8_t> after = before;
    edit(std::span<std::uint8_t>(after));
    emit_diff(at, before, after);
  }

  void emit_diff(std::uint64_t at, const std::vector<std::uint8_t>& before, const std::vector<std::uint8_t>& after) {
    std::size_t first = 0;
    while (first < before.size() && before[first] == after[first]) ++first;
    if (first == before.size()) return;
    std::size_t last = before.size();
    while (last > first && before[last - 1] == after[last - 1]) --last;
    patch t;
    t.offset = at + first;
    t.bytes.assign(after.begin() + static_cast<std::ptrdiff_t>(first), after.begin() + static_cast<std::ptrdiff_t>(last));
    out.push_back(std::move(t));
  }

  void xmp_payload(std::uint64_t at, std::uint64_t n) {
    if (p.xmp == nullptr) return;
    rewrite(at, n, [&](std::span<std::uint8_t> b) { hand_xmp(b, p, r); });
  }

  // ---- HEIF items ----
  struct extent {
    std::uint64_t offset = 0, length = 0;
  };

  void heif_meta(const bbox& meta) {
    if (meta.payload_size() < 4 || meta.payload_size() > kMaxReadBytes) return;
    std::vector<std::uint8_t> m;
    if (!read(meta.payload(), static_cast<std::size_t>(meta.payload_size()), m)) return;
    const parse::util::bytes mb(m);
    std::vector<std::uint32_t> exif_ids, xmp_ids;
    std::vector<std::pair<std::uint32_t, std::vector<extent>>> locs;
    std::vector<std::pair<std::uint32_t, int>> methods;
    std::uint64_t idat = 0;
    bool have_idat = false;
    std::size_t at = 4;
    for (int guard = 0; guard < 4096 && parse::util::has(mb, at, 8); ++guard) {
      std::uint64_t size = be32(mb, at);
      const std::uint32_t type = be32(mb, at + 4);
      std::size_t hdr = 8;
      if (size == 1) {
        if (!parse::util::has(mb, at, 16)) break;
        size = be64(mb, at + 8);
        hdr = 16;
      } else if (size == 0) {
        size = mb.size() - at;
      }
      if (size < hdr || size > mb.size() - at) break;
      const parse::util::bytes body = mb.subspan(at + hdr, static_cast<std::size_t>(size) - hdr);
      if (type == fourcc("iinf")) iinf(body, exif_ids, xmp_ids);
      else if (type == fourcc("iloc")) iloc(body, locs, methods);
      else if (type == fourcc("idat")) {
        idat = meta.payload() + at + hdr;
        have_idat = true;
      }
      at += static_cast<std::size_t>(size);
    }
    const auto edit_item = [&](std::uint32_t id, bool exif) {
      for (const auto& [lid, ex] : locs) {
        if (lid != id) continue;
        int method = 0;
        for (const auto& [mid, mm] : methods) {
          if (mid == id) method = mm;
        }
        if (method == 1 && !have_idat) return;
        if (method > 1) return;
        std::vector<extent> abs;
        std::uint64_t total = 0;
        for (const extent& e : ex) {
          if (e.length == 0) return;  // "to the end": not something a metadata item does
          abs.push_back({(method == 1 ? idat : 0) + e.offset, e.length});
          total += e.length;
        }
        if (total == 0 || total > kMaxReadBytes) return;
        std::vector<std::uint8_t> before;
        for (const extent& e : abs) {
          std::vector<std::uint8_t> part;
          if (!read(e.offset, static_cast<std::size_t>(e.length), part)) return;
          before.insert(before.end(), part.begin(), part.end());
        }
        std::vector<std::uint8_t> after = before;
        if (exif) {
          if (after.size() < 4) return;
          const std::uint32_t skip = be32(parse::util::bytes(after), 0);
          if (skip > after.size() - 4) return;
          ++r.exif_blocks;
          strip_tiff(std::span<std::uint8_t>(after).subspan(4 + skip), p, false, r);
        } else {
          hand_xmp(after, p, r);
        }
        std::size_t pos = 0;
        for (const extent& e : abs) {
          const std::vector<std::uint8_t> b(before.begin() + static_cast<std::ptrdiff_t>(pos),
                                            before.begin() + static_cast<std::ptrdiff_t>(pos + e.length));
          const std::vector<std::uint8_t> a(after.begin() + static_cast<std::ptrdiff_t>(pos),
                                            after.begin() + static_cast<std::ptrdiff_t>(pos + e.length));
          emit_diff(e.offset, b, a);
          pos += static_cast<std::size_t>(e.length);
        }
        return;
      }
    };
    for (std::uint32_t id : exif_ids) edit_item(id, true);
    if (p.xmp != nullptr) {
      for (std::uint32_t id : xmp_ids) edit_item(id, false);
    }
  }

  static void iinf(parse::util::bytes b, std::vector<std::uint32_t>& exif, std::vector<std::uint32_t>& xmp) {
    if (b.size() < 6) return;
    const std::uint8_t version = b[0];
    std::size_t at = version == 0 ? 6 : 8;
    for (int guard = 0; guard < 65536 && parse::util::has(b, at, 8); ++guard) {
      const std::uint32_t size = be32(b, at);
      if (size < 8 || size > b.size() - at) return;
      if (be32(b, at + 4) == fourcc("infe")) {
        const parse::util::bytes e = b.subspan(at + 8, size - 8);
        if (e.size() >= 4 && e[0] >= 2) {
          std::size_t q = 4;
          std::uint32_t id = 0;
          if (e[0] == 2 && parse::util::has(e, q, 2)) {
            id = be16(e, q);
            q += 2;
          } else if (e[0] >= 3 && parse::util::has(e, q, 4)) {
            id = be32(e, q);
            q += 4;
          } else {
            at += size;
            continue;
          }
          q += 2;  // protection index
          if (parse::util::has(e, q, 4)) {
            const std::uint32_t type = be32(e, q);
            q += 4;
            if (type == fourcc("Exif")) exif.push_back(id);
            if (type == fourcc("mime")) {
              std::size_t next = 0;
              (void)parse::util::cstr(e, q, next);  // item name
              const std::string_view ct = parse::util::cstr(e, next, next);
              if (ct == "application/rdf+xml") xmp.push_back(id);
            }
          }
        }
      }
      at += size;
    }
  }

  static std::uint64_t sized(parse::util::bytes b, std::size_t& at, unsigned n, bool& ok) {
    if (n == 0) return 0;
    if (!parse::util::has(b, at, n)) {
      ok = false;
      return 0;
    }
    std::uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v = (v << 8) | b[at + i];
    at += n;
    return v;
  }

  static void iloc(parse::util::bytes b, std::vector<std::pair<std::uint32_t, std::vector<extent>>>& out,
                   std::vector<std::pair<std::uint32_t, int>>& methods) {
    if (b.size() < 8) return;
    const std::uint8_t version = b[0];
    if (version > 2) return;
    const unsigned off_size = b[4] >> 4, len_size = b[4] & 0x0F, base_size = b[5] >> 4;
    const unsigned index_size = version >= 1 ? (b[5] & 0x0F) : 0;
    const auto ok_size = [](unsigned s) { return s == 0 || s == 4 || s == 8; };
    if (!ok_size(off_size) || !ok_size(len_size) || !ok_size(base_size) || !ok_size(index_size)) return;
    std::size_t at = 6;
    bool ok = true;
    const std::uint64_t count = version < 2 ? sized(b, at, 2, ok) : sized(b, at, 4, ok);
    for (std::uint64_t i = 0; ok && i < count && i < 65536; ++i) {
      const std::uint32_t id = static_cast<std::uint32_t>(version < 2 ? sized(b, at, 2, ok) : sized(b, at, 4, ok));
      int method = 0;
      if (version >= 1) method = static_cast<int>(sized(b, at, 2, ok) & 0x0F);
      (void)sized(b, at, 2, ok);  // data reference index
      const std::uint64_t base = sized(b, at, base_size, ok);
      const std::uint64_t extents = sized(b, at, 2, ok);
      std::vector<extent> ex;
      for (std::uint64_t k = 0; ok && k < extents && k < 1024; ++k) {
        (void)sized(b, at, index_size, ok);
        const std::uint64_t o = sized(b, at, off_size, ok);
        const std::uint64_t l = sized(b, at, len_size, ok);
        ex.push_back({base + o, l});
      }
      if (!ok) return;
      out.emplace_back(id, std::move(ex));
      methods.emplace_back(id, method);
    }
  }

  // ---- Clips ----
  void children(const bbox& parent, std::uint64_t skip, int depth, void (walker::*each)(const bbox&, int)) {
    std::uint64_t at = parent.payload() + skip;
    bbox c;
    while (at < parent.end() && box_at(at, parent.end(), c)) {
      (this->*each)(c, depth);
      at = c.end();
    }
  }

  bool people_item(std::uint32_t t) const noexcept { return t == kAut || t == kArt || t == kCpy; }

  void in_moov(const bbox& c, int depth) {
    if (depth > 6) return;
    if (c.type == fourcc("udta")) children(c, 0, depth + 1, &walker::in_udta);
    else if (c.type == fourcc("meta")) qt_meta(c, depth + 1);
    else if (c.type == fourcc("trak")) children(c, 0, depth + 1, &walker::in_moov);
    else if (uuid_is(c, kCanonUuid)) children(c, 16, depth + 1, &walker::in_canon);
  }

  void in_udta(const bbox& c, int depth) {
    if (depth > 8) return;
    if (c.type == kXyz && p.clip_location) {
      make_free(c);
      ++r.clip_items;
    } else if (people_item(c.type) && p.clip_people) {
      make_free(c);
      ++r.clip_items;
    } else if (c.type == fourcc("XMP_")) {
      xmp_payload(c.payload(), c.payload_size());
    } else if (c.type == fourcc("meta")) {
      qt_meta(c, depth + 1);
    }
  }

  void in_ilst(const bbox& c, int) {
    if ((c.type == kXyz && p.clip_location) || (people_item(c.type) && p.clip_people) ||
        std::find(drop_keys.begin(), drop_keys.end(), c.type) != drop_keys.end()) {
      make_free(c);
      ++r.clip_items;
    }
  }

  std::vector<std::uint32_t> drop_keys;  // QuickTime `keys` indices whose `ilst` items go

  void qt_meta(const bbox& meta, int depth) {
    if (depth > 8 || meta.payload_size() < 8) return;
    // ISO / iTunes `meta` is a full box (4 bytes of version and flags); a
    // QuickTime one is not. A full box's first 4 bytes are zero.
    std::array<std::uint8_t, 4> head{};
    if (f.read_at(meta.payload(), head) != 4) return;
    const std::uint64_t skip = be32(head, 0) == 0 ? 4 : 0;
    // `keys` first, so the `ilst` indices are known.
    std::vector<std::uint32_t> saved = drop_keys;
    std::uint64_t at = meta.payload() + skip;
    bbox c;
    while (at < meta.end() && box_at(at, meta.end(), c)) {
      if (c.type == fourcc("keys")) read_keys(c);
      at = c.end();
    }
    at = meta.payload() + skip;
    while (at < meta.end() && box_at(at, meta.end(), c)) {
      if (c.type == fourcc("ilst")) children(c, 0, depth + 1, &walker::in_ilst);
      at = c.end();
    }
    drop_keys = std::move(saved);
  }

  void read_keys(const bbox& keys) {
    if (keys.payload_size() < 8 || keys.payload_size() > kMaxReadBytes) return;
    std::vector<std::uint8_t> k;
    if (!read(keys.payload(), static_cast<std::size_t>(keys.payload_size()), k)) return;
    const parse::util::bytes kb(k);
    const std::uint32_t count = be32(kb, 4);
    std::size_t at = 8;
    for (std::uint32_t i = 1; i <= count && i < 65536 && parse::util::has(kb, at, 8); ++i) {
      const std::uint32_t size = be32(kb, at);
      if (size < 8 || size > kb.size() - at) return;
      const std::string_view name = parse::util::chars(kb.subspan(at + 8, size - 8));
      const bool location = name.rfind("com.apple.quicktime.location.", 0) == 0;
      const bool people = name == "com.apple.quicktime.author" || name == "com.apple.quicktime.artist" ||
                          name == "com.apple.quicktime.copyright";
      if ((location && p.clip_location) || (people && p.clip_people)) drop_keys.push_back(i);
      at += size;
    }
  }

  void in_canon(const bbox& c, int) {
    const bool cmt1 = c.type == fourcc("CMT1"), cmt2 = c.type == fourcc("CMT2"), cmt4 = c.type == fourcc("CMT4");
    if (!cmt1 && !cmt2 && !cmt4) return;
    rewrite(c.payload(), c.payload_size(), [&](std::span<std::uint8_t> b) {
      ++r.exif_blocks;
      if (cmt4) {
        if (!p.gps) return;
        const auto t = open_tiff(b);
        if (!t) return;
        const std::uint32_t ifd = t->u32(4);
        if (ifd_count(*t, ifd)) {
          blank_ifd(*t, ifd, false);
          ++r.entries_removed;
        }
        return;
      }
      strip_tiff(b, p, /*whole_file=*/true, r);  // a RAW: no thumbnail, no maker note
    });
  }

  void top() {
    std::uint64_t at = 0;
    bbox b;
    while (at < f.size() && box_at(at, f.size(), b)) {
      if ((b.type == fourcc("c2pa") || uuid_is(b, kC2paUuid)) && p.c2pa) {
        make_free(b);
        ++r.c2pa_stores;
      } else if (uuid_is(b, kXmpUuid)) {
        xmp_payload(b.payload() + 16, b.payload_size() - 16);
      } else if (b.type == fourcc("meta")) {
        heif_meta(b);
      } else if (b.type == fourcc("moov")) {
        children(b, 0, 1, &walker::in_moov);
      }
      at = b.end();
    }
  }
};

// ---- JPEG -------------------------------------------------------------------

bool starts(parse::util::bytes b, const char* s, std::size_t n) noexcept {
  return b.size() >= n && std::memcmp(b.data(), s, n) == 0;
}

void strip_iptc(std::span<std::uint8_t> irb, const plan& p, report& r) noexcept {
  // Photoshop image resources: "8BIM", id, Pascal name (even), size, data (even).
  std::size_t at = 0;
  const parse::util::bytes b(irb);
  for (int guard = 0; guard < 4096 && parse::util::has(b, at, 12); ++guard) {
    if (!starts(b.subspan(at), "8BIM", 4)) return;
    const std::uint16_t id = be16(b, at + 4);
    std::size_t q = at + 6;
    const std::size_t name = 1 + static_cast<std::size_t>(b[q]);
    q += name + (name & 1);
    if (!parse::util::has(b, q, 4)) return;
    const std::uint32_t size = be32(b, q);
    q += 4;
    if (!parse::util::has(b, q, size)) return;
    if (id == 0x0404) {
      std::size_t d = q;
      const std::size_t end = q + size;
      while (d + 5 <= end && irb[d] == 0x1C) {
        const std::uint16_t key = static_cast<std::uint16_t>(irb[d + 1] << 8 | irb[d + 2]);
        const std::uint16_t len = be16(b, d + 3);
        if (len & 0x8000) break;  // extended length: not in a dataset we touch
        if (d + 5 + len > end) break;
        if (listed(p.iptc, key) && len > 0) {
          std::memset(irb.data() + d + 5, ' ', len);
          ++r.iptc_values;
        }
        d += 5 + len;
      }
    }
    at = q + size + (size & 1);
  }
}

void walk_jpeg(std::span<std::uint8_t> j, const plan& p, report& r, int depth) noexcept {
  if (depth > 2 || j.size() < 4 || j[0] != 0xFF || j[1] != 0xD8) return;
  const parse::util::bytes b(j);
  std::size_t at = 2, eoi = 0;
  std::span<std::uint8_t> mpf;
  std::size_t mpf_at = 0;
  for (int guard = 0; guard < 65536 && at + 1 < j.size(); ++guard) {
    if (j[at] != 0xFF) {
      r.damaged = true;
      return;
    }
    const std::uint8_t m = j[at + 1];
    if (m == 0xFF) {
      ++at;
      continue;
    }
    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
      at += 2;
      continue;
    }
    if (m == 0xD9) {
      eoi = at + 2;
      break;
    }
    if (!parse::util::has(b, at + 2, 2)) {
      r.damaged = true;
      return;
    }
    const std::size_t len = be16(b, at + 2);
    if (len < 2 || !parse::util::has(b, at + 2, len)) {
      r.damaged = true;
      return;
    }
    const std::span<std::uint8_t> seg = j.subspan(at + 4, len - 2);
    const parse::util::bytes sb(seg);
    if (m == 0xE1 && starts(sb, "Exif\0\0", 6)) {
      ++r.exif_blocks;
      strip_tiff(seg.subspan(6), p, false, r);
    } else if (m == 0xE1 && starts(sb, "http://ns.adobe.com/xap/1.0/\0", 29)) {
      hand_xmp(seg.subspan(29), p, r);
    } else if (m == 0xE2 && starts(sb, "MPF\0", 4)) {
      mpf = seg.subspan(4);
      mpf_at = at + 8;
    } else if (m == 0xEB && p.c2pa && starts(sb, "JP", 2) && seg.size() >= 16 && parse::util::fourcc_is(sb, 12, "jumb")) {
      if (be32(sb, 4) <= 1) ++r.c2pa_stores;  // the first packet of an instance
      std::memset(seg.data(), 0, seg.size());
    } else if (m == 0xED && !p.iptc.empty() && starts(sb, "Photoshop 3.0\0", 14)) {
      strip_iptc(seg.subspan(14), p, r);
    }
    at += 2 + len;
    if (m == 0xDA) {  // entropy-coded data up to the next marker that is not a restart
      while (at + 1 < j.size()) {
        if (j[at] != 0xFF) {
          ++at;
          continue;
        }
        const std::uint8_t n = j[at + 1];
        if (n == 0x00 || (n >= 0xD0 && n <= 0xD7)) {
          at += 2;
          continue;
        }
        if (n == 0xFF) {
          ++at;
          continue;
        }
        break;
      }
    }
  }
  if (eoi == 0) return;

  // MPF: every image after the first, at offsets from the MPF header.
  std::size_t covered = eoi;
  if (const auto t = open_tiff(mpf)) {
    const auto e = find_entry(*t, t->u32(4), 0xB002);
    if (e) {
      const std::span<std::uint8_t> v = value_of(*t, *e);
      for (std::size_t i = 16; i + 16 <= v.size(); i += 16) {
        tiff vt = *t;
        vt.d = v.data();
        vt.n = v.size();
        const std::uint32_t size = vt.u32(i + 4), off = vt.u32(i + 8);
        if (off == 0 || size < 4) continue;
        const std::uint64_t abs = static_cast<std::uint64_t>(mpf_at) + off;
        if (abs >= j.size() || size > j.size() - abs) continue;
        ++r.secondary_images;
        walk_jpeg(j.subspan(static_cast<std::size_t>(abs), size), p, r, depth + 1);
        covered = std::max<std::size_t>(covered, static_cast<std::size_t>(abs + size));
      }
    }
  }
  // A motion photo's MP4 after the images.
  if (depth == 0 && covered + 8 < j.size()) {
    const std::span<std::uint8_t> tail = j.subspan(covered);
    for (std::size_t i = 0; i + 8 <= tail.size(); ++i) {
      if (tail[i + 4] == 'f' && tail[i + 5] == 't' && tail[i + 6] == 'y' && tail[i + 7] == 'p') {
        const std::span<std::uint8_t> mp4 = tail.subspan(i);
        parse::memory_source src(mp4);
        std::vector<patch> ps;
        plan_bmff(src, p, ps, r);
        (void)strip::apply_patches(mp4, ps);
        ++r.secondary_images;
        break;
      }
    }
  }
}

void put_be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
  for (int i = 3; i >= 0; --i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

}  // namespace

std::uint32_t crc32(std::span<const std::uint8_t> b) noexcept {
  uLong c = ::crc32(0L, Z_NULL, 0);
  std::size_t at = 0;
  while (at < b.size()) {
    const uInt n = static_cast<uInt>(std::min<std::size_t>(b.size() - at, 1u << 30));
    c = ::crc32(c, b.data() + at, n);
    at += n;
  }
  return static_cast<std::uint32_t>(c);
}

void strip_tiff(std::span<std::uint8_t> block, const plan& p, bool whole_file, report& r) noexcept {
  const auto t = open_tiff(block);
  if (!t) return;
  const std::uint32_t ifd0 = t->u32(4);
  if (!ifd_count(*t, ifd0)) {
    r.damaged = true;
    return;
  }
  std::uint32_t exif = 0, gps = 0;
  if (const auto e = find_entry(*t, ifd0, kTagExifIfd)) exif = t->u32(*e + 8);
  if (const auto e = find_entry(*t, ifd0, kTagGpsIfd)) gps = t->u32(*e + 8);
  if (const auto e = find_entry(*t, ifd0, kTagXmp)) hand_xmp(value_of(*t, *e), p, r);

  if (p.gps) {
    if (const auto e = find_entry(*t, ifd0, kTagGpsIfd)) {
      if (gps != ifd0 && gps != exif) blank_ifd(*t, gps, false);
      remove_entry(*t, ifd0, *e);
      ++r.entries_removed;
    }
  }
  if (!p.tags.empty()) remove_listed(*t, ifd0, p, false, r);
  if (exif != 0 && exif != ifd0 && (!p.tags.empty() || (p.maker_note && !whole_file))) {
    remove_listed(*t, exif, p, p.maker_note && !whole_file, r);
  }
  if (p.thumbnail && !whole_file) {
    const auto count = ifd_count(*t, ifd0);
    if (count) {
      const std::size_t next = ifd0 + 2 + 12 * static_cast<std::size_t>(*count);
      const std::uint32_t ifd1 = t->u32(next);
      if (ifd1 != 0) {
        if (ifd1 != ifd0 && ifd1 != exif && ifd1 != gps) blank_ifd(*t, ifd1, true);
        t->put32(next, 0);
        ++r.entries_removed;
      }
    }
  }
}

void strip_jpeg(std::span<std::uint8_t> jpeg, const plan& p, report& r) noexcept { walk_jpeg(jpeg, p, r, 0); }

bool strip_png(std::span<const std::uint8_t> png, const plan& p, std::vector<std::uint8_t>& out, report& r) noexcept {
  static constexpr std::uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  try {
    out.clear();
    if (png.size() < 8 || std::memcmp(png.data(), kSig, 8) != 0) return false;
    out.reserve(png.size());
    out.insert(out.end(), png.begin(), png.begin() + 8);
    const bool exif_side = p.gps || !p.tags.empty() || p.maker_note || p.thumbnail;
    std::size_t at = 8;
    for (int guard = 0; guard < (1 << 20); ++guard) {
      if (!parse::util::has(png, at, 12)) return false;
      const std::uint32_t len = be32(png, at);
      if (!parse::util::has(png, at + 8, static_cast<std::size_t>(len) + 4)) return false;
      const std::size_t total = 12 + static_cast<std::size_t>(len);
      const parse::util::bytes chunk = png.subspan(at, total);
      const parse::util::bytes type = chunk.subspan(4, 4);
      const parse::util::bytes data = chunk.subspan(8, len);
      const auto is = [&](const char* t) { return std::memcmp(type.data(), t, 4) == 0; };
      bool keep = true;
      std::vector<std::uint8_t> edited;
      if (is("tEXt") || is("zTXt") || is("iTXt")) {
        std::size_t next = 0;
        const std::string_view keyword = parse::util::cstr(data, 0, next);
        if (keyword == "XML:com.adobe.xmp" && is("iTXt")) {
          // keyword \0, compression flag, method, language \0, translated \0, text
          if (next + 2 <= data.size() && data[next] == 0 && p.xmp != nullptr) {
            std::size_t q = next + 2;
            (void)parse::util::cstr(data, q, q);
            (void)parse::util::cstr(data, q, q);
            edited.assign(chunk.begin(), chunk.end());
            hand_xmp(std::span<std::uint8_t>(edited).subspan(8 + q, len - q), p, r);
          } else if (p.xmp != nullptr) {
            ++r.xmp_packets;
            ++r.xmp_failed;  // a compressed packet: left as it is
          }
        } else if (std::find(p.png_text.begin(), p.png_text.end(), std::string(keyword)) != p.png_text.end()) {
          keep = false;
        } else if (keyword.rfind("Raw profile type ", 0) == 0) {
          // ImageMagick's hex-encoded copies of EXIF / IPTC / XMP: left out when
          // the copy changes what they hold, rather than left to disagree.
          const std::string_view kind = keyword.substr(17);
          if (((kind == "exif" || kind == "APP1") && exif_side) || (kind == "iptc" && !p.iptc.empty()) ||
              (kind == "xmp" && p.xmp != nullptr)) {
            keep = false;
          }
        }
        if (!keep) ++r.text_chunks;
      } else if (is("eXIf")) {
        edited.assign(chunk.begin(), chunk.end());
        ++r.exif_blocks;
        strip_tiff(std::span<std::uint8_t>(edited).subspan(8, len), p, false, r);
      } else if (is("caBX") && p.c2pa) {
        keep = false;
        ++r.c2pa_stores;
      }
      if (keep) {
        if (!edited.empty()) {
          const std::uint32_t crc = crc32(std::span<const std::uint8_t>(edited).subspan(4, 4 + len));
          edited.resize(8 + len);
          put_be32(edited, crc);
          out.insert(out.end(), edited.begin(), edited.end());
        } else {
          out.insert(out.end(), chunk.begin(), chunk.end());
        }
      }
      at += total;
      if (is("IEND")) return true;
    }
    return false;
  } catch (...) {
    out.clear();
    return false;
  }
}

void plan_bmff(parse::byte_source& file, const plan& p, std::vector<patch>& out, report& r) noexcept {
  try {
    walker w{file, p, out, r, 0, {}};
    w.top();
    std::sort(out.begin(), out.end(), [](const patch& a, const patch& b) { return a.offset < b.offset; });
  } catch (...) {
    out.clear();
    r.damaged = true;
  }
}

bool apply_patches(std::span<std::uint8_t> buf, std::span<const patch> patches) noexcept {
  for (const patch& t : patches) {
    const std::uint64_t n = t.bytes.size() + t.zeros;
    if (t.offset > buf.size() || n > buf.size() - t.offset) return false;
    std::memcpy(buf.data() + t.offset, t.bytes.data(), t.bytes.size());
    std::memset(buf.data() + t.offset + t.bytes.size(), 0, static_cast<std::size_t>(t.zeros));
  }
  return true;
}

}  // namespace mv::meta::strip
