// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Suggested albums over synthetic libraries (docs/plans/albums.md §8, issue #819 slice 3).
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "addons/ai/suggest.h"
#include "core/json.h"

namespace sg = mv::ai::suggest;

namespace {

constexpr std::int64_t kDay = 86400;
// 2026-05-03 00:00 UTC
constexpr std::int64_t kMay3 = 1777766400;

sg::photo shot(std::int64_t when, std::string path = {}) {
  sg::photo p;
  p.when = when;
  p.path = path.empty() ? "/lib/" + std::to_string(when) + ".jpg" : std::move(path);
  return p;
}

std::vector<const sg::suggestion*> of_kind(const std::vector<sg::suggestion>& all, const std::string& kind) {
  std::vector<const sg::suggestion*> out;
  for (const auto& s : all) {
    if (s.kind == kind) out.push_back(&s);
  }
  return out;
}

sg::options at(std::int64_t now) {
  sg::options o;
  o.now = now;
  return o;
}

}  // namespace

TEST_CASE("suggest: dates and names", "[ai][suggest]") {
  CHECK(sg::day_of(kMay3) == 20260503);
  CHECK(sg::day_of(kMay3 - 1) == 20260502);
  CHECK(sg::day_of(0) == 19700101);
  CHECK(sg::day_of(-1) == 19691231);
  CHECK(sg::day_range_text(20260503, 20260503) == "3 May 2026");
  CHECK(sg::day_range_text(20260503, 20260507) == "3\xE2\x80\x93" "7 May 2026");
  CHECK(sg::day_range_text(20260430, 20260502) == "30 Apr \xE2\x80\x93 2 May 2026");
  CHECK(sg::day_range_text(20251230, 20260102) == "30 Dec 2025 \xE2\x80\x93 2 Jan 2026");
  CHECK(sg::month_text(20261101) == "November 2026");
}

TEST_CASE("suggest: an event is a burst in one spot; a walk, a trickle or a small burst is not",
          "[ai][suggest]") {
  std::vector<sg::photo> lib;
  // A party: 40 photos over 3 hours at one address, named by Places.
  for (int i = 0; i < 40; ++i) {
    sg::photo p = shot(kMay3 + 18 * 3600 + i * 270);
    p.lat = 38.7139 + (i % 3) * 0.0005;
    p.lon = -9.1394;
    p.place = "Lisbon";
    p.sharp = i == 17 ? 0.95f : 0.5f;
    lib.push_back(p);
  }
  // A long walk across a city the next day: 40 photos, 3 hours, 10 km apart.
  for (int i = 0; i < 40; ++i) {
    sg::photo p = shot(kMay3 + kDay + 10 * 3600 + i * 270);
    p.lat = 38.70 + i * 0.0025;
    p.lon = -9.14;
    lib.push_back(p);
  }
  // A trickle: one photo an hour and a half apart, all week.
  for (int i = 0; i < 60; ++i) lib.push_back(shot(kMay3 + 3 * kDay + i * 95 * 60));
  // A small burst: 10 photos.
  for (int i = 0; i < 10; ++i) lib.push_back(shot(kMay3 + 9 * kDay + i * 60));
  const auto all = sg::suggest_all(lib, at(kMay3 + 20 * kDay));
  const auto ev = of_kind(all, "event");
  REQUIRE(ev.size() == 1);
  CHECK(ev[0]->items.size() == 40);
  CHECK(ev[0]->first == 20260503);
  CHECK(ev[0]->last == 20260503);
  CHECK(ev[0]->place == "38,-10@18");
  CHECK(ev[0]->name == "Lisbon, 3 May 2026");
  CHECK(ev[0]->reason == "40 photos in 3 hours at Lisbon");
  CHECK(ev[0]->cover == 17);  // the sharpest
}

// #833: a picture blurred for sensitive content is never the cover while there is another, and
// never a Highlight.
TEST_CASE("suggest: a sensitive picture is no cover and no Highlight", "[ai][suggest][sensitive]") {
  std::vector<sg::photo> lib;
  for (int i = 0; i < 30; ++i) {
    sg::photo p = shot(kMay3 + 9 * 3600 + i * 120);
    p.sharp = i == 12 ? 0.99f : i == 20 ? 0.9f : 0.5f;
    p.sensitive = i == 12;  // the sharpest is blurred: the next sharpest is the cover
    lib.push_back(p);
  }
  const auto first_all = sg::suggest_all(lib, at(kMay3 + 5 * kDay));
  auto ev = of_kind(first_all, "event");
  REQUIRE(ev.size() == 1);
  CHECK(ev[0]->items.size() == 30);  // still in it: only the cover moves
  CHECK(ev[0]->cover == 20);
  // Every one blurred: the sharpest is the cover (its tile is blurred).
  for (auto& p : lib) p.sensitive = true;
  const auto all = sg::suggest_all(lib, at(kMay3 + 5 * kDay));
  ev = of_kind(all, "event");
  REQUIRE(ev.size() == 1);
  CHECK(ev[0]->cover == 12);

  // Highlights: May's sharpest is blurred and is left out.
  const std::int64_t now = kMay3 + 38 * kDay;
  std::vector<sg::photo> may;
  for (int i = 0; i < 20; ++i) {
    sg::photo p = shot(kMay3 + i * 5 * 3600);
    p.sharp = 0.3f + 0.01f * static_cast<float>(i);
    p.sensitive = i == 19;
    may.push_back(p);
  }
  const auto all_hl = sg::suggest_all(may, at(now));
  const auto hl = of_kind(all_hl, "highlights");
  REQUIRE(hl.size() == 1);
  CHECK(hl[0]->items.size() == 19);
  for (const auto& path : hl[0]->items) CHECK(path != may[19].path);
  CHECK(hl[0]->items[hl[0]->cover] == may[18].path);
}

TEST_CASE("suggest: an event without location or Places still counts, named by its date",
          "[ai][suggest]") {
  std::vector<sg::photo> lib;
  for (int i = 0; i < 30; ++i) lib.push_back(shot(kMay3 + 9 * 3600 + i * 120));
  const auto all_ev = sg::suggest_all(lib, at(kMay3 + 5 * kDay));
  const auto ev = of_kind(all_ev, "event");
  REQUIRE(ev.size() == 1);
  CHECK(ev[0]->place == "@09");
  CHECK(ev[0]->name == "3 May 2026");
}

TEST_CASE("suggest: screenshots, receipts and documents are in nothing", "[ai][suggest]") {
  std::vector<sg::photo> lib;
  for (int i = 0; i < 30; ++i) {
    sg::photo p = shot(kMay3 + 9 * 3600 + i * 120);
    p.junk = i % 2 == 0;  // half of them: only 15 left, under the event's 25
    lib.push_back(p);
  }
  CHECK(of_kind(sg::suggest_all(lib, at(kMay3 + 5 * kDay)), "event").empty());
}

TEST_CASE("suggest: a person over time, and people together", "[ai][suggest]") {
  std::vector<sg::photo> lib;
  // Anna in 40 photos over a year; Ben with her in 20 of them; Cara in 50 over two weeks.
  for (int i = 0; i < 40; ++i) {
    sg::photo p = shot(kMay3 + i * 9 * kDay);
    p.people = {"Anna"};
    p.faces = 1;
    if (i < 20) {
      p.people.push_back("Ben");
      p.faces = 2;
    }
    lib.push_back(p);
  }
  for (int i = 0; i < 50; ++i) {
    sg::photo p = shot(kMay3 + 400 * kDay + i * 6 * 3600 + 11);
    p.people = {"Cara"};
    lib.push_back(p);
  }
  const auto all_ps = sg::suggest_all(lib, at(kMay3 + 500 * kDay));
  const auto ps = of_kind(all_ps, "person");
  REQUIRE(ps.size() == 2);  // Anna and Ben together; Anna over the years. Not Ben (20), not Cara (two weeks).
  CHECK(ps[0]->people == std::vector<std::string>{"name:anna", "name:ben"});
  CHECK(ps[0]->name == "Anna and Ben");
  CHECK(ps[0]->items.size() == 20);
  CHECK(ps[0]->first == 0);  // no dates in a person's identity: more photos do not make a new one
  CHECK(ps[1]->people == std::vector<std::string>{"name:anna"});
  CHECK(ps[1]->name == "Anna over the years");
  CHECK(ps[1]->reason == "Anna in 40 photos since May 2026");
  CHECK(ps[1]->items.size() == 40);
}

TEST_CASE("suggest: a place visited again and again, but not home", "[ai][suggest]") {
  std::vector<sg::photo> lib;
  // Home: photos on 30 days.
  for (int d = 0; d < 30; ++d) {
    for (int i = 0; i < 3; ++i) {
      sg::photo p = shot(kMay3 + d * 3 * kDay + i * 600);
      p.lat = 51.5007;
      p.lon = -0.1246;
      lib.push_back(p);
    }
  }
  // A beach: 5 visits a fortnight apart, 6 photos each, named by Places.
  for (int v = 0; v < 5; ++v) {
    for (int i = 0; i < 6; ++i) {
      sg::photo p = shot(kMay3 + v * 14 * kDay + 12 * 3600 + i * 3700);
      p.lat = 50.8225;
      p.lon = -0.1372;
      p.place = "Brighton";
      lib.push_back(p);
    }
  }
  // A café: 4 visits on 4 days in a row (not 7 days apart).
  for (int v = 0; v < 4; ++v) {
    for (int i = 0; i < 6; ++i) {
      sg::photo p = shot(kMay3 + 200 * kDay + v * kDay + i * 3700);
      p.lat = 48.8566;
      p.lon = 2.3522;
      lib.push_back(p);
    }
  }
  const auto all_pl = sg::suggest_all(lib, at(kMay3 + 300 * kDay));
  const auto pl = of_kind(all_pl, "place");
  REQUIRE(pl.size() == 1);
  CHECK(pl[0]->place == "50.82,-0.14");
  CHECK(pl[0]->name == "Brighton");
  CHECK(pl[0]->items.size() == 30);
  CHECK(pl[0]->reason == "5 visits to Brighton since 2026, 30 photos");
  CHECK(pl[0]->first == 0);
  // Without Places: the same place, the same identity, a plain name.
  for (auto& p : lib) p.place.clear();
  const auto all_bare = sg::suggest_all(lib, at(kMay3 + 300 * kDay));
  const auto bare = of_kind(all_bare, "place");
  REQUIRE(bare.size() == 1);
  CHECK(bare[0]->place == "50.82,-0.14");
  CHECK(bare[0]->name == "A place you return to");
}

TEST_CASE("suggest: last month's highlights leave out junk, near-duplicates and clips", "[ai][suggest]") {
  // now: 2026-06-10; highlights are May's.
  const std::int64_t now = kMay3 + 38 * kDay;
  std::vector<sg::photo> lib;
  std::vector<std::vector<float>> vec;
  for (int i = 0; i < 40; ++i) {
    sg::photo p = shot(kMay3 + i * 5 * 3600);  // spread: no event
    p.sharp = 0.3f + 0.01f * static_cast<float>(i);
    if (i == 39) p.junk = true;   // the sharpest is a screenshot
    if (i == 38) p.video = true;  // a clip
    lib.push_back(p);
    vec.push_back({1.0f, 0.0f});
  }
  // A burst: 37's twin 2 s later, a touch sharper, same picture: 37 goes.
  sg::photo twin = shot(lib[37].when + 2, "/lib/twin.jpg");
  twin.sharp = 0.68f;
  lib.push_back(twin);
  vec.push_back({1.0f, 0.0f});
  sg::mark_near_duplicates(lib, vec);
  CHECK(lib[37].near_dup);
  CHECK_FALSE(lib[40].near_dup);
  // April photos are not May's.
  lib.push_back(shot(kMay3 - 10 * kDay));
  const auto all_hl = sg::suggest_all(lib, at(now));
  const auto hl = of_kind(all_hl, "highlights");
  REQUIRE(hl.size() == 1);
  CHECK(hl[0]->first == 20260501);
  CHECK(hl[0]->last == 20260531);
  CHECK(hl[0]->name == "Highlights of May 2026");
  CHECK(hl[0]->items.size() == 24);
  for (const auto& path : hl[0]->items) {
    CHECK(path != lib[39].path);
    CHECK(path != lib[38].path);
    CHECK(path != lib[37].path);
  }
  CHECK(hl[0]->items[hl[0]->cover] == "/lib/twin.jpg");
  // Too few: nothing.
  std::vector<sg::photo> few(lib.begin(), lib.begin() + 5);
  CHECK(of_kind(sg::suggest_all(few, at(now)), "highlights").empty());
}

TEST_CASE("suggest: identities hold as the library grows, and the json is the documented shape",
          "[ai][suggest]") {
  std::vector<sg::photo> lib;
  for (int i = 0; i < 30; ++i) lib.push_back(shot(kMay3 + 9 * 3600 + i * 120));
  for (int i = 0; i < 35; ++i) {
    sg::photo p = shot(kMay3 + 30 * kDay + i * 5 * kDay);
    p.people = {"Anna"};
    lib.push_back(p);
  }
  const auto before = sg::suggest_all(lib, at(kMay3 + 400 * kDay));
  for (int i = 0; i < 10; ++i) {
    sg::photo p = shot(kMay3 + 300 * kDay + i * kDay);
    p.people = {"Anna"};
    lib.push_back(p);
  }
  const auto after = sg::suggest_all(lib, at(kMay3 + 400 * kDay));
  REQUIRE(before.size() == after.size());
  for (std::size_t i = 0; i < before.size(); ++i) {
    CHECK(before[i].kind == after[i].kind);
    CHECK(before[i].first == after[i].first);
    CHECK(before[i].last == after[i].last);
    CHECK(before[i].place == after[i].place);
    CHECK(before[i].people == after[i].people);
  }
  const auto doc = mv::json::parse(sg::to_json(after, true));
  REQUIRE(doc);
  CHECK(*doc->str("state") == "ready");
  const auto* list = doc->find("suggestions");
  REQUIRE(list);
  REQUIRE(list->a.size() == after.size());
  CHECK(*list->a[0].str("kind") == "event");
  CHECK(list->a[0].find("items")->a.size() == 30);
  CHECK(list->a[0].integer("cover").has_value());
  // The same input gives the same answer.
  CHECK(sg::to_json(sg::suggest_all(lib, at(kMay3 + 400 * kDay)), true) == sg::to_json(after, true));
}

TEST_CASE("suggest: the timeline's trips and On this day become suggested albums with their days' items",
          "[ai][suggest]") {
  std::vector<sg::moment> m(3);
  m[0].kind = "on-this-day";
  m[0].first = m[0].last = 20241214;
  m[0].cover = 3;
  m[1].kind = "trip";
  m[1].first = 20250501;
  m[1].last = 20250507;
  m[1].place = "38,-10";
  m[1].name = "Lisbon";
  m[1].cover = 6;
  m[2].kind = "trip";  // no item of its days here: left out
  m[2].first = 20200101;
  m[2].last = 20200103;
  const std::vector<sg::moment_item> items = {
      {1, 20241214, 300, "/p/b.jpg"}, {2, 20241213, 100, "/p/x.jpg"}, {3, 20241214, 200, "/p/a.jpg"},
      {4, 20250502, 500, "/p/t2.jpg"}, {5, 0, 0, "/p/undated.jpg"}, {6, 20250506, 900, "/p/t6.jpg"},
      {7, 20250501, 400, "/p/t1.jpg"},
  };
  const auto out = sg::from_moments(m, items, 20261214);
  REQUIRE(out.size() == 2);
  CHECK(out[0].kind == "on-this-day");
  CHECK(out[0].first == 20241214);
  CHECK(out[0].last == 20241214);
  CHECK(out[0].place.empty());
  CHECK(out[0].items == std::vector<std::string>{"/p/a.jpg", "/p/b.jpg"});  // capture order
  CHECK(out[0].cover == 0);
  CHECK(out[0].name == "On this day, 2024");
  CHECK(out[0].reason == "2 years ago today");
  CHECK(out[1].kind == "trip");
  CHECK(out[1].place == "38,-10");  // what the timeline's id keys on (test_album pins it)
  CHECK(out[1].name == "Lisbon");
  CHECK(out[1].items == std::vector<std::string>{"/p/t1.jpg", "/p/t2.jpg", "/p/t6.jpg"});
  CHECK(out[1].cover == 2);
  // Unnamed (no Places): named by its dates.
  m[1].name.clear();
  CHECK(sg::from_moments(m, items, 20261214)[1].name == sg::day_range_text(20250501, 20250507));
}
