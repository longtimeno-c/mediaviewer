// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// io/signature_check.h through Security.framework (SecKeyVerifySignature).
#include "io/signature_check.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <array>
#include <vector>

namespace mv::io {
namespace {

template <class T>
struct cf {
  T ref = nullptr;
  explicit cf(T r) noexcept : ref(r) {}
  ~cf() {
    if (ref) CFRelease(ref);
  }
  cf(const cf&) = delete;
  cf& operator=(const cf&) = delete;
};

CFDataRef data_of(std::span<const std::uint8_t> b) {
  return CFDataCreate(kCFAllocatorDefault, b.data(), static_cast<CFIndex>(b.size()));
}

// r || s -> ECDSA-Sig-Value, which SecKey's X9.62 algorithms take.
std::vector<std::uint8_t> der_ecdsa(std::span<const std::uint8_t> rs) {
  const auto integer = [](std::span<const std::uint8_t> v, std::vector<std::uint8_t>& out) {
    while (v.size() > 1 && v[0] == 0) v = v.subspan(1);
    const bool pad = (v[0] & 0x80) != 0;
    out.push_back(0x02);
    out.push_back(static_cast<std::uint8_t>(v.size() + (pad ? 1 : 0)));  // at most 67
    if (pad) out.push_back(0);
    out.insert(out.end(), v.begin(), v.end());
  };
  std::vector<std::uint8_t> body;
  integer(rs.first(rs.size() / 2), body);
  integer(rs.subspan(rs.size() / 2), body);
  std::vector<std::uint8_t> out{0x30};
  if (body.size() >= 0x80) out.push_back(0x81);
  out.push_back(static_cast<std::uint8_t>(body.size()));
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

SecKeyAlgorithm algorithm_of(signature_scheme scheme, core::sha2_kind hash) {
  const auto pick = [hash](SecKeyAlgorithm a, SecKeyAlgorithm b, SecKeyAlgorithm c) {
    return hash == core::sha2_kind::sha256 ? a : hash == core::sha2_kind::sha384 ? b : c;
  };
  switch (scheme) {
    case signature_scheme::ecdsa:
      return pick(kSecKeyAlgorithmECDSASignatureDigestX962SHA256, kSecKeyAlgorithmECDSASignatureDigestX962SHA384,
                  kSecKeyAlgorithmECDSASignatureDigestX962SHA512);
    case signature_scheme::rsa_pkcs1:
      return pick(kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256, kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA384,
                  kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA512);
    default:
      return pick(kSecKeyAlgorithmRSASignatureDigestPSSSHA256, kSecKeyAlgorithmRSASignatureDigestPSSSHA384,
                  kSecKeyAlgorithmRSASignatureDigestPSSSHA512);
  }
}

}  // namespace

signature_result check_signature(const public_key& key, signature_scheme scheme, core::sha2_kind hash,
                                 std::span<const std::uint8_t> digest,
                                 std::span<const std::uint8_t> signature) noexcept {
  try {
    const bool rsa = key.kind == key_kind::rsa;
    if (key.kind == key_kind::none || rsa != (scheme != signature_scheme::ecdsa)) return signature_result::unsupported;
    if (digest.size() != core::sha2_size(hash)) return signature_result::bad;
    if (!rsa && signature.size() != 2 * coordinate_bytes(key.kind)) return signature_result::bad;
    const std::array<const void*, 2> names{kSecAttrKeyType, kSecAttrKeyClass};
    const std::array<const void*, 2> values{rsa ? kSecAttrKeyTypeRSA : kSecAttrKeyTypeECSECPrimeRandom,
                                            kSecAttrKeyClassPublic};
    const cf<CFDictionaryRef> attributes(CFDictionaryCreate(kCFAllocatorDefault, const_cast<const void**>(names.data()),
                                                            const_cast<const void**>(values.data()), 2,
                                                            &kCFTypeDictionaryKeyCallBacks,
                                                            &kCFTypeDictionaryValueCallBacks));
    const cf<CFDataRef> key_data(data_of(rsa ? key.pkcs1 : key.point));
    const cf<CFDataRef> digest_data(data_of(digest));
    const cf<CFDataRef> sig_data(rsa ? data_of(signature) : data_of(der_ecdsa(signature)));
    if (!attributes.ref || !key_data.ref || !digest_data.ref || !sig_data.ref) return signature_result::unsupported;
    const cf<SecKeyRef> sec(SecKeyCreateWithData(key_data.ref, attributes.ref, nullptr));
    if (!sec.ref) return signature_result::unsupported;
    const SecKeyAlgorithm algorithm = algorithm_of(scheme, hash);
    if (!SecKeyIsAlgorithmSupported(sec.ref, kSecKeyOperationTypeVerify, algorithm)) {
      return signature_result::unsupported;
    }
    return SecKeyVerifySignature(sec.ref, algorithm, digest_data.ref, sig_data.ref, nullptr) ? signature_result::good
                                                                                             : signature_result::bad;
  } catch (...) {
    return signature_result::unsupported;
  }
}

}  // namespace mv::io
