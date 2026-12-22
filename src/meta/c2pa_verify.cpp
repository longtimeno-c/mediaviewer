// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "meta/c2pa_verify.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "meta/c2pa_parse.h"
#include "meta/parse.h"

namespace mv::meta::c2pa {
namespace {

using namespace parse::c2pa_detail;
namespace util = parse::util;
using core::sha2_kind;

constexpr std::size_t kMaxCerts = 10;
constexpr std::size_t kMaxExclusions = 64;
constexpr std::size_t kMaxSignerChars = 64;

bytes raw(std::string_view s) noexcept { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }
bool same(bytes a, bytes b) noexcept { return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin()); }

std::optional<sha2_kind> hash_named(std::string_view n) noexcept {
  if (n == "sha256") return sha2_kind::sha256;
  if (n == "sha384") return sha2_kind::sha384;
  if (n == "sha512") return sha2_kind::sha512;
  return std::nullopt;
}

// ---- Where the credentials sit in the file --------------------------------------

struct range {
  std::uint64_t at = 0, end = 0;
};
struct store_in_file {
  std::vector<std::uint8_t> jumbf;
  std::vector<range> carriers;  // the segments or chunks that may be left out of the hash
  bool supported = false;
  bool several = false;  // more than one PNG store: no telling which the reader should believe
};

store_in_file find_store(bytes f) {
  store_in_file out;
  if (f.size() >= 4 && f[0] == 0xFF && f[1] == 0xD8) {
    out.supported = true;
    out.jumbf = parse::jpeg_jumbf(f);
    std::size_t at = 2;
    for (int guard = 0; guard < 4096 && util::has(f, at, 4); ++guard) {
      if (f[at] != 0xFF) break;
      const std::uint8_t marker = f[at + 1];
      if (marker == 0xFF) {
        ++at;
        continue;
      }
      if (marker == 0xD9 || marker == 0xDA) break;
      if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
        at += 2;
        continue;
      }
      const std::size_t len = util::be16(f, at + 2);
      if (len < 2 || !util::has(f, at + 2, len)) break;
      if (marker == 0xEB && len >= 4 && f[at + 4] == 'J' && f[at + 5] == 'P') out.carriers.push_back({at, at + 2 + len});
      at += 2 + len;
    }
    return out;
  }
  static constexpr std::uint8_t kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (f.size() >= 8 && std::memcmp(f.data(), kPng, 8) == 0) {
    out.supported = true;
    std::size_t at = 8;
    for (int guard = 0; guard < 100000 && util::has(f, at, 12); ++guard) {
      const std::size_t len = util::be32(f, at);
      if (!util::has(f, at, len) || !util::has(f, at + len, 12)) break;
      if (util::fourcc_is(f, at + 4, "caBX")) {
        out.several = !out.carriers.empty();
        if (!out.several) {
          const bytes d = f.subspan(at + 8, len);
          out.jumbf.assign(d.begin(), d.end());
        }
        out.carriers.push_back({at, at + 12 + len});
      }
      if (util::fourcc_is(f, at + 4, "IEND")) break;
      at += 12 + len;
    }
  }
  return out;
}

// ---- X.509 ----------------------------------------------------------------------

// One element with its own header, as it was hashed or compared.
bool der_raw(bytes b, std::size_t& at, der& d, bytes& whole) noexcept {
  const std::size_t from = at;
  if (!der_next(b, at, d)) return false;
  whole = b.subspan(from, at - from);
  return true;
}

bool oid_is(bytes content, std::initializer_list<std::uint8_t> oid) noexcept {
  return content.size() == oid.size() && std::equal(oid.begin(), oid.end(), content.begin());
}

struct sig_algorithm {
  io::signature_scheme scheme = io::signature_scheme::ecdsa;
  sha2_kind hash = sha2_kind::sha256;
};

std::optional<sha2_kind> hash_of_oid(bytes oid) noexcept {
  if (oid_is(oid, {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01})) return sha2_kind::sha256;
  if (oid_is(oid, {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02})) return sha2_kind::sha384;
  if (oid_is(oid, {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03})) return sha2_kind::sha512;
  return std::nullopt;
}

// AlgorithmIdentifier's content. SHA-1 and Ed25519 are not taken.
std::optional<sig_algorithm> signature_algorithm(bytes content) noexcept {
  std::size_t at = 0;
  der oid;
  if (!der_next(content, at, oid) || oid.tag != 0x06) return std::nullopt;
  const bytes o = oid.content;
  using enum io::signature_scheme;
  if (oid_is(o, {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02})) return sig_algorithm{ecdsa, sha2_kind::sha256};
  if (oid_is(o, {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x03})) return sig_algorithm{ecdsa, sha2_kind::sha384};
  if (oid_is(o, {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x04})) return sig_algorithm{ecdsa, sha2_kind::sha512};
  if (o.size() != 9 || !oid_is(o.first(8), {0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01})) return std::nullopt;
  if (o[8] == 0x0B) return sig_algorithm{rsa_pkcs1, sha2_kind::sha256};
  if (o[8] == 0x0C) return sig_algorithm{rsa_pkcs1, sha2_kind::sha384};
  if (o[8] == 0x0D) return sig_algorithm{rsa_pkcs1, sha2_kind::sha512};
  if (o[8] != 0x0A) return std::nullopt;
  // RSASSA-PSS: the hash is parameter [0] (absent means SHA-1).
  der params, h, id, hash_oid;
  if (!der_next(content, at, params) || params.tag != 0x30) return std::nullopt;
  at = 0;
  if (!der_next(params.content, at, h) || h.tag != 0xA0) return std::nullopt;
  at = 0;
  if (!der_next(h.content, at, id) || id.tag != 0x30) return std::nullopt;
  at = 0;
  if (!der_next(id.content, at, hash_oid) || hash_oid.tag != 0x06) return std::nullopt;
  const auto k = hash_of_oid(hash_oid.content);
  // The port takes MGF1 with the same hash and a salt as long: anything else is
  // not this function's to judge.
  der mgf, mgf_id, mgf_oid, mgf_hash, salt, salt_int;
  at = 0;
  (void)der_next(params.content, at, h);
  if (!k || !der_next(params.content, at, mgf) || mgf.tag != 0xA1 || !der_next(params.content, at, salt) ||
      salt.tag != 0xA2) {
    return std::nullopt;
  }
  at = 0;
  if (!der_next(mgf.content, at, mgf_id) || mgf_id.tag != 0x30) return std::nullopt;
  at = 0;
  if (!der_next(mgf_id.content, at, mgf_oid) ||
      !oid_is(mgf_oid.content, {0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x08}) ||
      !der_next(mgf_id.content, at, mgf_hash) || mgf_hash.tag != 0x30) {
    return std::nullopt;
  }
  at = 0;
  if (!der_next(mgf_hash.content, at, hash_oid) || hash_of_oid(hash_oid.content) != k) return std::nullopt;
  at = 0;
  if (!der_next(salt.content, at, salt_int) || salt_int.tag != 0x02 || salt_int.content.size() != 1 ||
      salt_int.content[0] != core::sha2_size(*k)) {
    return std::nullopt;
  }
  return sig_algorithm{rsa_pss, *k};
}

bytes unsigned_int(bytes v) noexcept {
  while (v.size() > 1 && v[0] == 0) v = v.subspan(1);
  return v;
}

io::public_key read_key(bytes spki) noexcept {
  io::public_key k;
  std::size_t at = 0;
  der alg, bits, oid;
  if (!der_next(spki, at, alg) || alg.tag != 0x30 || !der_next(spki, at, bits) || bits.tag != 0x03 ||
      bits.content.size() < 2 || bits.content[0] != 0) {
    return k;
  }
  const bytes body = bits.content.subspan(1);
  at = 0;
  if (!der_next(alg.content, at, oid) || oid.tag != 0x06) return k;
  if (oid_is(oid.content, {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01})) {
    der curve;
    if (!der_next(alg.content, at, curve) || curve.tag != 0x06) return k;
    io::key_kind kind = io::key_kind::none;
    if (oid_is(curve.content, {0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07})) kind = io::key_kind::p256;
    if (oid_is(curve.content, {0x2B, 0x81, 0x04, 0x00, 0x22})) kind = io::key_kind::p384;
    if (oid_is(curve.content, {0x2B, 0x81, 0x04, 0x00, 0x23})) kind = io::key_kind::p521;
    if (kind == io::key_kind::none || body.size() != 1 + 2 * io::coordinate_bytes(kind) || body[0] != 0x04) return k;
    k.kind = kind;
    k.point = body;
    return k;
  }
  if (oid_is(oid.content, {0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01}) ||
      oid_is(oid.content, {0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0A})) {
    der seq, n, e;
    at = 0;
    if (!der_next(body, at, seq) || seq.tag != 0x30) return k;
    at = 0;
    if (!der_next(seq.content, at, n) || n.tag != 0x02 || !der_next(seq.content, at, e) || e.tag != 0x02) return k;
    const bytes modulus = unsigned_int(n.content), exponent = unsigned_int(e.content);
    // 2048 to 8192 bits: less is not a signature, more only burns time.
    if (modulus.size() < 256 || modulus.size() > 1024 || exponent.empty() || exponent.size() > 8) return k;
    k.kind = io::key_kind::rsa;
    k.pkcs1 = body;
    k.modulus = modulus;
    k.exponent = exponent;
  }
  return k;
}

// UTCTime / GeneralizedTime in Z as yyyymmddhhmmss; 0 when it is anything else.
std::int64_t read_time(const der& d) noexcept {
  const std::size_t digits = d.tag == 0x17 ? 12 : d.tag == 0x18 ? 14 : 0;
  if (digits == 0 || d.content.size() != digits + 1 || d.content[digits] != 'Z') return 0;
  std::int64_t v = 0;
  for (std::size_t i = 0; i < digits; ++i) {
    if (d.content[i] < '0' || d.content[i] > '9') return 0;
    v = v * 10 + (d.content[i] - '0');
  }
  if (digits == 12) v += (v / 10000000000 >= 50 ? 19 : 20) * 1000000000000;
  return v;
}

struct certificate {
  bytes whole, tbs, issuer, subject;  // raw elements
  bytes signature;
  std::optional<sig_algorithm> algorithm;
  io::public_key key;
  std::int64_t not_before = 0, not_after = 0;
  bool ca = false;
  std::int64_t path_length = -1;  // -1: no limit
  bool signs_claims = false;      // an extended key usage C2PA accepts
  bool may_sign = true;           // keyUsage, when stated: digitalSignature
  bool may_certify = true;        // and keyCertSign
  bool not_understood = false;    // a critical extension this does not know
};

void read_extensions(bytes list, certificate& c) noexcept {
  std::size_t at = 0;
  der seq, ext;
  if (!der_next(list, at, seq) || seq.tag != 0x30) return;
  at = 0;
  for (int guard = 0; guard < 64 && der_next(seq.content, at, ext); ++guard) {
    std::size_t in = 0;
    der oid, value;
    if (ext.tag != 0x30 || !der_next(ext.content, in, oid) || oid.tag != 0x06) continue;
    if (!der_next(ext.content, in, value)) continue;
    const bool critical = value.tag == 0x01 && value.content.size() == 1 && value.content[0] != 0;
    if (value.tag == 0x01 && !der_next(ext.content, in, value)) continue;
    const bool known = oid_is(oid.content, {0x55, 0x1D, 0x13}) || oid_is(oid.content, {0x55, 0x1D, 0x25}) ||
                       oid_is(oid.content, {0x55, 0x1D, 0x0F});
    if (critical && !known) c.not_understood = true;
    if (value.tag != 0x04) continue;
    std::size_t v = 0;
    der body;
    if (!der_next(value.content, v, body)) continue;
    if (oid_is(oid.content, {0x55, 0x1D, 0x0F})) {  // keyUsage: a BIT STRING
      const std::uint8_t bits = body.tag == 0x03 && body.content.size() >= 2 ? body.content[1] : 0;
      c.may_sign = (bits & 0x80) != 0;
      c.may_certify = (bits & 0x04) != 0;
      continue;
    }
    if (body.tag != 0x30) continue;
    std::size_t w = 0;
    der item;
    if (oid_is(oid.content, {0x55, 0x1D, 0x13})) {  // basicConstraints
      if (der_next(body.content, w, item) && item.tag == 0x01) {
        c.ca = item.content.size() == 1 && item.content[0] != 0;
        if (der_next(body.content, w, item) && item.tag == 0x02) {
          c.path_length = item.content.size() == 1 && item.content[0] < 0x80 ? item.content[0] : 0;
        }
      }
    } else if (oid_is(oid.content, {0x55, 0x1D, 0x25})) {  // extKeyUsage
      for (int g = 0; g < 32 && der_next(body.content, w, item); ++g) {
        if (oid_is(item.content, {0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x04}) ||              // email protection
            oid_is(item.content, {0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x24}) ||              // document signing
            oid_is(item.content, {0x2B, 0x06, 0x01, 0x04, 0x01, 0x83, 0xE8, 0x5E, 0x02, 0x01}) ||  // C2PA claims
            oid_is(item.content, {0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x4C, 0x3B, 0x01, 0x09})) {  // Microsoft C2PA signing
          c.signs_claims = true;
        }
      }
    }
  }
}

std::optional<certificate> read_cert(bytes b) noexcept {
  certificate c;
  std::size_t at = 0;
  der outer, tbs, alg, sig, f;
  bytes whole;
  if (!der_raw(b, at, outer, c.whole) || outer.tag != 0x30) return std::nullopt;
  at = 0;
  if (!der_raw(outer.content, at, tbs, c.tbs) || tbs.tag != 0x30 || !der_next(outer.content, at, alg) ||
      alg.tag != 0x30 || !der_next(outer.content, at, sig) || sig.tag != 0x03 || sig.content.size() < 2 ||
      sig.content[0] != 0) {
    return std::nullopt;
  }
  c.signature = sig.content.subspan(1);
  c.algorithm = signature_algorithm(alg.content);
  at = 0;
  if (!der_raw(tbs.content, at, f, whole)) return std::nullopt;
  if (f.tag == 0xA0 && !der_raw(tbs.content, at, f, whole)) return std::nullopt;  // version, then serial
  der inner, validity, spki;
  if (!der_next(tbs.content, at, inner) || !same(inner.content, alg.content)) return std::nullopt;
  if (!der_raw(tbs.content, at, f, c.issuer) || !der_next(tbs.content, at, validity) ||
      !der_raw(tbs.content, at, f, c.subject) || !der_next(tbs.content, at, spki)) {
    return std::nullopt;
  }
  std::size_t v = 0;
  if (der_next(validity.content, v, f)) c.not_before = read_time(f);
  if (der_next(validity.content, v, f)) c.not_after = read_time(f);
  c.key = read_key(spki.content);
  while (der_next(tbs.content, at, f)) {
    if (f.tag == 0xA3) read_extensions(f.content, c);
  }
  return c;
}

// An X.509 ECDSA signature is a SEQUENCE of two INTEGERs; the port takes r || s.
std::vector<std::uint8_t> fixed_ecdsa(bytes sig, std::size_t n) {
  std::size_t at = 0;
  der seq, r, s;
  if (!der_next(sig, at, seq) || seq.tag != 0x30) return {};
  at = 0;
  if (!der_next(seq.content, at, r) || r.tag != 0x02 || !der_next(seq.content, at, s) || s.tag != 0x02) return {};
  const bytes a = unsigned_int(r.content), b = unsigned_int(s.content);
  if (a.size() > n || b.size() > n) return {};
  std::vector<std::uint8_t> out(2 * n, 0);
  std::copy(a.begin(), a.end(), out.begin() + static_cast<std::ptrdiff_t>(n - a.size()));
  std::copy(b.begin(), b.end(), out.begin() + static_cast<std::ptrdiff_t>(2 * n - b.size()));
  return out;
}

io::signature_result signed_by(const certificate& c, const certificate& issuer, const verify_env& env) {
  if (!c.algorithm || issuer.key.kind == io::key_kind::none) return io::signature_result::unsupported;
  const auto digest = core::sha2_of(c.algorithm->hash, c.tbs);
  if (c.algorithm->scheme != io::signature_scheme::ecdsa) {
    return env.check(issuer.key, c.algorithm->scheme, c.algorithm->hash, digest, c.signature);
  }
  const std::size_t n = io::coordinate_bytes(issuer.key.kind);
  if (n == 0) return io::signature_result::bad;
  return env.check(issuer.key, c.algorithm->scheme, c.algorithm->hash, digest, fixed_ecdsa(c.signature, n));
}

issuer_state judge_issuer(const std::vector<certificate>& chain, const verify_env& env) {
  if ((env.anchors.empty() && env.signers.empty()) || chain.empty()) return issuer_state::not_checked;
  const auto in_date = [&](const certificate& c) {
    return c.not_before != 0 && c.not_after != 0 && env.now >= c.not_before && env.now <= c.not_after;
  };
  // The signature's own timestamp is not verified, so it cannot vouch for a
  // certificate that has run out since: that is "not checked", not "known".
  bool dated = true, blocked = false;
  if (!chain[0].signs_claims || chain[0].ca || !chain[0].may_sign) return issuer_state::unknown;
  for (const bytes s : env.signers) {
    if (!same(s, chain[0].whole)) continue;
    if (chain[0].not_understood) return issuer_state::not_checked;
    return in_date(chain[0]) ? issuer_state::known : issuer_state::not_checked;
  }
  for (std::size_t i = 0; i < chain.size(); ++i) {
    const certificate& c = chain[i];
    if (c.not_understood) return issuer_state::not_checked;
    dated = dated && in_date(c);
    bool root_dated = true;
    for (const bytes a : env.anchors) {
      bool known = same(a, c.whole);
      if (!known) {
        const auto root = read_cert(a);
        if (!root || !root->ca || !root->may_certify || !same(root->subject, c.issuer)) continue;
        if (root->path_length >= 0 && static_cast<std::int64_t>(i) > root->path_length) continue;
        const io::signature_result r = signed_by(c, *root, env);
        known = r == io::signature_result::good;
        root_dated = in_date(*root);
        blocked = blocked || r == io::signature_result::unsupported;
      }
      if (known) return dated && root_dated ? issuer_state::known : issuer_state::not_checked;
    }
    if (i + 1 == chain.size()) break;
    const certificate& up = chain[i + 1];
    if (!up.ca || !up.may_certify || !same(up.subject, c.issuer)) return issuer_state::unknown;
    if (up.path_length >= 0 && static_cast<std::int64_t>(i) > up.path_length) return issuer_state::unknown;
    const io::signature_result r = signed_by(c, up, env);
    if (r == io::signature_result::unsupported) return issuer_state::not_checked;
    if (r != io::signature_result::good) return issuer_state::unknown;
  }
  return blocked ? issuer_state::not_checked : issuer_state::unknown;
}

// ---- COSE_Sign1 -----------------------------------------------------------------

std::optional<sig_algorithm> cose_algorithm(const cbor* alg) noexcept {
  if (!alg || alg->untagged().t != cbor::type::nint) return std::nullopt;
  using enum io::signature_scheme;
  switch (alg->untagged().u) {  // -1 - n
    case 6: return sig_algorithm{ecdsa, sha2_kind::sha256};     // ES256, -7
    case 34: return sig_algorithm{ecdsa, sha2_kind::sha384};    // ES384, -35
    case 35: return sig_algorithm{ecdsa, sha2_kind::sha512};    // ES512, -36
    case 36: return sig_algorithm{rsa_pss, sha2_kind::sha256};  // PS256, -37
    case 37: return sig_algorithm{rsa_pss, sha2_kind::sha384};  // PS384, -38
    case 38: return sig_algorithm{rsa_pss, sha2_kind::sha512};  // PS512, -39
    default: return std::nullopt;                               // EdDSA and the rest
  }
}

void cbor_bytes_head(core::sha2& h, std::uint64_t n) noexcept {
  std::uint8_t b[9] = {0x5B};
  std::size_t len = 9;
  if (n < 24) {
    b[0] = static_cast<std::uint8_t>(0x40 | n);
    len = 1;
  } else {
    const int size = n < 0x100 ? 1 : n < 0x10000 ? 2 : n < 0x100000000 ? 4 : 8;
    b[0] = static_cast<std::uint8_t>(size == 1 ? 0x58 : size == 2 ? 0x59 : size == 4 ? 0x5A : 0x5B);
    for (int i = 0; i < size; ++i) b[1 + i] = static_cast<std::uint8_t>(n >> (8 * (size - 1 - i)));
    len = static_cast<std::size_t>(size) + 1;
  }
  h.update({b, len});
}

struct signature_check {
  io::signature_result result = io::signature_result::unsupported;
  std::vector<certificate> chain;
  const char* why = "its signature can't be read";
};

signature_check check_claim(bytes signature_box, bytes claim, const verify_env& env) {
  signature_check out;
  cbor c, protected_map;
  if (!decode_cbor(signature_box, c)) return out;
  if (c.t == cbor::type::tag && c.u != 18) return out;  // COSE_Sign1, tagged or bare
  const cbor& s = c.untagged();
  if (s.t != cbor::type::array || s.items.size() != 4) return out;
  const cbor &prot = s.items[0].untagged(), &payload = s.items[2].untagged(), &sig = s.items[3].untagged();
  if (prot.t != cbor::type::bytes || sig.t != cbor::type::bytes || !decode_cbor(raw(prot.s), protected_map)) return out;
  if (const cbor* chain = x5chain_of(protected_map, s.items[1].untagged())) {
    const cbor& ch = chain->untagged();
    const auto add = [&](const cbor& one) {
      if (one.untagged().t != cbor::type::bytes || out.chain.size() >= kMaxCerts) return false;
      auto cert = read_cert(raw(one.untagged().s));
      if (!cert) return false;
      out.chain.push_back(*cert);
      return true;
    };
    if (ch.t == cbor::type::bytes) (void)add(ch);
    else if (ch.t == cbor::type::array) {
      for (const cbor& one : ch.items) {
        if (!add(one)) break;
      }
    }
  }
  if (out.chain.empty()) {
    out.why = "its certificate can't be read";
    return out;
  }
  // Any certificate with the same key could have been put there since, under
  // any name.
  if (!protected_map.get(33) && !protected_map.get("x5chain")) {
    out.why = "its signature doesn't cover who signed it";
    return out;
  }
  const bool detached = payload.t == cbor::type::simple && payload.u == 22;  // null
  if (!detached && payload.t != cbor::type::bytes) return out;
  // Detached in C2PA; an embedded payload must be the claim itself.
  if (payload.t == cbor::type::bytes && !same(raw(payload.s), claim)) {
    out.result = io::signature_result::bad;
    return out;
  }
  const auto alg = cose_algorithm(protected_map.get(1));
  if (!alg) {
    out.why = "it uses a kind of signature MediaViewer doesn't check";
    return out;
  }
  // Some old writers stored ECDSA's DER form: a wrong length is not a forgery.
  if (const std::size_t n = io::coordinate_bytes(out.chain[0].key.kind);
      alg->scheme == io::signature_scheme::ecdsa && sig.s.size() != 2 * n) {
    out.why = "it uses a kind of signature MediaViewer doesn't check";
    return out;
  }
  // Sig_structure: ["Signature1", protected, external_aad (empty), payload].
  core::sha2 h(alg->hash);
  static constexpr std::uint8_t kHead[] = {0x84, 0x6A, 'S', 'i', 'g', 'n', 'a', 't', 'u', 'r', 'e', '1'};
  h.update(kHead);
  cbor_bytes_head(h, prot.s.size());
  h.update(raw(prot.s));
  cbor_bytes_head(h, 0);
  cbor_bytes_head(h, claim.size());
  h.update(claim);
  out.result = env.check(out.chain[0].key, alg->scheme, alg->hash, h.finish(), raw(sig.s));
  out.why = "it uses a kind of signature MediaViewer doesn't check";
  return out;
}

// ---- Assertions and the file's own bytes ------------------------------------------

struct assertion {
  std::string label;
  bytes body;  // the superbox's content: what the claim hashes
  bytes cbor_content;
};

struct manifest_box {
  std::string label;
  bytes body;  // the superbox's content: what an ingredient's reference hashes
  std::vector<assertion> assertions;
  bytes claim, signature;
  bool whole = true;  // false: a cap dropped part of it, or two claims were found
};

// In store order; the last is the active one, as read_c2pa takes it. `whole` is
// false when a cap was reached: then nothing may be concluded, least of all
// that the file was changed.
std::vector<manifest_box> read_manifests(bytes jumbf, bool& whole) {
  whole = true;
  std::size_t at = 0;
  box store;
  superbox s;
  if (!next_box(jumbf, at, store) || store.type != code("jumb") || !read_superbox(store.payload, s) ||
      s.label != "c2pa") {
    return {};
  }
  std::vector<manifest_box> out;
  if (s.cut) whole = false;
  for (const box& b : s.content) {
    if (b.type != code("jumb")) continue;
    if (out.size() >= kMaxManifests) {
      whole = false;
      break;
    }
    superbox m;
    if (!read_superbox(b.payload, m)) continue;
    manifest_box a;
    a.label = m.label;
    a.body = b.payload;
    a.whole = !m.cut;
    for (const box& cb : m.content) {
      superbox child;
      if (cb.type != code("jumb") || !read_superbox(cb.payload, child)) continue;
      const auto content = [&]() -> bytes {
        for (const box& x : child.content) {
          if (x.type == code("cbor")) return x.payload;
        }
        return {};
      };
      if (child.label == "c2pa.assertions") {
        if (!a.assertions.empty() || child.cut) a.whole = false;
        for (const box& ab : child.content) {
          superbox as;
          if (ab.type != code("jumb") || !read_superbox(ab.payload, as)) {
            a.whole = false;
            continue;
          }
          if (as.cut) a.whole = false;
          assertion one{as.label, ab.payload, {}};
          for (const box& x : as.content) {
            if (x.type == code("cbor") && one.cbor_content.empty()) one.cbor_content = x.payload;
          }
          a.assertions.push_back(std::move(one));
        }
      } else if (child.label.rfind("c2pa.claim", 0) == 0) {
        if (!a.claim.empty()) a.whole = false;
        a.claim = content();
      } else if (child.label == "c2pa.signature") {
        if (!a.signature.empty()) a.whole = false;
        a.signature = content();
      }
    }
    out.push_back(std::move(a));
  }
  return out;
}

enum class step : std::uint8_t { good, bad, unsure };

// Every assertion the claim lists is there with the hash it holds, and no other is.
step check_assertions(const manifest_box& m, const cbor& claim) {
  std::vector<bool> listed(m.assertions.size(), false);
  bool any = false, unsure = false;
  const std::string_view fallback = claim.get("alg") ? claim.get("alg")->text() : "sha256";
  const std::string own = "/c2pa/" + m.label + "/";
  for (const char* key : {"assertions", "created_assertions", "gathered_assertions"}) {
    const cbor* list = claim.get(key);
    if (!list || list->untagged().t != cbor::type::array) continue;
    for (const cbor& ref0 : list->untagged().items) {
      const cbor& ref = ref0.untagged();
      const cbor* hash = ref.get("hash");
      std::string_view url = ref.get("url") ? ref.get("url")->text() : std::string_view{};
      if (url.empty() || !hash || hash->untagged().t != cbor::type::bytes) return step::unsure;
      any = true;
      constexpr std::string_view kSelf = "self#jumbf=", kStore = "c2pa.assertions/";
      if (url.substr(0, kSelf.size()) != kSelf) return step::unsure;
      url.remove_prefix(kSelf.size());
      if (url.substr(0, own.size()) == own) url.remove_prefix(own.size());
      if (url.substr(0, kStore.size()) != kStore) return step::unsure;  // not a form this knows
      url.remove_prefix(kStore.size());
      const auto kind = hash_named(ref.get("alg") ? ref.get("alg")->text() : fallback);
      if (!kind) {
        unsure = true;
      }
      bool found = false;
      for (std::size_t i = 0; i < m.assertions.size(); ++i) {
        if (m.assertions[i].label != url) continue;
        if (found) return step::bad;  // two under one name: one of them is not the signed one
        if (listed[i]) return step::unsure;  // listed twice: nothing real does, and each costs a hash
        found = true;
        listed[i] = true;
        if (kind && !same(core::sha2_of(*kind, m.assertions[i].body), raw(hash->untagged().s))) return step::bad;
      }
      if (!found) return step::bad;
    }
  }
  if (!any) return step::unsure;
  if (std::find(listed.begin(), listed.end(), false) != listed.end()) return step::bad;
  return unsure ? step::unsure : step::good;
}

struct binding_result {
  step s = step::unsure;
  const char* why = "";
};

// Every earlier manifest in the store (an ingredient's: the pane reads its AI
// source too) is the one a signed ingredient assertion names by hash, starting
// from the active manifest. A mismatch is "not confirmed", not "changed": an
// earlier manifest may be redacted by the rules, and old writers hashed it
// differently.
bool earlier_confirmed(const std::vector<manifest_box>& all) {
  std::vector<bool> vouched(all.size(), false);
  std::vector<std::size_t> todo{all.size() - 1};
  // Each manifest is hashed once per algorithm, however many references name it.
  std::vector<std::array<std::vector<std::uint8_t>, 3>> digests(all.size());
  vouched.back() = true;
  while (!todo.empty()) {
    const manifest_box& m = all[todo.back()];
    todo.pop_back();
    for (const assertion& a : m.assertions) {
      cbor c;
      if (a.label.rfind("c2pa.ingredient", 0) != 0 || !decode_cbor(a.cbor_content, c)) continue;
      for (const char* key : {"activeManifest", "c2pa_manifest"}) {
        const cbor* ref0 = c.untagged().get(key);
        if (!ref0) continue;
        const cbor& ref = ref0->untagged();
        const cbor *url = ref.get("url"), *hash = ref.get("hash"), *alg = ref.get("alg");
        const auto kind = hash_named(alg ? alg->text() : "sha256");
        if (!url || !hash || hash->untagged().t != cbor::type::bytes || !kind) continue;
        for (std::size_t i = 0; i < all.size(); ++i) {
          if (vouched[i] || url->text() != "self#jumbf=/c2pa/" + all[i].label) continue;
          auto& digest = digests[i][static_cast<std::size_t>(*kind)];
          if (digest.empty()) digest = core::sha2_of(*kind, all[i].body);
          if (!same(digest, raw(hash->untagged().s))) continue;
          vouched[i] = true;
          todo.push_back(i);
        }
      }
    }
  }
  return std::find(vouched.begin(), vouched.end(), false) == vouched.end();
}

binding_result check_binding(const manifest_box& m, const cbor& claim, bytes file,
                             const std::vector<range>& carriers, const verify_env& env) {
  const assertion* data = nullptr;
  bool other = false;
  for (const assertion& a : m.assertions) {
    if (a.label == "c2pa.hash.data") data = &a;
    else if (a.label.rfind("c2pa.hash.", 0) == 0) other = true;
  }
  if (!data || other) {
    return {step::unsure, other ? "it ties itself to the file in a way MediaViewer doesn't check"
                                : "it isn't tied to the file's contents"};
  }
  cbor c;
  if (!decode_cbor(data->cbor_content, c)) return {step::unsure, "its record of the file can't be read"};
  const cbor& d = c.untagged();
  const cbor* hash = d.get("hash");
  std::string_view name = d.get("alg") ? d.get("alg")->text() : std::string_view{};
  if (name.empty()) name = claim.get("alg") ? claim.get("alg")->text() : "sha256";
  const auto kind = hash_named(name);
  if (!hash || hash->untagged().t != cbor::type::bytes || !kind) {
    return {step::unsure, "its record of the file can't be read"};
  }
  std::vector<range> skip;
  if (const cbor* ex = d.get("exclusions"); ex && ex->untagged().t == cbor::type::array) {
    if (ex->untagged().items.size() > kMaxExclusions) return {step::unsure, "its record of the file can't be read"};
    for (const cbor& e0 : ex->untagged().items) {
      const cbor& e = e0.untagged();
      const cbor *start = e.get("start"), *length = e.get("length");
      if (!start || !length || start->untagged().t != cbor::type::uint || length->untagged().t != cbor::type::uint) {
        return {step::unsure, "its record of the file can't be read"};
      }
      const std::uint64_t from = start->untagged().u, n = length->untagged().u;
      // A range the file is too short for: the file is not the one signed.
      if (from > file.size() || n > file.size() - from) return {step::bad, ""};
      if (n > 0) skip.push_back({from, from + n});
    }
  }
  std::sort(skip.begin(), skip.end(), [](const range& a, const range& b) { return a.at < b.at; });
  core::sha2 h(*kind);
  std::uint64_t at = 0;
  const auto hash_to = [&](std::uint64_t end) {
    for (; at < end; at += std::min<std::uint64_t>(end - at, 1 << 20)) {
      if (env.stop && env.stop()) return false;
      h.update(file.subspan(static_cast<std::size_t>(at),
                            static_cast<std::size_t>(std::min<std::uint64_t>(end - at, 1 << 20))));
    }
    return true;
  };
  for (const range& r : skip) {
    if (r.at < at) return {step::unsure, "its record of the file can't be read"};
    if (!hash_to(r.at)) return {step::unsure, "stopped"};
    at = r.end;
  }
  if (!hash_to(file.size())) return {step::unsure, "stopped"};
  if (!same(h.finish(), raw(hash->untagged().s))) return {step::bad, ""};
  // It matches. But bytes left out of the hash could hold anything: only the
  // credentials' own segments may be.
  for (const range& r : skip) {
    std::uint64_t covered = r.at;
    for (const range& k : carriers) {
      if (k.at <= covered && k.end > covered) covered = k.end;
    }
    if (covered < r.end) return {step::unsure, "it leaves part of the file out of what it signed"};
  }
  return {step::good, ""};
}

}  // namespace

verdict verify_credentials(std::span<const std::uint8_t> file, const verify_env& env) noexcept {
  verdict v;
  try {
    const store_in_file in = find_store(file);
    if (!in.supported || in.jumbf.empty()) return v;
    v.what = outcome::unchecked;
    v.reason = "the credentials are damaged or can't be read";
    if (in.several) {
      v.reason = "it holds more than one set of credentials";
      return v;
    }
    bool whole = true;
    const std::vector<manifest_box> manifests = read_manifests(in.jumbf, whole);
    const manifest_box* m = manifests.empty() ? nullptr : &manifests.back();
    if (m && (!whole || !m->whole)) {
      v.reason = "the credentials are too large or damaged";
      return v;
    }
    cbor claim0;
    if (!m || m->claim.empty() || m->signature.empty() || !env.check || !decode_cbor(m->claim, claim0)) return v;
    const cbor& claim = claim0.untagged();
    if (claim.t != cbor::type::map) return v;

    const signature_check sig = check_claim(m->signature, m->claim, env);
    if (!sig.chain.empty()) v.signer = parse::certificate_signer(sig.chain[0].whole);
    const step listed = check_assertions(*m, claim);
    const binding_result bound = check_binding(*m, claim, file, in.carriers, env);

    if (bound.s == step::bad) {
      v.what = outcome::changed;
      v.reason = "the file is not as it was signed";
    } else if (sig.result == io::signature_result::bad || listed == step::bad) {
      v.what = outcome::changed;
      v.reason = "the credentials themselves were altered";
    } else if (listed == step::unsure) {
      // The reason above stands.
    } else if (sig.result != io::signature_result::good) {
      v.reason = sig.why;
    } else if (bound.s == step::unsure) {
      v.reason = bound.why;
    } else if (!earlier_confirmed(manifests)) {
      v.reason = "the earlier credentials inside it can't be confirmed";
    } else {
      v.what = outcome::matches;
      v.reason.clear();
      v.issuer = judge_issuer(sig.chain, env);
    }
  } catch (...) {
    v.what = outcome::unchecked;
    v.reason = "out of memory";  // short enough not to allocate
  }
  return v;
}

issuer_state judge_chain(std::span<const std::span<const std::uint8_t>> chain, const verify_env& env) noexcept {
  try {
    std::vector<certificate> certs;
    for (const bytes b : chain) {
      auto c = read_cert(b);
      if (!c) return issuer_state::unknown;
      certs.push_back(std::move(*c));
    }
    return judge_issuer(certs, env);
  } catch (...) {
    return issuer_state::not_checked;
  }
}

bool usable_anchor(std::span<const std::uint8_t> der) noexcept {
  try {
    const auto c = read_cert(der);
    return c && c->ca && c->may_certify && !c->not_understood && c->algorithm &&
           c->key.kind != io::key_kind::none;
  } catch (...) {
    return false;
  }
}

namespace {

// A certificate's name is whatever its maker typed: quoted, on one line, with
// nothing that could pass for the rest of the sentence or turn it around.
std::string quoted(std::string_view name) {
  std::string out;
  std::size_t chars = 0;
  bool space = false;
  for (std::size_t i = 0; i < name.size();) {
    const auto c = static_cast<std::uint8_t>(name[i]);
    const std::size_t n = std::min<std::size_t>(c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4, name.size() - i);
    const std::string_view one = name.substr(i, n);
    i += n;
    const auto at = [&](std::size_t k) { return k < n ? static_cast<std::uint8_t>(one[k]) : std::uint8_t{0}; };
    const bool control = c < 0x20 || c == 0x7F || (c == 0xC2 && at(1) < 0xA0) || one == "\xD8\x9C" ||  // C0, C1, ALM
                         (c == 0xE2 && at(1) == 0x80 && (at(2) >= 0x8B && at(2) <= 0x8F)) ||            // zero width
                         (c == 0xE2 && at(1) == 0x80 && (at(2) >= 0xA8 && at(2) <= 0xAE)) ||            // breaks, bidi
                         (c == 0xE2 && at(1) == 0x81 && at(2) >= 0xA0 && at(2) <= 0xAF) || one == "\xEF\xBB\xBF";
    if (control || c == ' ') {
      space = !out.empty();
      continue;
    }
    if (chars >= kMaxSignerChars) {
      out += "\xE2\x80\xA6";
      break;
    }
    if (space) out += ' ';
    chars += space ? 2 : 1;
    space = false;
    const bool quote = c == '"' || one == "\xE2\x80\x9C" || one == "\xE2\x80\x9D";
    out += quote ? std::string_view("'") : one;
  }
  return out.empty() ? "an unnamed signer" : "\xE2\x80\x9C" + out + "\xE2\x80\x9D";
}

}  // namespace

std::string describe(const verdict& v) {
  switch (v.what) {
    case outcome::none: return {};
    case outcome::changed: return "Changed since signing: " + v.reason;
    case outcome::unchecked: return "Not checked: " + v.reason;
    case outcome::matches: break;
  }
  const std::string who = quoted(v.signer);
  std::string out = "Content matches its credentials \xC2\xB7 ";
  switch (v.issuer) {
    case issuer_state::known: return out + "issuer known \xC2\xB7 signed by " + who;
    case issuer_state::unknown: return out + "issuer unknown \xC2\xB7 signed as " + who;
    default: return out + "issuer not checked \xC2\xB7 signed as " + who;
  }
}

}  // namespace mv::meta::c2pa
