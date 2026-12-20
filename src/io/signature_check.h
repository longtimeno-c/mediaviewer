// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The public-key signature port (#605, D9): the OS's own crypto checks one
// signature over a digest the caller computed. Security.framework on the Mac
// (signature_check_mac.cpp), BCrypt on Windows (signature_check_win.cpp). The
// viewer does not build on Linux yet; its backend will be OpenSSL. Verify only:
// no private key, no certificate store and no network is ever touched.
#pragma once

#include <cstdint>
#include <span>

#include "core/sha2.h"

namespace mv::io {

enum class key_kind : std::uint8_t { none, p256, p384, p521, rsa };
enum class signature_scheme : std::uint8_t {
  ecdsa,      // signature is r || s, each the curve's byte length
  rsa_pkcs1,  // RSASSA-PKCS1-v1_5
  rsa_pss,    // RSASSA-PSS, MGF1 with the same hash, salt as long as the hash
};

// Views into the caller's DER.
struct public_key {
  key_kind kind = key_kind::none;
  std::span<const std::uint8_t> point;     // EC: 0x04 || X || Y
  std::span<const std::uint8_t> pkcs1;     // RSA: the RSAPublicKey SEQUENCE
  std::span<const std::uint8_t> modulus;   // RSA: big-endian, no leading zero
  std::span<const std::uint8_t> exponent;  // RSA: big-endian, no leading zero
};

enum class signature_result : std::uint8_t {
  good,
  bad,
  unsupported,  // the OS cannot say (a key it will not take, a scheme it lacks)
};

using check_signature_fn = signature_result (*)(const public_key& key, signature_scheme scheme,
                                                core::sha2_kind hash, std::span<const std::uint8_t> digest,
                                                std::span<const std::uint8_t> signature) noexcept;

[[nodiscard]] signature_result check_signature(const public_key& key, signature_scheme scheme, core::sha2_kind hash,
                                               std::span<const std::uint8_t> digest,
                                               std::span<const std::uint8_t> signature) noexcept;

[[nodiscard]] constexpr std::size_t coordinate_bytes(key_kind k) noexcept {
  return k == key_kind::p256 ? 32 : k == key_kind::p384 ? 48 : k == key_kind::p521 ? 66 : 0;
}

}  // namespace mv::io
