// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer harness (#290, #605): meta::parse::read_c2pa on a JUMBF manifest
// store (the box walk, the bounded CBOR decoder, JSON assertions, the COSE
// signature, the DER certificate and timestamp readers), then the verifier on the
// same bytes: as a whole JPEG or PNG, and as a store carried in a JPEG.
//
// The signature maths is a stand-in (the OS's own crypto is not ours to fuzz): it
// answers by the signature's first bit, so mutated chains get all the way through.
#include "fuzz_meta.h"
#include "meta/c2pa_verify.h"

namespace {

using view = std::span<const std::uint8_t>;

mv::io::signature_result stand_in(const mv::io::public_key& key, mv::io::signature_scheme, mv::core::sha2_kind hash,
                                  view digest, view signature) noexcept {
  const bool rsa = key.kind == mv::io::key_kind::rsa;
  if (digest.size() != mv::core::sha2_size(hash)) mv::fuzz::meta_fail("verify: digest size");
  if (key.kind == mv::io::key_kind::none) return mv::io::signature_result::unsupported;
  // What the platform backends rely on.
  if (!rsa && key.point.size() != 1 + 2 * mv::io::coordinate_bytes(key.kind)) mv::fuzz::meta_fail("verify: EC point");
  if (rsa && (key.modulus.size() < 256 || key.modulus.size() > 1024 || key.exponent.empty() ||
              key.exponent.size() > 8 || key.pkcs1.empty())) {
    mv::fuzz::meta_fail("verify: RSA key");
  }
  if (signature.empty()) return mv::io::signature_result::bad;
  return (signature[0] & 1) == 0 || signature.size() > 8 ? mv::io::signature_result::good
                                                         : mv::io::signature_result::bad;
}

void verify(view file) {
  // Any certificate in the input serves as the trust list, so chains resolve.
  view anchor;
  for (std::size_t i = file.size(); i-- > 0;) {
    if (file.size() - i > 4 && file[i] == 0x30 && file[i + 1] == 0x82 && file[i + 4] == 0x30) {
      anchor = file.subspan(i);
      break;
    }
  }
  const view anchors[] = {anchor};
  for (const bool trusted : {false, true}) {
    const auto v = mv::meta::c2pa::verify_credentials(
        file, {.check = &stand_in,
               .anchors = trusted ? std::span<const view>(anchors) : std::span<const view>(),
               .now = 20270101000000, .stop = {}});
    using mv::meta::c2pa::outcome;
    if (v.what != outcome::matches && v.issuer != mv::meta::c2pa::issuer_state::not_checked) {
      mv::fuzz::meta_fail("verify: an issuer without a match");
    }
    if ((v.what == outcome::changed || v.what == outcome::unchecked) && v.reason.empty()) {
      mv::fuzz::meta_fail("verify: no reason");
    }
    if (!mv::fuzz::utf8_ok(mv::meta::c2pa::describe(v))) mv::fuzz::meta_fail("verify: not UTF-8");
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  mv::fuzz::run_meta_reader([&](mv::meta::parse::sink& s) { mv::meta::parse::read_c2pa({data, size}, s); },
                            "read_c2pa");
  const view in(data, size);
  verify(in);
  if (size >= 8 && size <= 65000) {
    std::vector<std::uint8_t> jpeg = {0xFF, 0xD8, 0xFF, 0xEB};
    const std::size_t len = size + 10;
    jpeg.push_back(static_cast<std::uint8_t>(len >> 8));
    jpeg.push_back(static_cast<std::uint8_t>(len));
    jpeg.insert(jpeg.end(), {'J', 'P', 0, 1, 0, 0, 0, 1});
    jpeg.insert(jpeg.end(), in.begin(), in.end());
    jpeg.insert(jpeg.end(), {0xFF, 0xD9});
    verify(jpeg);
  }
  return 0;
}
