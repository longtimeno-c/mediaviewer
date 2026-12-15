// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// mv_albums_call (mediaviewer.h 0.49, docs/plans/albums.md) over real files in a temporary
// folder: never writes a media file, an item in many albums, a missing file shown as missing,
// a renamed file found again through the index's files of its size.
#include <catch2/catch_test_macros.hpp>

#include <mediaviewer/mediaviewer.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "album/store.h"
#include "core/json.h"
#include "io/paths.h"
#if defined(__APPLE__)
#include "addon/index_locations.h"
#endif

namespace fs = std::filesystem;

namespace {

std::string call(const std::string& req, mv_status* st = nullptr) {
  std::string out(64 * 1024, '\0');
  std::uint32_t needed = 0;
  const mv_status s = mv_albums_call(req.c_str(), out.data(), static_cast<std::uint32_t>(out.size()), &needed);
  if (st) *st = s;
  out.resize(s == MV_OK ? needed - 1 : 0);
  return out;
}

mv::json::value parsed(const std::string& text) {
  auto v = mv::json::parse(text);
  REQUIRE(v);
  return *v;
}

std::string quoted(const std::string& s) {
  mv::json::writer w;
  w.string(s);
  return w.take();
}

std::string write_file(const fs::path& p, char fill, std::size_t n = 5000) {
  std::ofstream(p, std::ios::binary) << std::string(n, fill);
  return p.string();
}

std::vector<std::uint8_t> bytes_of(const std::string& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("mv_albums_call: create, add, list, items, rename, remove, delete and restore", "[album][abi]") {
  const fs::path dir = fs::temp_directory_path() / ("mv_album_abi_" + mv::album::random_hex(8));
  fs::create_directories(dir / "media");
  fs::create_directories(dir / "store");
  // The store is process-wide and opened on first use: point it at this test's folder first.
  mv::io::set_albums_dir_override((dir / "store").string());
#if defined(_WIN32)
  _putenv_s("MV_DEV_ALBUMS_DIR", (dir / "store").string().c_str());  // the core DLL's own copy
#endif
  const std::string a = write_file(dir / "media" / "a.jpg", 'a');
  const std::string b = write_file(dir / "media" / "b.jpg", 'b');
  const std::string c = write_file(dir / "media" / "c.jpg", 'c');
  const auto a_bytes = bytes_of(a);

  const auto made = parsed(call("{\"do\":\"create\",\"name\":\"Beach\",\"items\":[" + quoted(a) + "," + quoted(b) + "]}"));
  const std::string id = *made.str("id");
  REQUIRE(id.size() == 32);
  const auto second = parsed(call("{\"do\":\"create\",\"name\":\"Best of\",\"items\":[" + quoted(a) + "]}"));
  const std::string id2 = *second.str("id");
  const auto gen = mv_albums_generation();

  // Adding the item on screen and a marked set; an item already there is not added twice.
  const auto added = parsed(call("{\"do\":\"add\",\"id\":\"" + id + "\",\"items\":[" + quoted(c) + "," + quoted(a) + "]}"));
  REQUIRE(added.find("entries")->a.size() == 2);
  CHECK(mv_albums_generation() > gen);

  auto list = parsed(call("{\"do\":\"list\"}"));
  const auto* albums = list.find("albums");
  REQUIRE(albums->a.size() == 2);
  CHECK(*albums->a[0].str("name") == "Beach");
  CHECK(albums->a[0].integer("count") == 3);
  CHECK(*albums->a[0].str("cover") == a);

  // An item can be in many albums.
  auto in = parsed(call("{\"do\":\"containing\",\"path\":" + quoted(a) + "}"));
  CHECK(in.find("albums")->a.size() == 2);

  // Remove b's file: it shows as missing, never dropped.
  fs::remove(b);
  auto items = parsed(call("{\"do\":\"items\",\"id\":\"" + id + "\"}"));
  REQUIRE(items.find("items")->a.size() == 3);
  CHECK(*items.find("items")->a[1].str("state") == "missing");
  CHECK(*items.find("items")->a[1].str("name") == "b.jpg");
  CHECK(items.integer("missing") == 1);
  CHECK(*items.find("items")->a[0].str("state") == "here");

#if defined(__APPLE__)
  // Rename a's file: with the index's files of that size, found again and repointed.
  const std::string renamed = (dir / "media" / "renamed.jpg").string();
  fs::rename(a, renamed);
  mv::addon::publish_ai_same_size([&](std::uint64_t) -> mv::result<std::string> {
    return std::string("{\"files\":[{\"path\":") + quoted(renamed) + ",\"taken\":0}]}";
  });
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + id + "\"}"));
  CHECK(*items.find("items")->a[0].str("state") == "moved");
  CHECK(*items.find("items")->a[0].str("path") == renamed);
  mv::addon::publish_ai_same_size(nullptr);
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + id + "\"}"));
  CHECK(*items.find("items")->a[0].str("state") == "here");  // repointed
  CHECK(bytes_of(renamed) == a_bytes);  // never written
#else
  CHECK(bytes_of(a) == a_bytes);
#endif

  // Reorder, cover, remove, rename.
  const std::string first = *items.find("items")->a[0].str("entry");
  const std::string third = *items.find("items")->a[2].str("entry");
  CHECK(call("{\"do\":\"move\",\"id\":\"" + id + "\",\"entry\":\"" + third + "\",\"before\":\"" + first + "\"}") == "{}");
  CHECK(call("{\"do\":\"cover\",\"id\":\"" + id + "\",\"entry\":\"" + first + "\"}") == "{}");
  CHECK(call("{\"do\":\"remove\",\"id\":\"" + id + "\",\"entries\":[\"" + first + "\"]}") == "{}");
  CHECK(call("{\"do\":\"rename\",\"id\":\"" + id + "\",\"name\":\"Beach 2026\"}") == "{}");
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + id + "\"}"));
  CHECK(*items.str("name") == "Beach 2026");
  REQUIRE(items.find("items")->a.size() == 2);
  CHECK(*items.find("items")->a[0].str("entry") == third);

  // Delete is kept as Recently deleted; restore brings it back.
  CHECK(call("{\"do\":\"delete\",\"id\":\"" + id2 + "\"}") == "{}");
  list = parsed(call("{\"do\":\"list\"}"));
  CHECK(list.find("albums")->a.size() == 1);
  CHECK(list.find("deleted")->a.size() == 1);
  CHECK(call("{\"do\":\"restore\",\"id\":\"" + id2 + "\"}") == "{}");
  CHECK(parsed(call("{\"do\":\"list\"}")).find("albums")->a.size() == 2);

  // Bad requests.
  mv_status st = MV_OK;
  (void)call("{\"do\":\"rename\",\"id\":\"" + id + "\",\"name\":\"\"}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);
  (void)call("{\"do\":\"add\",\"id\":\"" + id + "\",\"items\":[" + quoted((dir / "nope.jpg").string()) + "]}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);
  (void)call("{\"do\":\"frobnicate\"}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);
  (void)call("not json", &st);
  CHECK(st == MV_ERR_INVALID_ARG);

  // Photos and paired-computer items are kept by reference and reported as remote.
  (void)call("{\"do\":\"add\",\"id\":\"" + id + "\",\"items\":[\"photos:ABC/L0/001\",\"remote:00112233aabbccdd/0123456789abcdef/2024/x.jpg\"]}", &st);
  CHECK(st == MV_OK);
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + id + "\"}"));
  const auto& rows = items.find("items")->a;
  REQUIRE(rows.size() == 4);
  CHECK(*rows[2].str("path") == "photos:ABC/L0/001");
  CHECK(*rows[3].str("path") == "remote:00112233aabbccdd/0123456789abcdef/2024/x.jpg");
  CHECK(*rows[3].str("state") == "remote");

  // ---- collections: what a producer (the timeline, Local search) does ----
  const std::string t1 = write_file(dir / "media" / "t1.jpg", 'x');
  const std::string t2 = write_file(dir / "media" / "t2.jpg", 'y');
  const std::string trip = "{\"kind\":\"trip\",\"first\":20260503,\"last\":20260507,\"place\":\"Lisbon\","
                           "\"name\":\"Lisbon, 3\u20137 May 2026\",\"items\":[" + quoted(t1) + "," + quoted(t2) +
                           "],\"cover\":1}";
  const std::string otd = "{\"kind\":\"on-this-day\",\"first\":20251214,\"last\":20251214,\"name\":\"2025\"}";
  auto pend = parsed(call("{\"do\":\"pending\",\"suggestions\":[" + trip + "," + otd + "]}"));
  REQUIRE(pend.find("ids")->a.size() == 2);
  CHECK(pend.find("pending")->a.size() == 2);
  const std::string trip_id = pend.find("ids")->a[0].s;
  const auto kept = parsed(call("{\"do\":\"keep\",\"suggestion\":" + trip + "}"));
  CHECK(*kept.str("id") == trip_id);
  CHECK(call("{\"do\":\"dismiss\",\"suggestion\":" + otd + "}") == "{}");
  pend = parsed(call("{\"do\":\"pending\",\"suggestions\":[" + trip + "," + otd + "]}"));
  CHECK(pend.find("pending")->a.empty());
  (void)call("{\"do\":\"keep\",\"suggestion\":" + trip + "}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);  // already answered
  (void)call("{\"do\":\"keep\",\"suggestion\":{\"kind\":\"album\",\"name\":\"x\"}}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);  // an album is the owner's, never a suggestion
  list = parsed(call("{\"do\":\"list\"}"));
  bool saw_trip = false;
  for (const auto& row : list.find("albums")->a) {
    if (*row.str("id") != trip_id) continue;
    saw_trip = true;
    CHECK(*row.str("kind") == "trip");
    CHECK(*row.str("origin") == "app");
    CHECK(row.integer("first") == 20260503);
    CHECK(*row.str("place") == "Lisbon");
    CHECK(*row.str("cover") == t2);
  }
  CHECK(saw_trip);
  // Pin it: it lists first.
  CHECK(call("{\"do\":\"pin\",\"id\":\"" + trip_id + "\",\"pinned\":true}") == "{}");
  list = parsed(call("{\"do\":\"list\"}"));
  CHECK(*list.find("albums")->a[0].str("id") == trip_id);
  CHECK(list.find("albums")->a[0].boolean("pinned") == true);
  CHECK(call("{\"do\":\"order\",\"id\":\"" + id2 + "\",\"before\":\"" + id + "\"}") == "{}");

  // ---- suggested albums from Local search (slice 3) ----
  CHECK(*parsed(call("{\"do\":\"suggestions\"}")).str("state") == "unavailable");  // no Local search
#if defined(__APPLE__)  // the producer is published inside the core: Windows tests reach only its exports
  const std::string sa = write_file(dir / "media" / "s1.jpg", 's'), sb = write_file(dir / "media" / "s2.jpg", 't');
  std::string offered = "{\"state\":\"ready\",\"suggestions\":["
                        "{\"kind\":\"event\",\"first\":20261101,\"last\":20261101,\"place\":\"51,-1@18\","
                        "\"people\":[],\"name\":\"Party\",\"reason\":\"30 photos in 3 hours\",\"items\":[" +
                        quoted(sa) + "," + quoted(sb) + "],\"cover\":1},"
                        "{\"kind\":\"place\",\"first\":0,\"last\":0,\"place\":\"50.82,-0.14\",\"people\":[],"
                        "\"name\":\"Brighton\",\"reason\":\"5 visits\",\"items\":[" + quoted(sa) + "],\"cover\":0}]}";
  mv::addon::publish_ai_suggestions([&]() -> mv::result<std::string> { return offered; });
  auto sugg = parsed(call("{\"do\":\"suggestions\"}"));
  CHECK(*sugg.str("state") == "ready");
  REQUIRE(sugg.find("suggestions")->a.size() == 2);
  const auto ev = sugg.find("suggestions")->a[0];
  CHECK(ev.str("id")->size() == 32);
  CHECK(*ev.str("reason") == "30 photos in 3 hours");
  CHECK(ev.integer("count") == 2);
  CHECK(*ev.str("cover_path") == sb);
  // Dismiss the place: never offered again.
  (void)call("{\"do\":\"dismiss\",\"suggestion\":"
             "{\"kind\":\"place\",\"first\":0,\"last\":0,\"place\":\"50.82,-0.14\",\"people\":[]}}", &st);
  CHECK(st == MV_OK);
  sugg = parsed(call("{\"do\":\"suggestions\"}"));
  REQUIRE(sugg.find("suggestions")->a.size() == 1);
  // Keep the event, renamed by the owner: a kept collection with its items, and its id unchanged.
  const std::string kept_ev = *parsed(call("{\"do\":\"keep\",\"suggestion\":{\"kind\":\"event\",\"first\":20261101,"
                                        "\"last\":20261101,\"place\":\"51,-1@18\",\"people\":[],\"name\":\"Sam's party\","
                                        "\"items\":[" + quoted(sa) + "," + quoted(sb) + "],\"cover\":1}}")).str("id");
  CHECK(kept_ev == *ev.str("id"));
  CHECK(parsed(call("{\"do\":\"suggestions\"}")).find("suggestions")->a.empty());
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + kept_ev + "\"}"));
  CHECK(*items.str("name") == "Sam's party");
  CHECK(items.find("items")->a.size() == 2);
  // Computing: passed through.
  offered = "{\"state\":\"computing\",\"suggestions\":[]}";
  CHECK(*parsed(call("{\"do\":\"suggestions\"}")).str("state") == "computing");
  mv::addon::publish_ai_suggestions(nullptr);
#endif

  // ---- a folder as an album (owner, 2026-12-14) ----
  const fs::path hol = dir / "Holiday";
  fs::create_directories(hol / "Day 2");
  fs::create_directories(hol / ".hidden");
  write_file(hol / "b.jpg", '1');
  write_file(hol / "A.jpg", '2');
  write_file(hol / "notes.txt", '3');  // not media: left out
  write_file(hol / ".hidden" / "x.jpg", '4');
  write_file(hol / "Day 2" / "c.jpg", '5');
  const auto hol_bytes = bytes_of((hol / "b.jpg").string());
  // Snapshot: the folder's media files now, name order, named after the folder.
  const auto snap = parsed(call("{\"do\":\"from_folder\",\"path\":" + quoted(hol.string()) + "}"));
  const std::string snap_id = *snap.str("id");
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + snap_id + "\"}"));
  CHECK(*items.str("name") == "Holiday");
  REQUIRE(items.find("items")->a.size() == 2);
  CHECK(*items.find("items")->a[0].str("name") == "A.jpg");
  CHECK(*items.find("items")->a[1].str("name") == "b.jpg");
  // Live, with subfolders: follows the folder.
  const auto live = parsed(call("{\"do\":\"from_folder\",\"path\":" + quoted(hol.string()) +
                                ",\"name\":\"Holiday (live)\",\"follow\":true,\"subfolders\":true}"));
  const std::string live_id = *live.str("id");
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + live_id + "\"}"));
  CHECK(items.find("items")->a.size() == 3);
  write_file(hol / "d.jpg", '6');  // a new file arrives
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + live_id + "\"}"));
  CHECK(items.find("items")->a.size() == 4);
  CHECK(parsed(call("{\"do\":\"items\",\"id\":\"" + snap_id + "\"}")).find("items")->a.size() == 2);  // snapshot unchanged
  list = parsed(call("{\"do\":\"list\"}"));
  for (const auto& row : list.find("albums")->a) {
    if (*row.str("id") == live_id) {
      CHECK(row.integer("count") == 4);
      CHECK(*row.str("folder") == hol.string());
      CHECK(row.boolean("subfolders") == true);
    }
  }
  (void)call("{\"do\":\"add\",\"id\":\"" + live_id + "\",\"items\":[" + quoted(t1) + "]}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);  // a followed folder's items come from the folder
  // Stop following: what the folder holds now becomes the album's items.
  CHECK(call("{\"do\":\"follow\",\"id\":\"" + live_id + "\",\"follow\":false}") == "{}");
  fs::remove(hol / "d.jpg");
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + live_id + "\"}"));
  CHECK(items.find("items")->a.size() == 4);
  CHECK(items.integer("missing") == 1);  // d.jpg, gone after the snapshot: shown as missing
  // Follow again, then lose the folder: the kept items show, flagged.
  CHECK(call("{\"do\":\"follow\",\"id\":\"" + live_id + "\",\"path\":" + quoted(hol.string()) + ",\"follow\":true}") == "{}");
  CHECK(bytes_of((hol / "b.jpg").string()) == hol_bytes);  // never written
  fs::rename(hol, dir / "Holiday moved");
  items = parsed(call("{\"do\":\"items\",\"id\":\"" + live_id + "\"}"));
  CHECK(items.boolean("folder_missing") == true);
  CHECK(items.find("items")->a.size() == 4);
  (void)call("{\"do\":\"from_folder\",\"path\":" + quoted((dir / "nope").string()) + "}", &st);
  CHECK(st == MV_ERR_INVALID_ARG);

  CHECK(fs::exists(dir / "store" / "albums.json"));
  fs::remove_all(dir);
}
