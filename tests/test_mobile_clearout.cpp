// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 S7: Clear-out's rules on the phone, over what PhotoKit or the catalogue says.
#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>

#include "addons/ai/index_db.h"
#include "core/json.h"
#include "mobile/clearout.h"
#include "mobile/mv_mobile_link.h"

namespace {

constexpr std::int64_t kNow = 1'800'000'000;
constexpr std::int64_t kDay = 86'400;

// A Photos screenshot two years old; `extra` adds fields (never one already here:
// a duplicate key is no JSON this parser takes).
std::string item(const std::string& extra, std::uint32_t flags = 1) {
  return R"({"key":"photos:A","name":"IMG_0001.PNG","kind":"photo","w":1179,"h":2556,"bytes":900000,"flags":)" +
         std::to_string(flags) + R"(,"taken":)" + std::to_string(kNow - 500 * kDay) + "," + extra + "}";
}

mv::json::value ask(const std::string& items, const std::string& more = "") {
  const std::string req = R"({"now":)" + std::to_string(kNow) + more + R"(,"items":[)" + items + "]}";
  auto v = mv::json::parse(mv::mobile::clearout::judge_json(req));
  REQUIRE(v);
  REQUIRE(v->find("items") != nullptr);  // not {"error":..}
  return *v;
}

std::set<std::string> piles_of(const mv::json::value& answer) {
  std::set<std::string> out;
  for (const auto& it : answer.find("items")->a) {
    for (const auto& p : it.find("piles")->a) out.insert(p.s);
  }
  return out;
}

}  // namespace

TEST_CASE("phone clear-out: PhotoKit's facts find the piles the desktop's rules would", "[mobile-clearout]") {
  SECTION("a Photos screenshot at an iPhone's size, its words read") {
    const auto a = ask(item(R"("read":true)"));
    REQUIRE(a.find("items")->a.size() == 1);
    CHECK(*a.find("items")->a[0].str("screen") == "iPhone 15");
    CHECK(piles_of(a).count("old_screenshots") == 1);
    CHECK(*a.integer("judged") == 1);
  }
  SECTION("a still not yet read for words is never suggested (it might be a passport)") {
    const auto a = ask(item(R"("rating":0)"));
    CHECK(a.find("items")->a.empty());
    CHECK(*a.integer("protected") == 1);
    // The first pass, to learn what is worth reading.
    CHECK(ask(item(R"("rating":0)"), R"(,"assume_read":true)").find("items")->a.size() == 1);
  }
  SECTION("words of an identity document protect it") {
    CHECK(ask(item(R"("text":"PASSPORT United Kingdom of Great Britain")")).find("items")->a.empty());
  }
  SECTION("a favourite, an edit or an album is never suggested") {
    using namespace mv::ai;
    for (std::uint32_t f : {kPhotosFavorite, kPhotosEdited, kPhotosInAlbum}) {
      CHECK(ask(item(R"("read":true)", kPhotosScreenshot | f)).find("items")->a.empty());
    }
  }
  SECTION("kept, and keep all like this") {
    CHECK(ask(item(R"("read":true,"decided":"keep")")).find("items")->a.empty());
    CHECK(ask(item(R"("read":true)"), R"(,"kept_piles":["old_screenshots"])").find("items")->a.empty());
  }
  SECTION("too young") {
    const std::string young = R"({"key":"photos:B","name":"IMG_1.PNG","kind":"photo","w":1179,"h":2556,"flags":1,)"
                              R"("read":true,"taken":)" + std::to_string(kNow - 3 * kDay) + "}";
    CHECK(ask(young).find("items")->a.empty());
  }
  SECTION("clips: a short one, a screen recording, a Live Photo's motion never") {
    const std::string taken = std::to_string(kNow - 200 * kDay);
    const std::string clips =
        R"({"key":"photos:C1","name":"IMG_2.MOV","kind":"clip","w":1920,"h":1080,"ms":700,"camera":true,"taken":)" +
        taken + R"(},{"key":"photos:C2","name":"RPReplay_Final1.MP4","kind":"clip","w":886,"h":1920,"ms":40000,"flags":2,"taken":)" +
        taken + R"(},{"key":"photos:C3","name":"IMG_3.MOV","kind":"clip","w":1920,"h":1080,"ms":700,"live":true,"taken":)" +
        taken + "}";
    const auto a = ask(clips);
    std::set<std::string> keys;
    for (const auto& it : a.find("items")->a) keys.insert(*it.str("key"));
    CHECK(keys == std::set<std::string>{"photos:C1", "photos:C2"});
    CHECK(piles_of(a).count("short_clips") == 1);
    CHECK(piles_of(a).count("screen_recordings") == 1);
  }
  SECTION("most obviously junk first") {
    const std::string taken = std::to_string(kNow - 500 * kDay);
    const auto a = ask(R"({"key":"weak","name":"IMG-20230101-WA0001.jpg","kind":"photo","w":1600,"h":1200,"read":true,"taken":)" +
                       taken + "}," + item(R"("read":true)"));
    REQUIRE(a.find("items")->a.size() == 2);
    CHECK(*a.find("items")->a[0].str("key") == "photos:A");
  }
  SECTION("not a request") {
    CHECK(mv::json::parse(mv::mobile::clearout::judge_json("[]"))->str("error") != nullptr);
    CHECK(mv::json::parse(mv::mobile::clearout::judge_json(R"({"items":[]})"))->str("error") != nullptr);
  }
}

TEST_CASE("phone clear-out: the C entry points", "[mobile-clearout]") {
  std::string got;
  const auto take = [](void* ctx, const char* text) { *static_cast<std::string*>(ctx) = text; };
  REQUIRE(mv_clearout_judge((R"({"now":)" + std::to_string(kNow) + R"(,"items":[]})").c_str(), take, &got) == MV_LINK_OK);
  CHECK(got.find("\"items\":[]") != std::string::npos);
  CHECK(mv_clearout_judge(nullptr, take, &got) == MV_LINK_INVALID);
  CHECK(mv_clearout_judge("{}", nullptr, nullptr) == MV_LINK_INVALID);
  CHECK(mv_backup_add_deliberate(nullptr, "k") == MV_LINK_INVALID);
}
