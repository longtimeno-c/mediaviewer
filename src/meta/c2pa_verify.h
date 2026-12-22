// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #605: does a file still match its Content Credentials (docs/design/06 "Checking
// Content Credentials")? Offline, always: no OCSP, no certificate or manifest is
// ever fetched. What is checked, for the active manifest of a JPEG or PNG:
//   1. the claim's COSE_Sign1 signature, with the key of the certificate it carries;
//   2. every assertion against the hash the signed claim holds for it, and that
//      none is missing or added;
//   3. the file's bytes against c2pa.hash.data, outside its exclusion ranges,
//      which may cover nothing but the credentials themselves;
//   4. every earlier manifest in the store, against the hash the signed ingredient holds;
//   5. the certificate chain, up to an anchor the caller passes.
// What cannot be checked is said to be unchecked, never guessed at.
//
// Pure: bytes in, verdict out. The signature maths is the caller's function
// (io::check_signature), so mv_meta_parse and its fuzzer link no platform crypto.
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include "io/signature_check.h"

namespace mv::meta::c2pa {

enum class outcome : std::uint8_t {
  none,       // no Content Credentials
  matches,    // signature, assertions and file bytes all agree
  changed,    // one of them does not
  unchecked,  // `reason` says why
};
enum class issuer_state : std::uint8_t {
  not_checked,  // no trust list, or the certificate is outside its dates today
  known,        // chains to an anchor
  unknown,      // does not
};

struct verdict {
  outcome what = outcome::none;
  issuer_state issuer = issuer_state::not_checked;
  std::string signer;  // the signing certificate's organisation, else its name; as it states it
  std::string reason;  // changed / unchecked: a few plain words
};

struct verify_env {
  io::check_signature_fn check = nullptr;
  std::span<const std::span<const std::uint8_t>> anchors;  // DER certificates
  std::int64_t now = 0;                                    // UTC as yyyymmddhhmmss
  std::function<bool()> stop;                              // asked between megabytes; true: give up, unchecked
};

// `file` is the whole file.
[[nodiscard]] verdict verify_credentials(std::span<const std::uint8_t> file, const verify_env& env) noexcept;

// One line for the pane's Credentials row and the AI badge's tooltip; empty for none.
[[nodiscard]] std::string describe(const verdict& v);

// Whether `der` can serve as a trust anchor here: a certificate authority whose
// key and signature algorithm this verifier handles. For the list's own test.
[[nodiscard]] bool usable_anchor(std::span<const std::uint8_t> der) noexcept;

// The bundled trust list: the C2PA's own (c2pa_trust_list.inc, CC BY 4.0;
// docs/design/12 2026-12-22). Refreshed with the app, never fetched.
[[nodiscard]] std::span<const std::span<const std::uint8_t>> trust_anchors() noexcept;

}  // namespace mv::meta::c2pa
