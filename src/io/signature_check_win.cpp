// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// io/signature_check.h through BCrypt (CNG, in every Windows 10).
#include "io/signature_check.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <cstring>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace mv::io {
namespace {

struct algorithm {
  BCRYPT_ALG_HANDLE h = nullptr;
  ~algorithm() {
    if (h) ::BCryptCloseAlgorithmProvider(h, 0);
  }
};
struct key_handle {
  BCRYPT_KEY_HANDLE h = nullptr;
  ~key_handle() {
    if (h) ::BCryptDestroyKey(h);
  }
};

LPCWSTR hash_name(core::sha2_kind k) noexcept {
  return k == core::sha2_kind::sha256   ? BCRYPT_SHA256_ALGORITHM
         : k == core::sha2_kind::sha384 ? BCRYPT_SHA384_ALGORITHM
                                        : BCRYPT_SHA512_ALGORITHM;
}

// A fixed-size header, then the key's numbers.
template <class H>
std::vector<UCHAR> blob_of(const H& header, std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
  std::vector<UCHAR> out(sizeof(H) + a.size() + b.size());
  std::memcpy(out.data(), &header, sizeof(H));
  if (!a.empty()) std::memcpy(out.data() + sizeof(H), a.data(), a.size());
  if (!b.empty()) std::memcpy(out.data() + sizeof(H) + a.size(), b.data(), b.size());
  return out;
}

}  // namespace

signature_result check_signature(const public_key& key, signature_scheme scheme, core::sha2_kind hash,
                                 std::span<const std::uint8_t> digest,
                                 std::span<const std::uint8_t> signature) noexcept {
  try {
    const bool rsa = key.kind == key_kind::rsa;
    if (key.kind == key_kind::none || rsa != (scheme != signature_scheme::ecdsa)) return signature_result::unsupported;
    if (digest.size() != core::sha2_size(hash)) return signature_result::bad;
    LPCWSTR name = BCRYPT_RSA_ALGORITHM;
    LPCWSTR blob_type = BCRYPT_RSAPUBLIC_BLOB;
    std::vector<UCHAR> blob;
    if (rsa) {
      if (key.modulus.empty() || key.exponent.empty()) return signature_result::unsupported;
      BCRYPT_RSAKEY_BLOB h{};
      h.Magic = BCRYPT_RSAPUBLIC_MAGIC;
      h.BitLength = static_cast<ULONG>(key.modulus.size() * 8);
      h.cbPublicExp = static_cast<ULONG>(key.exponent.size());
      h.cbModulus = static_cast<ULONG>(key.modulus.size());
      blob = blob_of(h, key.exponent, key.modulus);
      if (signature.size() != key.modulus.size()) return signature_result::bad;
    } else {
      const std::size_t n = coordinate_bytes(key.kind);
      if (key.point.size() != 1 + 2 * n || key.point[0] != 0x04) return signature_result::unsupported;
      if (signature.size() != 2 * n) return signature_result::bad;
      BCRYPT_ECCKEY_BLOB h{};
      h.cbKey = static_cast<ULONG>(n);
      if (key.kind == key_kind::p256) {
        name = BCRYPT_ECDSA_P256_ALGORITHM;
        h.dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
      } else if (key.kind == key_kind::p384) {
        name = BCRYPT_ECDSA_P384_ALGORITHM;
        h.dwMagic = BCRYPT_ECDSA_PUBLIC_P384_MAGIC;
      } else {
        name = BCRYPT_ECDSA_P521_ALGORITHM;
        h.dwMagic = BCRYPT_ECDSA_PUBLIC_P521_MAGIC;
      }
      blob_type = BCRYPT_ECCPUBLIC_BLOB;
      blob = blob_of(h, key.point.subspan(1), {});
    }
    algorithm alg;
    if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg.h, name, nullptr, 0))) return signature_result::unsupported;
    key_handle k;
    if (!BCRYPT_SUCCESS(::BCryptImportKeyPair(alg.h, nullptr, blob_type, &k.h, blob.data(),
                                              static_cast<ULONG>(blob.size()), 0))) {
      return signature_result::unsupported;
    }
    BCRYPT_PKCS1_PADDING_INFO pkcs1{hash_name(hash)};
    BCRYPT_PSS_PADDING_INFO pss{hash_name(hash), static_cast<ULONG>(digest.size())};
    void* padding = scheme == signature_scheme::rsa_pkcs1 ? static_cast<void*>(&pkcs1)
                    : scheme == signature_scheme::rsa_pss ? static_cast<void*>(&pss)
                                                          : nullptr;
    const ULONG flags = scheme == signature_scheme::rsa_pkcs1 ? BCRYPT_PAD_PKCS1
                        : scheme == signature_scheme::rsa_pss ? BCRYPT_PAD_PSS
                                                              : 0;
    const NTSTATUS s = ::BCryptVerifySignature(k.h, padding, const_cast<PUCHAR>(digest.data()),
                                               static_cast<ULONG>(digest.size()), const_cast<PUCHAR>(signature.data()),
                                               static_cast<ULONG>(signature.size()), flags);
    if (BCRYPT_SUCCESS(s)) return signature_result::good;
    constexpr NTSTATUS kInvalidSignature = static_cast<NTSTATUS>(0xC000A000L);  // STATUS_INVALID_SIGNATURE
    return s == kInvalidSignature ? signature_result::bad : signature_result::unsupported;
  } catch (...) {
    return signature_result::unsupported;
  }
}

}  // namespace mv::io
