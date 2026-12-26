// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// SHA-256, SHA-384 and SHA-512 (FIPS 180-4), header only, for checking what a
// file claims about itself (meta/c2pa_verify.h, #605). Not for secrets.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace mv::core {

enum class sha2_kind : std::uint8_t { sha256, sha384, sha512 };

[[nodiscard]] constexpr std::size_t sha2_size(sha2_kind k) noexcept {
  return k == sha2_kind::sha256 ? 32 : k == sha2_kind::sha384 ? 48 : 64;
}

namespace sha2_detail {

inline constexpr std::array<std::uint64_t, 80> k512 = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
    0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
    0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
    0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
    0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
    0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
    0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
    0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
    0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
    0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
    0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
    0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817};

template <class W>
[[nodiscard]] constexpr W rotr(W x, int n) noexcept {
  return static_cast<W>((x >> n) | (x << (static_cast<int>(sizeof(W) * 8) - n)));
}

// One compression function for both word sizes. SHA-256's constants are the
// first 32 bits of the same cube roots, so they are k512's high halves.
template <class W>
inline void compress(std::array<std::uint64_t, 8>& state, const std::uint8_t* p) noexcept {
  constexpr bool big = sizeof(W) == 8;
  constexpr int rounds = big ? 80 : 64;
  std::array<W, 80> w{};
  for (int i = 0; i < 16; ++i) {
    W v = 0;
    for (std::size_t b = 0; b < sizeof(W); ++b) v = static_cast<W>((v << 8) | *p++);
    w[static_cast<std::size_t>(i)] = v;
  }
  for (int t = 16; t < rounds; ++t) {
    const auto i = static_cast<std::size_t>(t);
    const W a = w[i - 15], b = w[i - 2];
    const W s0 = big ? rotr(a, 1) ^ rotr(a, 8) ^ (a >> 7) : rotr(a, 7) ^ rotr(a, 18) ^ (a >> 3);
    const W s1 = big ? rotr(b, 19) ^ rotr(b, 61 % (static_cast<int>(sizeof(W)) * 8)) ^ (b >> 6)
                     : rotr(b, 17) ^ rotr(b, 19) ^ (b >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  W a = static_cast<W>(state[0]), b = static_cast<W>(state[1]), c = static_cast<W>(state[2]),
    d = static_cast<W>(state[3]), e = static_cast<W>(state[4]), f = static_cast<W>(state[5]),
    g = static_cast<W>(state[6]), h = static_cast<W>(state[7]);
  for (int t = 0; t < rounds; ++t) {
    const auto i = static_cast<std::size_t>(t);
    const W s1 = big ? rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41 % (static_cast<int>(sizeof(W)) * 8))
                     : rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const W s0 = big ? rotr(a, 28) ^ rotr(a, 34 % (static_cast<int>(sizeof(W)) * 8)) ^
                           rotr(a, 39 % (static_cast<int>(sizeof(W)) * 8))
                     : rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const W k = big ? static_cast<W>(k512[i]) : static_cast<W>(k512[i] >> 32);
    const W t1 = h + s1 + ((e & f) ^ (~e & g)) + k + w[i];
    const W t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  const std::array<W, 8> add{a, b, c, d, e, f, g, h};
  for (std::size_t i = 0; i < 8; ++i) state[i] = static_cast<W>(static_cast<W>(state[i]) + add[i]);
}

}  // namespace sha2_detail

class sha2 {
 public:
  explicit sha2(sha2_kind k) noexcept : kind_(k) {
    switch (k) {
      case sha2_kind::sha256:
        h_ = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        break;
      case sha2_kind::sha384:
        h_ = {0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
              0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4};
        break;
      case sha2_kind::sha512:
        h_ = {0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
              0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179};
        break;
    }
  }

  void update(std::span<const std::uint8_t> b) noexcept {
    total_ += b.size();
    const std::size_t n = block_size();
    if (used_ > 0) {
      const std::size_t take = std::min(n - used_, b.size());
      if (take > 0) std::memcpy(buf_.data() + used_, b.data(), take);
      used_ += take;
      b = b.subspan(take);
      if (used_ < n) return;
      block(buf_.data());
      used_ = 0;
    }
    while (b.size() >= n) {
      block(b.data());
      b = b.subspan(n);
    }
    if (!b.empty()) std::memcpy(buf_.data(), b.data(), b.size());
    used_ = b.size();
  }

  [[nodiscard]] std::vector<std::uint8_t> finish() {
    const std::uint64_t bits = total_ * 8;
    const std::size_t n = block_size(), length = kind_ == sha2_kind::sha256 ? 8 : 16;
    buf_[used_++] = 0x80;
    if (used_ > n - length) {
      std::memset(buf_.data() + used_, 0, n - used_);
      block(buf_.data());
      used_ = 0;
    }
    std::memset(buf_.data() + used_, 0, n - used_);
    for (std::size_t i = 0; i < 8; ++i) buf_[n - 1 - i] = static_cast<std::uint8_t>(bits >> (8 * i));
    block(buf_.data());
    std::vector<std::uint8_t> out(sha2_size(kind_));
    const std::size_t word = kind_ == sha2_kind::sha256 ? 4 : 8;
    for (std::size_t i = 0; i < out.size(); ++i) {
      out[i] = static_cast<std::uint8_t>(h_[i / word] >> (8 * (word - 1 - i % word)));
    }
    return out;
  }

 private:
  [[nodiscard]] std::size_t block_size() const noexcept { return kind_ == sha2_kind::sha256 ? 64 : 128; }
  void block(const std::uint8_t* p) noexcept {
    if (kind_ == sha2_kind::sha256) sha2_detail::compress<std::uint32_t>(h_, p);
    else sha2_detail::compress<std::uint64_t>(h_, p);
  }

  sha2_kind kind_;
  std::array<std::uint64_t, 8> h_{};
  std::array<std::uint8_t, 128> buf_{};
  std::size_t used_ = 0;
  std::uint64_t total_ = 0;
};

[[nodiscard]] inline std::vector<std::uint8_t> sha2_of(sha2_kind k, std::span<const std::uint8_t> b) {
  sha2 h(k);
  h.update(b);
  return h.finish();
}

}  // namespace mv::core
