// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The phone's collections (src/mobile/mv_mobile_albums.h; docs/plans/albums.md §7): the desktop's
// verbs over one store file, items as the viewer names them, keep and dismiss, and a file it cannot
// read left as it is.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include "album/album.h"
#include "album/store.h"
#include "core/json.h"
#include "mobile/mv_mobile_albums.h"

namespace fs = std::filesystem;
namespace album = mv::album;

namespace {

constexpr const char* kServer = "0123456789abcdef";
constexpr const char* kRoot = "a1a1a1a1a1a1a1a1";

std::string item(const std::string& rel) { return std::string("remote:") + kServer + "/" + kRoot + "/" + rel; }

struct scratch {
  fs::path dir = fs::temp_directory_path() / ("mv_mobile_albums_" + album::random_hex(8));
  std::string file = (dir / "albums" / "albums-library.json").string();
  ~scratch() {
    (void)mv_mobile_albums_forget(file.c_str());
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

// One call: the status, and the answer parsed when there is one.
struct reply {
  int32_t status = -1;
  std::optional<mv::json::value> json;
  std::string text;
};

reply call(const std::string& file, const std::string& request) {
  reply r;
  char* out = nullptr;
  r.status = mv_mobile_albums_call(file.c_str(), request.c_str(), &out);
  if (out) {
    r.text = out;
    r.json = mv::json::parse(r.text, 8);
    mv_mobile_albums_free(out);
  }
  return r;
}

std::string str(const mv::json::value& v, const char* key) {
  const std::string* s = v.str(key);
  return s ? *s : std::string();
}

}  // namespace

TEST_CASE("mobile albums: create, add, order, cover, rename, pin, delete and restore", "[mobile-albums]") {
  scratch s;
  const std::string a = item("2024/a.jpg"), b = item("2024/b.jpg"), c = item("2025/c.mov");

  auto made = call(s.file, R"({"do":"create","name":"Lisbon","items":[")" + a + R"(",")" + b + R"("]})");
  REQUIRE(made.status == MV_ALBUMS_OK);
  const std::string id = str(*made.json, "id");
  REQUIRE(id.size() == 32);
  const auto* first_entries = made.json->find("entries");
  REQUIRE(first_entries);
  REQUIRE(first_entries->a.size() == 2);
  CHECK(fs::exists(s.file));  // its folder made on the first save

  auto added = call(s.file, R"({"do":"add","id":")" + id + R"(","items":[")" + c + R"(",")" + a + R"("]})");
  REQUIRE(added.status == MV_ALBUMS_OK);
  const auto& e = added.json->find("entries")->a;
  REQUIRE(e.size() == 2);
  CHECK(e[1].s == first_entries->a[0].s);  // a is in it once

  auto items = call(s.file, R"({"do":"items","id":")" + id + R"("})");
  REQUIRE(items.status == MV_ALBUMS_OK);
  const auto& rows = items.json->find("items")->a;
  REQUIRE(rows.size() == 3);
  CHECK(str(rows[0], "path") == a);
  CHECK(str(rows[1], "path") == b);
  CHECK(str(rows[2], "path") == c);
  CHECK(str(rows[2], "name") == "c.mov");
  CHECK(str(rows[0], "state") == "remote");
  CHECK(str(*items.json, "cover") == str(rows[0], "entry"));
  const std::string ea = str(rows[0], "entry"), eb = str(rows[1], "entry"), ec = str(rows[2], "entry");

  // c to the front, then b is the cover.
  REQUIRE(call(s.file, R"({"do":"move","id":")" + id + R"(","entry":")" + ec + R"(","before":")" +
                           ea + R"("})").status == MV_ALBUMS_OK);
  REQUIRE(call(s.file, R"({"do":"cover","id":")" + id + R"(","entry":")" + eb + R"("})").status ==
          MV_ALBUMS_OK);
  items = call(s.file, R"({"do":"items","id":")" + id + R"("})");
  const auto& moved = items.json->find("items")->a;
  CHECK(str(moved[0], "path") == c);
  CHECK(str(*items.json, "cover") == eb);

  // Remove takes it out; the rest stay in order.
  REQUIRE(call(s.file, R"({"do":"remove","id":")" + id + R"(","entries":[")" + ea + R"("]})").status ==
          MV_ALBUMS_OK);
  items = call(s.file, R"({"do":"items","id":")" + id + R"("})");
  CHECK(items.json->find("items")->a.size() == 2);

  // A second album, pinned, comes first; order puts the other back in front of it among the unpinned.
  const std::string id2 = str(*call(s.file, R"({"do":"create","name":"Alpha"})").json, "id");
  REQUIRE(call(s.file, R"({"do":"rename","id":")" + id + R"(","name":"Lisbon 2024"})").status == MV_ALBUMS_OK);
  auto list = call(s.file, R"({"do":"list"})");
  REQUIRE(list.status == MV_ALBUMS_OK);
  CHECK(str(list.json->find("albums")->a[0], "name") == "Alpha");  // by name until ordered
  REQUIRE(call(s.file, R"({"do":"order","id":")" + id + R"(","before":")" + id2 + R"("})").status == MV_ALBUMS_OK);
  list = call(s.file, R"({"do":"list"})");
  CHECK(str(list.json->find("albums")->a[0], "id") == id);
  REQUIRE(call(s.file, R"({"do":"pin","id":")" + id2 + R"(","pinned":true})").status == MV_ALBUMS_OK);
  list = call(s.file, R"({"do":"list"})");
  const auto& live = list.json->find("albums")->a;
  REQUIRE(live.size() == 2);
  CHECK(str(live[0], "id") == id2);
  CHECK(live[0].boolean("pinned") == true);
  CHECK(str(live[1], "name") == "Lisbon 2024");
  CHECK(live[1].integer("count") == 2);
  CHECK(str(live[1], "cover") == b);
  CHECK(str(live[1], "kind") == "album");
  CHECK(str(live[1], "origin") == "owner");
  CHECK(list.json->boolean("read_only") == false);

  // containing: by the item's name.
  auto in = call(s.file, R"({"do":"containing","path":")" + b + R"("})");
  REQUIRE(in.status == MV_ALBUMS_OK);
  REQUIRE(in.json->find("albums")->a.size() == 1);
  CHECK(in.json->find("albums")->a[0].s == id);

  // Delete is a flag: listed under deleted, and restored with everything.
  REQUIRE(call(s.file, R"({"do":"delete","id":")" + id + R"("})").status == MV_ALBUMS_OK);
  list = call(s.file, R"({"do":"list"})");
  CHECK(list.json->find("albums")->a.size() == 1);
  REQUIRE(list.json->find("deleted")->a.size() == 1);
  CHECK(list.json->find("deleted")->a[0].integer("count") == 2);
  REQUIRE(call(s.file, R"({"do":"restore","id":")" + id + R"("})").status == MV_ALBUMS_OK);
  CHECK(call(s.file, R"({"do":"list"})").json->find("albums")->a.size() == 2);

  // What is on disk is the shared format: the desktop's store reads it.
  album::store other(s.file);
  REQUIRE(other.load());
  other.read([&](const album::state& st) {
    const auto* col = album::find(st, id);
    REQUIRE(col);
    CHECK(col->name.v == "Lisbon 2024");
    const auto ordered = album::ordered(*col);
    REQUIRE(ordered.size() == 2);
    CHECK(ordered[0]->ref.src == album::source::server);
    CHECK(ordered[0]->ref.library == kServer);
    CHECK(ordered[0]->ref.path == std::string(kRoot) + "/2025/c.mov");
  });
}

TEST_CASE("mobile albums: only items the phone can name are taken", "[mobile-albums]") {
  scratch s;
  const std::string id = str(*call(s.file, R"({"do":"create","name":"X"})").json, "id");
  const auto add = [&](const std::string& name) {
    return call(s.file, R"({"do":"add","id":")" + id + R"(","items":[")" + name + R"("]})").status;
  };
  CHECK(add("photos:ABCD-1234/L0/001") == MV_ALBUMS_OK);
  CHECK(add("/var/mobile/a.jpg") == MV_ALBUMS_INVALID);              // a phone file: none to refer to
  CHECK(add("remote:0123/a1a1a1a1a1a1a1a1/x.jpg") == MV_ALBUMS_INVALID);  // not a server id
  CHECK(add(std::string("remote:") + kServer + "/" + kRoot) == MV_ALBUMS_INVALID);  // no path
  CHECK(add(std::string("remote:") + kServer + "/" + kRoot + "/a/../b.jpg") == MV_ALBUMS_INVALID);
  CHECK(add(std::string("remote:") + kServer + "/" + kRoot + "/dir/") == MV_ALBUMS_INVALID);
  CHECK(add("photos:") == MV_ALBUMS_INVALID);
  CHECK(call(s.file, R"({"do":"add","id":"nope","items":[")" + item("a.jpg") + R"("]})").status == MV_ALBUMS_INVALID);
  CHECK(call(s.file, R"({"do":"items","id":"nope"})").status == MV_ALBUMS_INVALID);
  CHECK(call(s.file, R"({"do":"follow","id":")" + id + R"("})").status == MV_ALBUMS_INVALID);  // desktop only
  CHECK(call(s.file, R"({"do":"create","name":""})").status == MV_ALBUMS_INVALID);
  CHECK(call(s.file, "not json").status == MV_ALBUMS_INVALID);
  auto items = call(s.file, R"({"do":"items","id":")" + id + R"("})");
  REQUIRE(items.json->find("items")->a.size() == 1);
  CHECK(str(items.json->find("items")->a[0], "path") == "photos:ABCD-1234/L0/001");
}

TEST_CASE("mobile albums: a suggestion kept or dismissed is never pending again", "[mobile-albums]") {
  scratch s;
  const std::string trip = R"({"kind":"trip","first":20240503,"last":20240507,"place":"38,-10","people":[],)"
                           R"("name":"Lisbon, 3–7 May 2024","items":[")" + item("t/1.jpg") + R"(",")" +
                           item("t/2.jpg") + R"("],"cover":1})";
  const std::string day = R"({"kind":"on-this-day","first":20211214,"last":20211214,"place":"","people":[],)"
                          R"("name":"On this day, 2021","items":[")" + item("d/1.jpg") + R"("],"cover":0})";
  const std::string offered = R"({"do":"pending","suggestions":[)" + trip + "," + day + "]}";

  auto pending = call(s.file, offered);
  REQUIRE(pending.status == MV_ALBUMS_OK);
  const auto& id_rows = pending.json->find("ids")->a;
  REQUIRE(id_rows.size() == 2);
  const std::string trip_id = id_rows[0].s;
  // The id is the shared formula, so the desktop and the timeline name it the same.
  CHECK(trip_id == album::suggestion_id(album::kind::trip, 20240503, 20240507, "38,-10", {}));
  CHECK(pending.json->find("pending")->a.size() == 2);

  auto kept = call(s.file, R"({"do":"keep","suggestion":)" + trip + "}");
  REQUIRE(kept.status == MV_ALBUMS_OK);
  CHECK(str(*kept.json, "id") == trip_id);
  REQUIRE(call(s.file, R"({"do":"dismiss","suggestion":)" + day + "}").status == MV_ALBUMS_OK);

  pending = call(s.file, offered);
  CHECK(pending.json->find("pending")->a.empty());
  // Answered once: a second answer changes nothing.
  CHECK(call(s.file, R"({"do":"keep","suggestion":)" + day + "}").status == MV_ALBUMS_INVALID);

  auto list = call(s.file, R"({"do":"list"})");
  const auto& live = list.json->find("albums")->a;
  REQUIRE(live.size() == 1);  // the dismissed one is a record, not a collection
  CHECK(str(live[0], "kind") == "trip");
  CHECK(str(live[0], "origin") == "app");
  CHECK(str(live[0], "name") == "Lisbon, 3–7 May 2024");
  CHECK(live[0].integer("first") == 20240503);
  CHECK(str(live[0], "cover") == item("t/2.jpg"));

  // Deleting a kept suggestion does not bring it back.
  REQUIRE(call(s.file, R"({"do":"delete","id":")" + trip_id + R"("})").status == MV_ALBUMS_OK);
  CHECK(call(s.file, offered).json->find("pending")->a.empty());
}

TEST_CASE("mobile albums: a file it cannot read is kept as it is and edits are refused", "[mobile-albums]") {
  scratch s;
  fs::create_directories(fs::path(s.file).parent_path());
  { std::ofstream(s.file) << R"({"format":99,"collections":[]})"; }
  auto list = call(s.file, R"({"do":"list"})");
  REQUIRE(list.status == MV_ALBUMS_OK);
  CHECK(list.json->boolean("read_only") == true);
  CHECK(call(s.file, R"({"do":"create","name":"X"})").status == MV_ALBUMS_READ_ONLY);
  std::ifstream in(s.file);
  std::stringstream text;
  text << in.rdbuf();
  CHECK(text.str() == R"({"format":99,"collections":[]})");

  // Forget closes it and deletes the file; the next call starts an empty store.
  CHECK(mv_mobile_albums_forget(s.file.c_str()) == MV_ALBUMS_OK);
  CHECK_FALSE(fs::exists(s.file));
  const auto before = mv_mobile_albums_generation();
  CHECK(call(s.file, R"({"do":"create","name":"X"})").status == MV_ALBUMS_OK);
  CHECK(mv_mobile_albums_generation() > before);
}

TEST_CASE("mobile albums: the outbox sends an edit once, and the server's answer merges in", "[mobile-albums]") {
  scratch s;
  auto made = call(s.file, R"({"do":"create","name":"Trip","items":[")" + item("a.jpg") + R"("]})");
  REQUIRE(made.status == MV_ALBUMS_OK);
  const std::string id = str(*made.json, "id");
  auto box = call(s.file, R"({"do":"outbox"})");
  REQUIRE(box.status == MV_ALBUMS_OK);
  CHECK(box.json->integer("rev") == 0);
  const mv::json::value* pieces = box.json->find("pieces");
  REQUIRE(pieces);
  REQUIRE(pieces->a.size() == 1);
  CHECK(pieces->a[0].s.find("Trip") != std::string::npos);

  // The server's answer: this phone's album as it took it, and another device's album.
  album::state server;
  auto mine = album::decode(pieces->a[0].s);
  REQUIRE(mine);
  album::merge(server, *mine);
  album::clock pc("pc");
  int n = 0;
  album::editor ed{server, pc, 9'000'000'000'000, [&](std::size_t digits) {
                     std::string out = "f" + std::to_string(++n);
                     out.resize(digits, '0');
                     return out;
                   }};
  const std::string theirs = ed.create("From the PC");
  REQUIRE_FALSE(theirs.empty());
  mv::json::writer w;
  w.begin_object().key("do").string("merge_server").key("state").string(album::encode(server)).key("rev").integer(7);
  w.key("upto").begin_object();
  const mv::json::value* upto = box.json->find("upto");
  REQUIRE(upto);
  w.key("ms").integer(*upto->integer("ms")).key("n").integer(*upto->integer("n")).key("dev").string(*upto->str("dev"));
  w.end_object().end_object();
  REQUIRE(call(s.file, w.take()).status == MV_ALBUMS_OK);

  auto list = call(s.file, R"({"do":"list"})");
  REQUIRE(list.status == MV_ALBUMS_OK);
  CHECK(list.json->find("albums")->a.size() == 2);
  // This phone's album was sent; the PC's, newer than the mark, goes back once (a merge of what the
  // server has changes nothing there), and then nothing waits. The next sync asks from revision 7.
  auto after = call(s.file, R"({"do":"outbox"})");
  REQUIRE(after.json->find("pieces")->a.size() == 1);
  CHECK(after.json->find("pieces")->a[0].s.find("From the PC") != std::string::npos);
  CHECK(after.json->integer("rev") == 7);
  {
    mv::json::writer m;
    const mv::json::value* up = after.json->find("upto");
    m.begin_object().key("do").string("merge_server").key("state").string(album::encode(server)).key("rev").integer(7);
    m.key("upto").begin_object().key("ms").integer(*up->integer("ms")).key("n").integer(*up->integer("n"));
    m.key("dev").string(*up->str("dev")).end_object().end_object();
    REQUIRE(call(s.file, m.take()).status == MV_ALBUMS_OK);
  }
  CHECK(call(s.file, R"({"do":"outbox"})").json->find("pieces")->a.empty());
  // An edit made after is sent next time; a bad answer is refused.
  REQUIRE(call(s.file, R"({"do":"rename","id":")" + id + R"(","name":"Lisbon"})").status == MV_ALBUMS_OK);
  CHECK(call(s.file, R"({"do":"outbox"})").json->find("pieces")->a.size() == 1);
  CHECK(call(s.file, R"({"do":"merge_server","state":"nope","rev":8})").status == MV_ALBUMS_INVALID);
}

// #833: the phone skips a blurred first item for another, as the desktop's cover_of does, but leaves
// a cover the album stores. The list says which of the two its cover is.
TEST_CASE("mobile albums: the list says whether the cover is stored or the first item standing in", "[mobile-albums][sensitive]") {
  scratch s;
  const std::string a = item("a.jpg"), b = item("b.jpg");
  const std::string id =
      str(*call(s.file, R"({"do":"create","name":"X","items":[")" + a + R"(",")" + b + R"("]})").json, "id");
  // Answers are kept whole: a row points into its reply.
  const auto cover_is = [&](const std::string& album_id, const std::string& path, bool chosen) {
    const auto list = call(s.file, R"({"do":"list"})");
    REQUIRE(list.status == MV_ALBUMS_OK);
    for (const auto& row : list.json->find("albums")->a) {
      if (str(row, "id") != album_id) continue;
      CHECK(str(row, "cover") == path);
      CHECK(row.boolean("cover_chosen") == chosen);
      return;
    }
    FAIL("no such album");
  };
  cover_is(id, a, false);
  const auto items = call(s.file, R"({"do":"items","id":")" + id + R"("})");
  const auto& rows = items.json->find("items")->a;
  REQUIRE(rows.size() == 2);
  const std::string ea = str(rows[0], "entry"), eb = str(rows[1], "entry");
  const auto set = [&](const std::string& entry) {
    return call(s.file, R"({"do":"cover","id":")" + id + R"(","entry":")" + entry + R"("})").status;
  };
  REQUIRE(set(ea) == MV_ALBUMS_OK);
  cover_is(id, a, true);  // the first item, but chosen
  REQUIRE(set(eb) == MV_ALBUMS_OK);
  cover_is(id, b, true);
  // Chosen, then taken out of the album: the first item stands in again.
  REQUIRE(call(s.file, R"({"do":"remove","id":")" + id + R"(","entries":[")" + eb + R"("]})").status == MV_ALBUMS_OK);
  cover_is(id, a, false);
  REQUIRE(set("") == MV_ALBUMS_OK);
  cover_is(id, a, false);
  // An empty album has no cover, chosen or not.
  const std::string empty = str(*call(s.file, R"({"do":"create","name":"Empty"})").json, "id");
  cover_is(empty, "", false);
  // A kept suggestion stores the cover it was offered with.
  const auto kept = call(s.file, R"({"do":"keep","suggestion":{"kind":"trip","first":20240503,"last":20240507,)"
                                 R"("place":"38,-10","people":[],"name":"Lisbon","items":[")" + a + R"(",")" + b +
                                 R"("],"cover":1}})");
  REQUIRE(kept.status == MV_ALBUMS_OK);
  cover_is(str(*kept.json, "id"), b, true);
}

// The albums op carries each album's whole state, so either end picks a cover for itself: nothing on
// the wire changed, and an older phone or server still gets a cover.
TEST_CASE("mobile albums: a server album's cover needs nothing new from the server", "[mobile-albums][sensitive]") {
  scratch s;
  album::state server;
  album::clock pc("pc");
  int n = 0;
  album::editor ed{server, pc, 1'000'000, [&](std::size_t digits) {
                     std::string out = "e" + std::to_string(++n);
                     out.resize(digits, '0');
                     return out;
                   }};
  const auto ref = [](const std::string& rel) {
    album::item_ref r;
    r.src = album::source::server;
    r.library = kServer;
    r.path = std::string(kRoot) + "/" + rel;
    return r;
  };
  const std::string plain = ed.create("Plain"), chosen = ed.create("Chosen");
  REQUIRE(ed.add(plain, {ref("a.jpg"), ref("b.jpg")}).size() == 2);
  const auto entries = ed.add(chosen, {ref("a.jpg"), ref("b.jpg")});
  REQUIRE(entries.size() == 2);
  REQUIRE(ed.set_cover(chosen, entries[1]));

  const std::string sent = album::encode(server);
  CHECK(sent.find("cover_chosen") == std::string::npos);
  mv::json::writer w;
  w.begin_object().key("do").string("merge_server").key("state").string(sent).key("rev").integer(1).end_object();
  REQUIRE(call(s.file, w.take()).status == MV_ALBUMS_OK);

  const auto list = call(s.file, R"({"do":"list"})");
  REQUIRE(list.json->find("albums")->a.size() == 2);
  for (const auto& row : list.json->find("albums")->a) {
    const bool is_chosen = str(row, "id") == chosen;
    CHECK(str(row, "cover") == item(is_chosen ? "b.jpg" : "a.jpg"));
    CHECK(row.boolean("cover_chosen") == is_chosen);
  }
  // What this phone sends back is the shared state alone.
  const auto box = call(s.file, R"({"do":"outbox"})");
  CHECK(box.text.find("cover_chosen") == std::string::npos);
}
