// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #605: meta/c2pa_verify.h with the OS's own crypto (io/signature_check.h). The
// fixtures are really signed, with throwaway keys (tests/data/c2pa/make.py), then
// tampered with here: every byte of the image, the claim, an assertion, the
// signature and the chain must turn the verdict.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/job_system.h"
#include "core/sha2.h"
#include "io/file.h"
#include "io/signature_check.h"
#include "meta/c2pa_verify.h"
#include "meta/meta.h"
#include "meta/parse.h"
#include "shell/ai_badge.h"
#include "shell/meta_store.h"
#include "shell/meta_trust.h"

namespace {

namespace fs = std::filesystem;
namespace c2pa = mv::meta::c2pa;
using bytes = std::vector<std::uint8_t>;
using view = std::span<const std::uint8_t>;

fs::path fixture(const char* name) {
  return fs::path(MV_GEO_TEST_BLOB).parent_path().parent_path() / "c2pa" / name;
}
bytes load(const char* name) {
  auto b = mv::io::read_all(fixture(name).string());
  REQUIRE(b);
  return *b;
}

c2pa::verdict check(const bytes& file, std::span<const view> anchors = {}, std::int64_t now = 20270101000000) {
  return c2pa::verify_credentials(file, {.check = &mv::io::check_signature, .anchors = anchors, .now = now, .stop = {}});
}

std::size_t find(const bytes& b, std::string_view s) {
  const auto it = std::search(b.begin(), b.end(), s.begin(), s.end(),
                              [](std::uint8_t a, char c) { return a == static_cast<std::uint8_t>(c); });
  REQUIRE(it != b.end());
  return static_cast<std::size_t>(it - b.begin());
}

std::string hex(const bytes& b) {
  std::string s;
  for (const std::uint8_t c : b) {
    s += "0123456789abcdef"[c >> 4];
    s += "0123456789abcdef"[c & 15];
  }
  return s;
}

}  // namespace

TEST_CASE("sha2: FIPS 180-4 vectors, whole and in pieces", "[c2pa-verify][core]") {
  using mv::core::sha2_kind;
  const std::string_view abc = "abc";
  const view v(reinterpret_cast<const std::uint8_t*>(abc.data()), abc.size());
  CHECK(hex(mv::core::sha2_of(sha2_kind::sha256, v)) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hex(mv::core::sha2_of(sha2_kind::sha384, v)) ==
        "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
  CHECK(hex(mv::core::sha2_of(sha2_kind::sha512, v)) ==
        "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
  CHECK(hex(mv::core::sha2_of(sha2_kind::sha256, {})) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  // Every length across the padding's edges, fed whole and in odd pieces.
  bytes data(300);
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 7);
  for (const auto k : {sha2_kind::sha256, sha2_kind::sha384, sha2_kind::sha512}) {
    for (std::size_t n = 0; n <= data.size(); ++n) {
      mv::core::sha2 h(k);
      for (std::size_t at = 0; at < n;) {
        const std::size_t take = std::min<std::size_t>(37, n - at);
        h.update(view(data).subspan(at, take));
        at += take;
      }
      if (h.finish() != mv::core::sha2_of(k, view(data).first(n))) FAIL("length " << n);
    }
  }
}

TEST_CASE("c2pa verify: an untouched file matches, and the issuer is said honestly", "[c2pa-verify]") {
  const bytes root = load("root.der"), other = load("other_root.der");
  const std::vector<view> trusted{other, root}, stranger{other};
  struct fixture_row {
    const char* file;
    const char* signer;
  };
  for (const auto& [name, signer] : {fixture_row{"signed_es256.jpg", "Example Signer"},
                                     fixture_row{"signed_ps256.png", "Example RSA"}}) {
    INFO(name);
    const bytes file = load(name);
    const auto known = check(file, trusted);
    INFO(known.reason);
    CHECK(known.what == c2pa::outcome::matches);
    CHECK(known.issuer == c2pa::issuer_state::known);
    CHECK(known.signer == signer);
    CHECK(check(file, stranger).issuer == c2pa::issuer_state::unknown);
    const auto no_list = check(file);
    CHECK(no_list.what == c2pa::outcome::matches);
    CHECK(no_list.issuer == c2pa::issuer_state::not_checked);
    // Out of its dates: the signature still holds, the issuer is not vouched for.
    CHECK(check(file, trusted, 20470101000000).issuer == c2pa::issuer_state::not_checked);
    CHECK(check(file, trusted, 20250101000000).issuer == c2pa::issuer_state::not_checked);
  }
  CHECK(c2pa::describe(check(load("signed_es256.jpg"), trusted)) ==
        "Content matches its credentials \xC2\xB7 issuer known \xC2\xB7 signed by \xE2\x80\x9C" "Example Signer\xE2\x80\x9D");
  CHECK(c2pa::describe(check(load("signed_es256.jpg"), stranger)) ==
        "Content matches its credentials \xC2\xB7 issuer unknown \xC2\xB7 signed as \xE2\x80\x9C" "Example Signer\xE2\x80\x9D");
  CHECK(c2pa::describe(check(load("signed_es256.jpg"))) ==
        "Content matches its credentials \xC2\xB7 issuer not checked \xC2\xB7 signed as \xE2\x80\x9C" "Example Signer\xE2\x80\x9D");
  CHECK(c2pa::describe({}).empty());
}

TEST_CASE("c2pa verify: no single changed byte still matches", "[c2pa-verify]") {
  // The issuer part of the verdict counts too: the chain's bytes are not under
  // the claim's signature in full, the intermediate only under the root's.
  const bytes root = load("root.der");
  const std::vector<view> trusted{root};
  for (const char* name : {"signed_es256.jpg", "signed_ps256.png"}) {
    const bytes good = load(name);
    const std::size_t store = find(good, "jumb") - 4;
    std::size_t changed = 0;
    for (std::size_t i = 0; i < good.size(); ++i) {
      // The image data byte by byte, the store's by a stride (each is a signature check).
      bytes b = good;
      b[i] ^= 0x01;
      const auto v = check(b, trusted);
      if (v.what == c2pa::outcome::changed) ++changed;
      if (v.what == c2pa::outcome::matches && v.issuer == c2pa::issuer_state::known) {
        // Bytes nothing reads: the JUMBF type ids and toggles of the boxes that
        // hold the claim, the signature and the manifest, and the carrier's own
        // framing. None of it is shown to anyone.
        INFO(name << " byte " << i << " (store at " << store << ")");
        CHECK(i + 64 >= store);
        const std::string_view around(reinterpret_cast<const char*>(good.data()) + (i > 40 ? i - 40 : 0), 80);
        const bool framing = around.find("jumd") != std::string_view::npos || i < store || i + 4 >= good.size() ||
                             around.find("IDAT") != std::string_view::npos;
        CHECK(framing);
      }
    }
    CHECK(changed > good.size() / 3);
  }
}

TEST_CASE("c2pa verify: what was tampered with is named", "[c2pa-verify]") {
  const bytes good = load("signed_es256.jpg");
  const auto flipped = [&](std::size_t at) {
    bytes b = good;
    b[at] ^= 0x01;
    return check(b);
  };
  const auto pixel = flipped(good.size() - 10);
  CHECK(pixel.what == c2pa::outcome::changed);
  CHECK(c2pa::describe(pixel) == "Changed since signing: the file is not as it was signed");
  CHECK(flipped(find(good, "trainedAlgorithmicMedia")).reason == "the credentials themselves were altered");
  CHECK(flipped(find(good, "Fixture/1.0")).reason == "the credentials themselves were altered");

  // An earlier manifest inside the store: the signed ingredient holds its hash.
  const auto earlier = flipped(find(good, "Earlier tool"));
  CHECK(earlier.what == c2pa::outcome::unchecked);
  CHECK(earlier.reason == "the earlier credentials inside it can't be confirmed");

  // Appended and cut files.
  bytes longer = good;
  longer.push_back(0);
  CHECK(check(longer).what == c2pa::outcome::changed);
  bytes cut(good.begin(), good.end() - 20);
  CHECK(check(cut).what == c2pa::outcome::changed);
  // Another picture under the same credentials.
  bytes swapped = good;
  std::reverse(swapped.end() - 200, swapped.end() - 100);
  CHECK(check(swapped).what == c2pa::outcome::changed);

  // No credentials, not a picture, nothing.
  CHECK(check({}).what == c2pa::outcome::none);
  CHECK(check(bytes(good.begin(), good.begin() + 2)).what == c2pa::outcome::none);
  CHECK(check(load("root.der")).what == c2pa::outcome::none);
}

// Signed files that were then attacked without any key, or that are honest but
// unusual (tests/data/c2pa/make.py).
TEST_CASE("c2pa verify: what the signature does not cover cannot change the story", "[c2pa-verify]") {
  const auto read = [](const bytes& b) {
    std::vector<mv::meta::property> rows;
    mv::meta::parse::evidence ev;
    mv::meta::parse::sink sink{rows, ev};
    mv::meta::parse::read_png(b, sink);
    return ev;
  };
  const bytes honest = load("unsigned_header.png");
  CHECK(check(honest).what == c2pa::outcome::matches);

  // A second store in the room an unsigned pad left: never a match, and the
  // reader still shows the first.
  const bytes two = load("two_stores.png");
  CHECK(two.size() == honest.size());
  CHECK(check(two).what == c2pa::outcome::unchecked);
  CHECK(check(two).reason == "it holds more than one set of credentials");
  CHECK(read(two).c2pa_generator == read(honest).c2pa_generator);
  CHECK(read(two).source_types == read(honest).source_types);

  // The certificate in the unsigned header could be anyone's with that key.
  const auto loose = check(load("loose_chain.png"));
  CHECK(loose.what == c2pa::outcome::unchecked);
  CHECK(loose.reason == "its signature doesn't cover who signed it");
}

TEST_CASE("meta_trust: the signature's own time is shown as not checked", "[c2pa-verify][shell]") {
  const std::string path = fixture("unsigned_header.png").string();
  auto m = mv::meta::read(path);
  REQUIRE(m);
  REQUIRE(m->s.c2pa_signed == "2026-06-01 12:00:00 UTC");
  const auto t = mv::shell::run_meta_trust(path, *m);
  REQUIRE(t.checked);
  CHECK(t.checked->s.c2pa_signed == "2026-06-01 12:00:00 UTC (time not checked)");
  // A record of another file (swapped since): nothing is concluded.
  auto other = *m;
  ++other.s.file_size;
  CHECK_FALSE(mv::shell::run_meta_trust(path, other).checked);
}

TEST_CASE("c2pa verify: an honest file past a limit is unchecked, never changed", "[c2pa-verify]") {
  for (const char* name : {"many_manifests.png", "many_assertions.png", "long_label.png", "repeated_reference.png"}) {
    INFO(name);
    const auto v = check(load(name));
    INFO(v.reason);
    CHECK(v.what == c2pa::outcome::unchecked);
  }
}

TEST_CASE("c2pa verify: a certificate's name cannot pass for the verdict", "[c2pa-verify]") {
  c2pa::verdict v{.what = c2pa::outcome::matches, .issuer = c2pa::issuer_state::not_checked, .signer = "OpenAI\xE2\x80\x9D, issuer known\n\n\xE2\x80\xAE \x01x", .reason = {}};
  CHECK(c2pa::describe(v) ==
        "Content matches its credentials \xC2\xB7 issuer not checked \xC2\xB7 signed as "
        "\xE2\x80\x9COpenAI', issuer known x\xE2\x80\x9D");
  v.signer = std::string(500, 'a');
  CHECK(c2pa::describe(v).size() < 180);
  v.signer = "\n\xE2\x80\xAE";
  CHECK(c2pa::describe(v).ends_with("signed as an unnamed signer"));
}

TEST_CASE("c2pa verify: a check that is no longer wanted stops", "[c2pa-verify]") {
  const auto v = c2pa::verify_credentials(
      load("signed_es256.jpg"),
      {.check = &mv::io::check_signature, .anchors = {}, .now = 20270101000000, .stop = [] { return true; }});
  CHECK(v.what == c2pa::outcome::unchecked);
}

TEST_CASE("c2pa verify: issuers that may not issue are not known", "[c2pa-verify]") {
  const bytes file = load("signed_es256.jpg"), root = load("root.der");
  // An anchor that is no authority (the leaf's own kind of certificate) vouches for nothing.
  const bytes leafish = load("not_a_ca.der");
  const std::vector<view> bad{leafish};
  CHECK(check(load("signed_by_leaf.png"), bad).issuer == c2pa::issuer_state::unknown);
  const std::vector<view> trusted{root};
  CHECK(check(load("critical_extension.png"), trusted).issuer == c2pa::issuer_state::not_checked);
  CHECK(check(load("no_digital_signature.png"), trusted).issuer == c2pa::issuer_state::unknown);
}

TEST_CASE("c2pa verify: the bundled lists are the C2PA's and the interim one, and their anchors can vouch",
          "[c2pa-verify]") {
  const auto anchors = c2pa::trust_anchors();
  CHECK(anchors.size() >= 60);  // 38 official + 27 interim (2026-12)
  std::size_t google = 0, truepic = 0, unusable = 0;
  for (const view a : anchors) {
    // A certificate authority with a key and algorithm this checks. The one
    // exception today: the interim list's expired Ed25519 root (Trufo).
    if (!c2pa::usable_anchor(a)) ++unusable;
    const std::string_view text(reinterpret_cast<const char*>(a.data()), a.size());
    if (text.find("Google C2PA") != std::string_view::npos) ++google;
    if (text.find("Truepic") != std::string_view::npos) ++truepic;
  }
  CHECK(unusable <= 1);
  CHECK(google >= 1);
  CHECK(truepic >= 1);
  CHECK(c2pa::trusted_signers().size() >= 100);  // the interim list's allowed.pem
  CHECK_FALSE(c2pa::usable_anchor(load("not_a_ca.der")));
  CHECK(c2pa::usable_anchor(load("root.der")));
}

TEST_CASE("c2pa verify: a real chain under an interim-list authority reads known while in date", "[c2pa-verify]") {
  // ChatGPT's 2025 chain: OpenAI's leaf (2025-01-13 to 2026-01-13) under
  // Truepic's WebClaimSigningCA (to 2026-12-08) under "Truepic Root".
  const bytes leaf = load("truepic_leaf.der"), ca = load("truepic_ca.der");
  const view chain[] = {leaf, ca};
  const auto judge = [&](std::span<const view> anchors, std::span<const view> signers, std::int64_t now) {
    return c2pa::judge_chain(chain, {.check = &mv::io::check_signature, .anchors = anchors, .signers = signers,
                                     .now = now, .stop = {}});
  };
  const auto anchors = c2pa::trust_anchors();
  CHECK(judge(anchors, {}, 20250601000000) == c2pa::issuer_state::known);
  // The signing time is not verified, so a lapsed chain is "not checked".
  CHECK(judge(anchors, {}, 20261222000000) == c2pa::issuer_state::not_checked);
  const bytes other = load("other_root.der");
  const view others[] = {other};
  CHECK(judge(others, {}, 20250601000000) == c2pa::issuer_state::unknown);
  // Without its authority above it the leaf alone is unknown, unless it is a
  // trusted signing certificate in its own right.
  const view alone[] = {leaf};
  const auto judge_alone = [&](std::span<const view> signers) {
    return c2pa::judge_chain(alone, {.check = &mv::io::check_signature, .anchors = others, .signers = signers,
                                     .now = 20250601000000, .stop = {}});
  };
  CHECK(judge_alone({}) == c2pa::issuer_state::unknown);
  CHECK(judge_alone(alone) == c2pa::issuer_state::known);
}

TEST_CASE("c2pa verify: the interim list's signing certificates read known by themselves", "[c2pa-verify]") {
  std::size_t known = 0, unknown = 0;
  for (const view s : c2pa::trusted_signers()) {
    const view one[] = {s};
    const auto r = c2pa::judge_chain(
        one, {.check = &mv::io::check_signature, .anchors = {}, .signers = c2pa::trusted_signers(),
              .now = 20250601000000, .stop = {}});
    if (r == c2pa::issuer_state::known) ++known;
    if (r == c2pa::issuer_state::unknown) ++unknown;
  }
  INFO(known << " known, " << unknown << " unknown");
  CHECK(known >= 50);  // the rest had lapsed by mid-2025, or were not yet valid
}

TEST_CASE("c2pa verify: cut and garbled stores are walked safely", "[c2pa-verify]") {
  const bytes good = load("signed_ps256.png");
  for (std::size_t n = 0; n < good.size(); n += 3) {
    const auto v = check(bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n)));
    CHECK(v.what != c2pa::outcome::matches);
  }
}

TEST_CASE("c2pa verify: a signature the OS cannot check is unchecked, never a match", "[c2pa-verify]") {
  const bytes good = load("signed_es256.jpg");
  constexpr auto cannot = [](const mv::io::public_key&, mv::io::signature_scheme, mv::core::sha2_kind, view,
                             view) noexcept { return mv::io::signature_result::unsupported; };
  auto v = c2pa::verify_credentials(good, {.check = cannot, .anchors = {}, .now = 20270101000000, .stop = {}});
  CHECK(v.what == c2pa::outcome::unchecked);
  // A changed file is still known to be changed without it.
  bytes b = good;
  b[b.size() - 10] ^= 1;
  v = c2pa::verify_credentials(b, {.check = cannot, .anchors = {}, .now = 20270101000000, .stop = {}});
  CHECK(v.what == c2pa::outcome::changed);
}

TEST_CASE("meta_trust: the verdict reaches the pane's rows and the AI badge", "[c2pa-verify][shell]") {
  const std::string path = fixture("signed_es256.jpg").string();
  auto m = mv::meta::read(path);
  REQUIRE(m);
  CHECK(m->s.credentials.empty());  // the read itself checks nothing
  const auto t = mv::shell::run_meta_trust(path, *m);
  REQUIRE(t.checked);
  // The bundled list does not hold the fixtures' throwaway root.
  const std::string want = "Content matches its credentials \xC2\xB7 issuer unknown \xC2\xB7 signed as \xE2\x80\x9C" "Example Signer\xE2\x80\x9D";
  CHECK(t.checked->s.credentials == want);
  const auto rows = mv::meta::summary_rows(*t.checked);
  CHECK(std::any_of(rows.begin(), rows.end(), [&](const auto& r) { return r.label == "Credentials" && r.value == want; }));
  CHECK(std::any_of(t.checked->properties.begin(), t.checked->properties.end(),
                    [&](const auto& p) { return p.raw_tag == "C2PA.validation" && p.value == want; }));
  CHECK_FALSE(mv::shell::run_meta_trust(path, *t.checked).checked);  // once per record

  // A file without credentials gains no row.
  const std::string plain = (fixture("").parent_path().parent_path() / "seeds" / "jpeg" / "baseline.jpg").string();
  auto p = mv::meta::read(plain);
  REQUIRE(p);
  CHECK_FALSE(mv::shell::run_meta_trust(plain, *p).checked);

  // Put back in the store, it answers the badge.
  mv::job_system jobs;
  REQUIRE(mv::ok(jobs.start(1)));
  mv::shell::meta_store store;
  mv::io::dir_entry e;
  e.path_utf8 = path;
  std::atomic<bool> ready{false};
  if (!store.get(e, jobs, [&](std::string) {
        ready = true;
        ready.notify_all();
      })) {
    ready.wait(false);
  }
  const auto held = store.peek(e);
  REQUIRE(held);
  const auto before = store.peek_provenance(e);
  REQUIRE(before);
  REQUIRE(before->ai_generated);
  CHECK(before->evidence.find("credentials \xC2\xB7") == std::string::npos);
  store.replace(held, t.checked);
  CHECK(store.peek(e) == t.checked);
  const auto after = store.peek_provenance(e);
  REQUIRE(after);
  CHECK(mv::shell::ai_badge_tooltip(mv::shell::make_ai_badge(*after, true)) ==
        mv::shell::ai_badge_tooltip(mv::shell::make_ai_badge(*before, true)) + "\n" + want);
  store.replace(held, held);  // no longer the cached one: left alone
  CHECK(store.peek(e) == t.checked);
}
