// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 Clear-out, S1: the pile rules (clearout.h) and the decisions store
// (clearout_db.h). The engine's clearout_json is in test_ai_engine.cpp.
#include "catch_compat.h"
#include <catch2/catch_approx.hpp>

#include <chrono>
#include <functional>
#include <string>
#include <vector>

#include "addons/ai/clearout.h"
#include "addons/ai/clearout_db.h"
#include "import_fixture.h"

using namespace mv::ai;
using namespace mv::ai::clearout;
using mv::test::scratch_dir;
using mv::test::utf8;

namespace {

constexpr std::int64_t kDay = 86400;

// The 25 k timing is the optimised build's budget: a Debug or sanitised build
// measures the debug CRT and the checks, not the rules (as tests/test_tiles.cpp
// scales its frame budget). CI's msvc-asan Debug took 10 s.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitised = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kSanitised = true;
#else
constexpr bool kSanitised = false;
#endif
#else
constexpr bool kSanitised = false;
#endif
#if defined(NDEBUG)
constexpr bool kOptimised = !kSanitised;
#else
constexpr bool kOptimised = false;
#endif
constexpr double k25kBudgetMs = kOptimised ? 2000.0 : 60000.0;
constexpr std::int64_t kNow = 1'800'000'000;  // 2027-01-15

policy now_policy() {
  policy p;
  p.now = kNow;
  return p;
}

facts camera_photo() {
  facts f;
  f.kind = asset_kind::photo;
  f.name = "IMG_1234.HEIC";
  f.width = 4032;
  f.height = 3024;
  f.camera = true;
  f.taken_at = kNow - 400 * kDay;
  f.mtime = kNow - 400 * kDay;
  f.bytes = 2'000'000;
  pixel_measure m;
  m.edge = 448;
  m.mean = 0.45f;
  m.spread = 0.22f;
  m.sharp = 300;
  f.pixels = m;
  return f;
}

facts screenshot(std::int64_t age_days) {
  facts f;
  f.kind = asset_kind::photo;
  f.name = "Screenshot 2025-01-01 at 10.00.00.png";
  f.width = 1179;
  f.height = 2556;
  f.camera = false;
  f.mtime = kNow - age_days * kDay;
  return f;
}

// One fact set for each pile's rule, each landing in that pile unprotected.
struct planted {
  const char* what;
  pile p;
  std::function<facts()> make;
};

std::vector<planted> every_pile() {
  return {
      {"old screenshot", pile::old_screenshots, [] { return screenshot(800); }},
      {"recent screenshot", pile::recent_screenshots, [] { return screenshot(60); }},
      {"Photos screenshot flag", pile::old_screenshots,
       [] {
         facts f;
         f.name = "IMG_0001.PNG";
         f.photos_flags = kPhotosScreenshot;
         f.width = 1170;
         f.height = 2532;
         f.mtime = kNow - 500 * kDay;
         f.taken_at = f.mtime;
         return f;
       }},
      {"screen recording", pile::screen_recordings,
       [] {
         facts f;
         f.kind = asset_kind::video;
         f.name = "RPReplay_Final1690000000.MP4";
         f.width = 886;
         f.height = 1920;
         f.duration_ms = 40'000;
         f.camera = false;
         f.mtime = kNow - 100 * kDay;
         return f;
       }},
      {"downloaded TikTok", pile::downloaded_clips,
       [] {
         facts f;
         f.kind = asset_kind::video;
         f.name = "7301234567890123456.mp4";
         f.width = 1080;
         f.height = 1920;
         f.duration_ms = 25'000;
         f.audio = 1;
         f.software = "Lavf58.76.100";
         f.camera = false;
         f.mtime = kNow - 200 * kDay;
         return f;
       }},
      {"accidental clip", pile::short_clips,
       [] {
         facts f;
         f.kind = asset_kind::video;
         f.name = "IMG_2001.MOV";
         f.width = 1920;
         f.height = 1080;
         f.duration_ms = 700;
         f.camera = true;
         f.mtime = kNow - 90 * kDay;
         f.taken_at = f.mtime;
         return f;
       }},
      {"still, silent clip", pile::still_silent_clips,
       [] {
         facts f;
         f.kind = asset_kind::video;
         f.name = "IMG_2002.MOV";
         f.width = 1920;
         f.height = 1080;
         f.duration_ms = 45'000;
         f.camera = true;
         f.audio = 1;
         f.peak_db = -90.0f;
         f.moments = 1;
         f.moments_alike = 1.0f;
         f.mtime = kNow - 90 * kDay;
         f.taken_at = f.mtime;
         return f;
       }},
      {"black frame", pile::black_shots,
       [] {
         facts f = camera_photo();
         f.pixels->mean = 0.01f;
         f.pixels->spread = 0.01f;
         f.pixels->dark = 0.99f;
         f.pixels->sharp = 0.2f;
         return f;
       }},
      {"WhatsApp forward", pile::saved_from_apps,
       [] {
         facts f;
         f.name = "IMG-20230101-WA0001.jpg";
         f.width = 1600;
         f.height = 1200;
         f.camera = false;
         f.mtime = kNow - 300 * kDay;
         return f;
       }},
      {"meme", pile::memes_and_apps,
       [] {
         facts f;
         f.name = "funny.jpg";
         f.width = 800;
         f.height = 800;
         f.camera = false;
         f.text = "when the code works on the first try";
         looks l{};
         l[static_cast<std::size_t>(look::meme)] = 0.8f;
         l[static_cast<std::size_t>(look::photo)] = 0.2f;
         f.look = l;
         f.mtime = kNow - 300 * kDay;
         return f;
       }},
      {"rejected", pile::rejected,
       [] {
         facts f = camera_photo();
         f.rating = -1;
         return f;
       }},
      {"old receipt", pile::old_documents,
       [] {
         facts f = camera_photo();
         f.text = "TESCO  Total 12.99  VAT 2.16";
         f.taken_at = kNow - 9 * 365 * kDay;
         return f;
       }},
  };
}

struct plant {
  const char* what;
  std::uint32_t expect;
  std::function<void(facts&)> apply;
};

std::vector<plant> every_protection() {
  return {
      {"favourite", kFavourite, [](facts& f) { f.photos_flags = f.photos_flags.value_or(0) | kPhotosFavorite; }},
      {"in an album", kInAlbum, [](facts& f) { f.photos_flags = f.photos_flags.value_or(0) | kPhotosInAlbum; }},
      {"edited in Photos", kEdited, [](facts& f) { f.photos_flags = f.photos_flags.value_or(0) | kPhotosEdited; }},
      {"rated", kRated, [](facts& f) { f.rating = 3; }},
      {"labelled", kLabelled, [](facts& f) { f.labelled = true; }},
      {"a named person", kNamedPerson, [](facts& f) { f.named_person = true; }},
      {"a passport", kIdentity, [](facts& f) { f.text = "PASSPORT  P<GBRSMITH<<JOHN<<<<<<<<"; }},
      {"a recent receipt", kRecentDocument,
       [](facts& f) {
         f.text = "Receipt  Total 4.50";
         f.taken_at = kNow - 400 * kDay;
         f.mtime = *f.taken_at;
       }},
      {"too young", kTooYoung,
       [](facts& f) {
         f.taken_at = kNow - 5 * kDay;
         f.mtime = kNow - 5 * kDay;
       }},
      {"kept", kKept, [](facts& f) { f.decided |= kKept; }},
      {"kept like this", kLikeKept, [](facts& f) { f.decided |= kLikeKept; }},
      {"not read yet", kNotRead, [](facts& f) { f.decided |= kNotRead; }},
  };
}

}  // namespace

TEST_CASE("clear-out: each pile's rule catches its kind", "[ai][clearout]") {
  const policy p = now_policy();
  for (const planted& pl : every_pile()) {
    INFO(pl.what);
    const verdict v = judge(pl.make(), p);
    CHECK(v.protects == 0);
    CHECK(v.in(pl.p));
  }
}

TEST_CASE("clear-out: nothing protected is ever in a pile (the leakage gate)", "[ai][clearout]") {
  // #832 §4: the hard gate. Every protection planted in every pile's rule;
  // not one may be shown.
  const policy p = now_policy();
  int checked = 0;
  for (const planted& pl : every_pile()) {
    for (const plant& pr : every_protection()) {
      INFO(pl.what << " + " << pr.what);
      facts f = pl.make();
      pr.apply(f);
      const verdict v = judge(f, p);
      CHECK(v.piles == 0);
      CHECK(v.protects != 0);
      // An identity document wins over a receipt; the rest are exactly theirs.
      if (pr.expect != kIdentity) CHECK((v.protects & pr.expect) != 0);
      ++checked;
    }
  }
  CHECK(checked == static_cast<int>(every_pile().size() * every_protection().size()));
}

TEST_CASE("clear-out: camera photos are left alone", "[ai][clearout]") {
  const policy p = now_policy();
  const verdict v = judge(camera_photo(), p);
  CHECK(v.piles == 0);
  CHECK(v.score < 0.2f);
  // A camera photo at a screen's size (a phone shooting 16:9) is no screenshot.
  facts f = camera_photo();
  f.width = 1080;
  f.height = 1920;
  CHECK(judge(f, p).piles == 0);
  // A forwarded real photo is "saved from apps" and never "Likely junk" on that alone.
  facts w = camera_photo();
  w.name = "IMG-20230101-WA0007.jpg";
  w.camera = false;
  w.taken_at.reset();
  w.width = 1600;
  w.height = 1200;
  const verdict wv = judge(w, p);
  CHECK(wv.in(pile::saved_from_apps));
  CHECK_FALSE(wv.in(pile::likely_junk));
  // A Photos clip whose camera the listing does not give is not "downloaded"
  // for being vertical alone.
  facts c;
  c.kind = asset_kind::video;
  c.name = "IMG_5000.MOV";
  c.width = 1080;
  c.height = 1920;
  c.duration_ms = 20'000;
  c.mtime = kNow - 100 * kDay;
  CHECK(judge(c, p).piles == 0);
}

TEST_CASE("clear-out: likely junk takes a strong sign and a high score", "[ai][clearout]") {
  const policy p = now_policy();
  const verdict old = judge(screenshot(800), p);
  CHECK(old.in(pile::likely_junk));
  CHECK(old.in(pile::old_screenshots));
  CHECK(old.screen == "iPhone 15");
  CHECK((old.reasons & kScreenshotName) != 0);
  CHECK((old.reasons & kPng) != 0);
  CHECK(old.score >= 0.8f);
  // A screenshot of a document is never "Likely junk": past the window it is
  // in old_documents, which is opt-in.
  facts doc = screenshot(9 * 365);
  doc.text = "Invoice 2017-004  Amount due 120.00";
  const verdict dv = judge(doc, p);
  CHECK(dv.in(pile::old_documents));
  CHECK_FALSE(dv.in(pile::likely_junk));
  // Blur alone is never a pile.
  facts blur = camera_photo();
  blur.pixels->sharp = 3;
  const verdict bv = judge(blur, p);
  CHECK((bv.reasons & kBlurry) != 0);
  CHECK(bv.piles == 0);
}

TEST_CASE("clear-out: clips that are still, silent or started by mistake", "[ai][clearout]") {
  const policy p = now_policy();
  const auto clip = [] {
    facts f;
    f.kind = asset_kind::video;
    f.name = "IMG_3000.MOV";
    f.width = 1920;
    f.height = 1080;
    f.duration_ms = 30'000;
    f.camera = true;
    f.audio = 1;
    f.peak_db = -12.0f;
    f.moments = 14;
    f.moments_alike = 0.6f;
    f.mtime = kNow - 90 * kDay;
    f.taken_at = f.mtime;
    return f;
  };
  SECTION("an ordinary clip is in no pile") {
    const verdict v = judge(clip(), p);
    CHECK(v.piles == 0);
    CHECK((v.reasons & (kStill | kSilent | kAccidental)) == 0);
  }
  SECTION("a still scene filmed for its sound is kept") {
    facts f = clip();
    f.moments = 1;
    f.moments_alike = 1.0f;
    const verdict v = judge(f, p);
    CHECK((v.reasons & kStill) != 0);
    CHECK_FALSE(v.in(pile::still_silent_clips));
    CHECK(v.piles == 0);
  }
  SECTION("a silent clip that moves is kept") {
    facts f = clip();
    f.peak_db = -90.0f;
    const verdict v = judge(f, p);
    CHECK((v.reasons & kSilent) != 0);
    CHECK(v.piles == 0);
  }
  SECTION("still and silent: its pile, and Likely junk") {
    facts f = clip();
    f.peak_db = -90.0f;  // a track of digital silence
    f.moments = 2;
    f.moments_alike = 0.95f;
    const verdict v = judge(f, p);
    CHECK(v.in(pile::still_silent_clips));
    CHECK(v.in(pile::likely_junk));
    // No track and no camera: silent too.
    f.peak_db.reset();
    f.audio = 0;
    f.camera = false;
    CHECK(judge(f, p).in(pile::still_silent_clips));
  }
  SECTION("a camera that records no sound (a drone hovering, an action camera) is not silent") {
    facts f = clip();
    f.audio = 0;  // no track at all, by the camera's design
    f.peak_db.reset();
    f.moments = 1;
    f.moments_alike = 1.0f;
    const verdict v = judge(f, p);
    CHECK((v.reasons & kSilent) == 0);
    CHECK_FALSE(v.in(pile::still_silent_clips));
    CHECK_FALSE(v.in(pile::likely_junk));
    CHECK(v.piles == 0);
    // Nor is its short clip an accident on that alone.
    f.duration_ms = 2'000;
    CHECK((judge(f, p).reasons & kAccidental) == 0);
  }
  SECTION("stillness is never guessed: frames not read to the end, or too short to tell") {
    facts f = clip();
    f.peak_db = -90.0f;
    f.moments = 1;
    f.moments_alike.reset();  // not read to the end
    CHECK_FALSE(judge(f, p).in(pile::still_silent_clips));
    f.moments_alike = 1.0f;
    f.duration_ms = 3'000;
    CHECK((judge(f, p).reasons & kStill) == 0);
  }
  SECTION("short and silent is accidental") {
    facts f = clip();
    f.duration_ms = 2'000;
    const verdict plain = judge(f, p);
    CHECK(plain.in(pile::short_clips));
    CHECK((plain.reasons & kAccidental) == 0);
    f.peak_db = -80.0f;
    const verdict v = judge(f, p);
    CHECK((v.reasons & kAccidental) != 0);
    CHECK(v.score > plain.score);
  }
  SECTION("a Live Photo's motion is never a clip pile") {
    facts f = clip();
    f.live = true;
    f.audio = 0;
    f.moments = 1;
    f.moments_alike = 1.0f;
    f.duration_ms = 2'000;
    CHECK(judge(f, p).piles == 0);
  }
  SECTION("moments that look like an app, at a screen's size, with no camera: a screen recording") {
    facts f = clip();
    f.name = "clip.mov";
    f.camera = false;
    f.width = 1170;
    f.height = 2532;
    looks l{};
    l[static_cast<std::size_t>(look::app)] = 0.8f;
    f.look = l;
    const verdict v = judge(f, p);
    CHECK((v.reasons & kLooksLikeScreen) != 0);
    CHECK(v.in(pile::screen_recordings));
    f.look = looks{};  // a camera's look: no
    f.software = "Lavf60.1";  // and an app's re-encode is a download, never a recording
    CHECK_FALSE(judge(f, p).in(pile::screen_recordings));
  }
}

TEST_CASE("clear-out: keep all like this for a pile in its place", "[ai][clearout]") {
  const policy p = now_policy();
  facts f = screenshot(800);
  f.kept_piles = bit(pile::old_screenshots);
  const verdict v = judge(f, p);
  CHECK(v.piles == 0);
  CHECK((v.protects & kPileKept) != 0);
  // A black screenshot stays in black_shots when only screenshots were kept.
  facts b = screenshot(800);
  pixel_measure m;
  m.edge = 448;
  m.dark = 0.99f;
  b.pixels = m;
  b.kept_piles = bit(pile::old_screenshots);
  const verdict bv = judge(b, p);
  CHECK(bv.in(pile::black_shots));
  CHECK_FALSE(bv.in(pile::old_screenshots));
}

TEST_CASE("clear-out: names, screens and document words", "[ai][clearout]") {
  CHECK(screenshot_name("Screenshot_20240101-101010.png"));
  CHECK(screenshot_name("Bildschirmfoto 2024-01-01 um 10.00.00.png"));
  CHECK(screenshot_name("Capture d\xe2\x80\x99\xc3\xa9" "cran 2024-01-01.png"));
  CHECK_FALSE(screenshot_name("IMG_1234.PNG"));
  CHECK(recording_name("Screen Recording 2024-01-01 at 10.00.00.mov"));
  CHECK(recording_name("RPReplay_Final1690000000.MP4"));
  CHECK(messaging_name("IMG-20230101-WA0001.jpg"));
  CHECK(messaging_name("VID-20230101-WA0001.mp4"));
  CHECK(messaging_name("image0.jpeg"));
  CHECK(messaging_name("received_1234567890123456.jpeg"));
  CHECK_FALSE(messaging_name("IMG_20230101_120000.jpg"));
  CHECK_FALSE(messaging_name("image_of_dog.jpg"));
  CHECK(downloaded_name("snaptik_7301234567890123456.mp4"));
  CHECK(downloaded_name("7301234567890123456.mp4"));
  CHECK(downloaded_name("download (3).mp4"));
  CHECK_FALSE(downloaded_name("IMG_0001.MOV"));
  CHECK(uuid_name("3F2504E0-4F89-11D3-9A0C-0305E82C3301.jpeg"));
  CHECK_FALSE(uuid_name("3F2504E0-4F89-11D3-9A0C.jpeg"));
  CHECK(screen_of(2556, 1179) == "iPhone 15");
  CHECK(screen_of(4032, 3024).empty());
  CHECK(document_words("UNITED KINGDOM PASSPORT") == kIdentity);
  CHECK(document_words("Your boarding pass  Gate 12") == kRecentDocument);
  CHECK(document_words("Total 12.99") == kRecentDocument);
  CHECK(document_words("total chaos") == 0);
  CHECK(document_words("the vatican") == 0);
}

TEST_CASE("clear-out: looks sum the prompts by kind", "[ai][clearout]") {
  const auto prompts = looks_prompts();
  std::vector<float> scores(prompts.size(), 0.20f);
  for (std::size_t i = 0; i < prompts.size(); ++i) {
    if (prompts[i].kind == look::chat) scores[i] = 0.30f;
  }
  const looks l = looks_of(scores);
  float sum = 0;
  for (float x : l) sum += x;
  CHECK(sum == Catch::Approx(1.0f).margin(1e-4));
  CHECK(l[static_cast<std::size_t>(look::chat)] > 0.95f);
  CHECK(looks_of(std::vector<float>(3, 0.1f))[0] == 0.0f);  // the wrong count: nothing
}

TEST_CASE("clear-out: decisions are kept, staged, skipped and undone", "[ai][clearout]") {
  scratch_dir dir{"ai-clearout-db"};
  auto d = clearout_db::open(utf8(dir / "clearout.db"));
  REQUIRE(d);
  clearout_row a{"/p/a.png", 1, 10, clearout_decision::bin, "old_screenshots", "s1", 100, ""};
  clearout_row b{"photos:B", 2, 20, clearout_decision::keep, "old_screenshots", "s1", 101, ""};
  REQUIRE((*d)->decide(a));
  REQUIRE((*d)->decide(b));
  clearout_row a2 = a;
  a2.decision = clearout_decision::keep;
  a2.at = 102;
  REQUIRE((*d)->decide(a2));  // changed its mind
  CHECK((*d)->decisions().at("/p/a.png").decision == clearout_decision::keep);
  CHECK((*d)->staged().empty());
  // Undo walks back: a is a bin again, then b is undecided, then a is too.
  auto u = (*d)->undo("s1");
  REQUIRE(u);
  CHECK(*u == std::optional<std::string>("/p/a.png"));
  CHECK((*d)->staged().size() == 1);
  CHECK(*(*d)->undo("s1") == std::optional<std::string>("photos:B"));
  CHECK((*d)->decisions().count("photos:B") == 0);
  CHECK(*(*d)->undo("s1") == std::optional<std::string>("/p/a.png"));
  CHECK((*d)->decisions().empty());
  CHECK(!(*(*d)->undo("s1")).has_value());
  CHECK(!(*(*d)->undo("other")).has_value());

  // Undo takes back only what is still this session's: a key another review
  // has decided since is left with that review's answer.
  clearout_row c{"/p/c.png", 3, 30, clearout_decision::bin, "old_screenshots", "s1", 103, ""};
  REQUIRE((*d)->decide(c));
  clearout_row c2 = c;
  c2.decision = clearout_decision::keep;
  c2.session = "s2";
  REQUIRE((*d)->decide(c2));
  CHECK(!(*(*d)->undo("s1")).has_value());
  CHECK((*d)->decisions().at("/p/c.png").decision == clearout_decision::keep);
  CHECK(*(*d)->undo("s2") == std::optional<std::string>("/p/c.png"));
  CHECK((*d)->decisions().at("/p/c.png").decision == clearout_decision::bin);
  REQUIRE((*d)->forget({"/p/c.png"}));

  REQUIRE((*d)->keep_pile("photos:", "old_screenshots", true));
  REQUIRE((*d)->keep_like("/p/dog.jpg", true));
  // Reopened: everything is still there.
  d->reset();
  auto again = clearout_db::open(utf8(dir / "clearout.db"));
  REQUIRE(again);
  CHECK((*again)->pile_keeps() == std::vector<std::pair<std::string, std::string>>{{"photos:", "old_screenshots"}});
  CHECK((*again)->like_keeps() == std::vector<std::string>{"/p/dog.jpg"});
  REQUIRE((*again)->keep_pile("photos:", "old_screenshots", false));
  CHECK((*again)->pile_keeps().empty());
  REQUIRE((*again)->decide(a));
  REQUIRE((*again)->forget({"/p/a.png"}));
  CHECK((*again)->decisions().empty());
  CHECK(!(*(*again)->undo("s1")).has_value());
}

TEST_CASE("clear-out: each pile's bin rate is kept on the device, and a pile kept too often is demoted", "[ai][clearout]") {
  // #832 S8.
  scratch_dir dir{"ai-clearout-rates"};
  auto d = clearout_db::open(utf8(dir / "clearout.db"));
  REQUIRE(d);
  const auto rate_of = [&](const std::string& pile) {
    const auto r = (*d)->rates();
    const auto it = r.find(pile);
    return it == r.end() ? clearout_db::rate{} : it->second;
  };
  clearout_row a{"/p/a.png", 1, 10, clearout_decision::bin, "old_screenshots", "s1", 100, "old_screenshots"};
  REQUIRE((*d)->decide(a));
  CHECK(rate_of("old_screenshots").bins == 1);
  clearout_row a2 = a;
  a2.decision = clearout_decision::keep;  // changed its mind: one keep, no bin
  REQUIRE((*d)->decide(a2));
  CHECK(rate_of("old_screenshots").bins == 0);
  CHECK(rate_of("old_screenshots").keeps == 1);
  clearout_row a3 = a;
  a3.decision = clearout_decision::skip;  // a skip counts for nothing
  a3.pile = "likely_junk";
  a3.tally = "";
  REQUIRE((*d)->decide(a3));
  CHECK(rate_of("old_screenshots").keeps == 0);
  CHECK(rate_of("likely_junk").bins + rate_of("likely_junk").keeps == 0);
  // Undo walks the tally back with the decisions.
  REQUIRE(*(*d)->undo("s1") == std::optional<std::string>("/p/a.png"));  // the keep again
  CHECK(rate_of("old_screenshots").keeps == 1);
  REQUIRE(*(*d)->undo("s1") == std::optional<std::string>("/p/a.png"));  // the bin again
  CHECK(rate_of("old_screenshots").bins == 1);
  CHECK(rate_of("old_screenshots").keeps == 0);
  REQUIRE(*(*d)->undo("s1") == std::optional<std::string>("/p/a.png"));  // undecided
  CHECK(rate_of("old_screenshots").bins == 0);
  // Moved to the bin (forgotten) or "Clear decisions": the history stays.
  REQUIRE((*d)->decide(a));
  REQUIRE((*d)->forget({"/p/a.png"}));
  CHECK(rate_of("old_screenshots").bins == 1);
  REQUIRE((*d)->rates_reset());
  CHECK((*d)->rates().empty());

  // Review fix: what was decided before "Start again" (or before S8) was not
  // counted since, so changing it or undoing it takes back nothing counted after.
  clearout_row x{"/p/x.png", 1, 10, clearout_decision::bin, "old_screenshots", "s2", 200, "old_screenshots"};
  REQUIRE((*d)->decide(x));
  REQUIRE((*d)->rates_reset());
  for (const char* k : {"/p/y.png", "/p/z.png"}) {
    clearout_row b{k, 1, 10, clearout_decision::bin, "old_screenshots", "s3", 201, "old_screenshots"};
    REQUIRE((*d)->decide(b));
  }
  clearout_row x2 = x;
  x2.decision = clearout_decision::keep;
  x2.session = "s3";
  REQUIRE((*d)->decide(x2));  // the pre-reset bin, now kept: one keep, the two bins stay
  CHECK(rate_of("old_screenshots").bins == 2);
  CHECK(rate_of("old_screenshots").keeps == 1);
  REQUIRE((*d)->undo("s3"));  // back to the uncounted bin: the keep goes, nothing else
  CHECK(rate_of("old_screenshots").bins == 2);
  CHECK(rate_of("old_screenshots").keeps == 0);
  REQUIRE((*d)->undo("s2"));  // the pre-reset step itself: dropped or undone, never counted
  CHECK(rate_of("old_screenshots").bins == 2);
  // Reviewed in Likely junk, counted toward the item's own pile.
  clearout_row l{"/p/l.png", 1, 10, clearout_decision::keep, "likely_junk", "s4", 300, "black_shots"};
  REQUIRE((*d)->decide(l));
  CHECK(rate_of("black_shots").keeps == 1);
  CHECK(rate_of("likely_junk").keeps == 0);

  // Demotion: at least 20 decisions, under 85 % bins.
  CHECK_FALSE(demoted_by(10, 9));   // too few to say
  CHECK_FALSE(demoted_by(17, 3));   // 85 %
  CHECK(demoted_by(16, 4));         // 80 %
  CHECK_FALSE(demoted_by(170, 30)); // 85 %
  // A demoted pile is shown, but never enough alone for "Likely junk".
  facts f = screenshot(800);
  policy p = now_policy();
  REQUIRE(judge(f, p).in(pile::likely_junk));
  p.demoted = bit(pile::old_screenshots);
  const verdict v = judge(f, p);
  CHECK(v.in(pile::old_screenshots));
  CHECK_FALSE(v.in(pile::likely_junk));
}

TEST_CASE("clear-out: 25,000 items are read and judged in under two seconds", "[ai][clearout]") {
  // #832 §4: scoring a 25 k library from the index on one worker, no decode.
  // The index read, the rules, and the looks (38 prompts at 512 dimensions).
  scratch_dir dir{"ai-clearout-25k"};
  auto d = index_db::open(utf8(dir / "index.db"));
  REQUIRE(d);
  auto root = (*d)->add_root("/library", true);
  REQUIRE(root);
  std::vector<index_db::seen_file> files;
  for (int i = 0; i < 25'000; ++i) {
    files.push_back({"/library/" + std::string(i % 10 == 0 ? "Screenshot " : "IMG_") + std::to_string(i) +
                         (i % 10 == 0 ? ".png" : ".jpg"),
                     1'600'000'000 + i, static_cast<std::uint64_t>(1'000'000 + i), i % 20 == 0 ? asset_kind::video : asset_kind::photo});
  }
  REQUIRE((*d)->see_assets(*root, files, (*d)->next_generation()));

  const auto prompts = looks_prompts();
  constexpr std::size_t kDim = 512;
  std::vector<std::vector<float>> text(prompts.size(), std::vector<float>(kDim));
  for (std::size_t p = 0; p < text.size(); ++p) {
    for (std::size_t k = 0; k < kDim; ++k) text[p][k] = static_cast<float>(((p * 31 + k * 17) % 97)) / 970.0f;
  }
  std::vector<float> vec(kDim, 0.03f), scores(prompts.size());

  const auto started = std::chrono::steady_clock::now();
  const auto sources = (*d)->clearout_sources();
  REQUIRE(sources.size() == 25'000);
  policy pol;
  pol.now = 1'700'000'000;
  std::size_t in_piles = 0;
  for (const auto& c : sources) {
    facts f;
    f.kind = c.kind;
    const std::size_t slash = c.path.rfind('/');
    const std::string name = c.path.substr(slash + 1);
    f.name = name;
    f.mtime = c.mtime;
    f.bytes = c.size;
    f.camera = false;
    for (std::size_t p = 0; p < text.size(); ++p) {
      float s = 0;
      for (std::size_t k = 0; k < kDim; ++k) s += vec[k] * text[p][k];
      scores[p] = s;
    }
    f.look = looks_of(scores);
    if (judge(f, pol).piles != 0) ++in_piles;
  }
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  INFO(ms << " ms");
  CHECK(in_piles == 1'250);  // the screenshot-named stills (every other one is a clip)
  CHECK(ms < k25kBudgetMs);
}
