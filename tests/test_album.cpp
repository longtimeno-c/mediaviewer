// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Albums (docs/plans/albums.md): the model, its merge and conflict rule (§4), the file format,
// order keys, finding a moved file (§1) and the store.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>

#include "album/album.h"
#include "album/store.h"

namespace album = mv::album;
namespace fs = std::filesystem;

namespace {

// Deterministic ids for a device: "<tag><counter>" padded to the length asked.
struct ids {
  char tag;
  int n = 0;
  std::string operator()(std::size_t digits) {
    std::string s = std::string(1, tag) + std::to_string(++n);
    std::string hex;
    for (char c : s) {
      static constexpr char k[] = "0123456789abcdef";
      hex.push_back(k[(c >> 4) & 0xF]);
      hex.push_back(k[c & 0xF]);
    }
    hex.resize(digits, '0');
    return hex;
  }
};

album::item_ref file(const std::string& path, const std::string& print = {}) {
  album::item_ref r;
  r.src = album::source::file;
  r.path = path;
  r.size = 100;
  r.print = print;
  return r;
}

album::item_ref on_server(const std::string& root, const std::string& rel) {
  album::item_ref r;
  r.src = album::source::server;
  r.library = "lib1";
  r.path = album::server_path(root, rel);
  return r;
}

struct device {
  album::state s;
  album::clock c;
  ids gen;
  std::int64_t now = 1000;
  explicit device(const char* name, char tag) : c(name), gen{tag} {}
  album::editor ed() {
    now += 10;
    return album::editor{s, c, now, std::ref(gen)};
  }
  // Takes the other's state the way a sync does.
  void pull(const device& o) {
    album::merge(s, o.s);
    c.observe(album::newest(o.s));
  }
};

std::vector<std::string> paths(const album::state& s, const std::string& id) {
  std::vector<std::string> out;
  for (const album::entry* e : album::ordered(*album::find(s, id))) out.push_back(e->ref.path);
  return out;
}

std::string print_of(char c) { return std::string(64, c); }

}  // namespace

TEST_CASE("album clock: stamps keep rising even when the wall clock goes back", "[album]") {
  album::clock c("dev");
  const auto a = c.tick(5000);
  const auto b = c.tick(4000);  // clock set back
  const auto d = c.tick(5000);
  CHECK(a < b);
  CHECK(b < d);
  album::stamp far{9000, 3, "other"};
  c.observe(far);
  CHECK(c.tick(100) > far);
}

TEST_CASE("album order keys: always strictly between, and short", "[album]") {
  CHECK(album::between("", "") == "i");
  std::string lo = album::between("", "");
  std::string hi;
  // Append a hundred times, then insert repeatedly at the front and in one gap.
  std::vector<std::string> keys{lo};
  for (int i = 0; i < 100; ++i) keys.push_back(album::between(keys.back(), ""));
  for (std::size_t i = 1; i < keys.size(); ++i) REQUIRE(keys[i - 1] < keys[i]);
  CHECK(keys.back().size() <= 4);
  std::string a = keys[10], b = keys[11];
  for (int i = 0; i < 200; ++i) {
    const std::string m = album::between(a, b);
    REQUIRE(a < m);
    REQUIRE(m < b);
    b = m;
  }
  std::string front = keys.front();
  for (int i = 0; i < 200; ++i) {
    const std::string m = album::between("", front);
    REQUIRE(m < front);
    REQUIRE(!m.empty());
    front = m;
  }
}

TEST_CASE("album edits: create, add, re-add, remove, reorder, cover", "[album]") {
  device mac("mac", 'a');
  auto e = mac.ed();
  const std::string id = e.create("Lisbon");
  REQUIRE(id.size() == 32);
  CHECK(e.create("").empty());
  CHECK(e.create(std::string(300, 'x')).empty());
  CHECK(e.create("   ").empty());

  auto added = mac.ed().add(id, {file("/a.jpg", print_of('1')), file("/b.jpg", print_of('2')), file("/c.jpg")});
  REQUIRE(added.size() == 3);
  CHECK(paths(mac.s, id) == std::vector<std::string>{"/a.jpg", "/b.jpg", "/c.jpg"});

  // The same file again, even under another name (same fingerprint): not added twice.
  auto again = mac.ed().add(id, {file("/renamed-a.jpg", print_of('1'))});
  REQUIRE(again.size() == 1);
  CHECK(again[0] == added[0]);
  CHECK(album::ordered(*album::find(mac.s, id)).size() == 3);

  // Reorder: c before a.
  REQUIRE(mac.ed().move(id, added[2], added[0]));
  CHECK(paths(mac.s, id) == std::vector<std::string>{"/c.jpg", "/a.jpg", "/b.jpg"});
  // To the end.
  REQUIRE(mac.ed().move(id, added[2], ""));
  CHECK(paths(mac.s, id) == std::vector<std::string>{"/a.jpg", "/b.jpg", "/c.jpg"});

  // Cover: the chosen one, then the first once that one is removed.
  REQUIRE(mac.ed().set_cover(id, added[1]));
  CHECK(album::cover_of(*album::find(mac.s, id))->id == added[1]);
  REQUIRE(mac.ed().remove(id, {added[1]}));
  CHECK(album::cover_of(*album::find(mac.s, id))->id == added[0]);
  CHECK(paths(mac.s, id) == std::vector<std::string>{"/a.jpg", "/c.jpg"});

  // Re-adding a removed item brings the same entry back, at the end.
  auto back = mac.ed().add(id, {file("/b.jpg", print_of('2'))});
  REQUIRE(back.size() == 1);
  CHECK(back[0] == added[1]);
  CHECK(paths(mac.s, id) == std::vector<std::string>{"/a.jpg", "/c.jpg", "/b.jpg"});

  // Unknown album or entry: refused, nothing changed.
  CHECK_FALSE(mac.ed().rename("nope", "x"));
  CHECK_FALSE(mac.ed().remove(id, {"0000000000000000"}));
  CHECK_FALSE(mac.ed().move(id, "0000000000000000", ""));
  CHECK_FALSE(mac.ed().set_cover(id, "0000000000000000"));
}

// #833: with no cover chosen, a picture blurred for sensitive content is passed over for the
// next item; a chosen one stays, and an album of nothing else keeps its first.
TEST_CASE("album cover: a sensitive picture only when chosen or alone", "[album][sensitive]") {
  device mac("mac", 'a');
  const std::string id = mac.ed().create("Beach");
  auto added = mac.ed().add(id, {file("/a.jpg"), file("/b.jpg"), file("/c.jpg")});
  REQUIRE(added.size() == 3);
  const auto avoid_a = [](const album::item_ref& r) { return r.path == "/a.jpg"; };
  const album::collection& a = *album::find(mac.s, id);
  CHECK(album::cover_of(a)->ref.path == "/a.jpg");
  CHECK(album::cover_of(a, avoid_a)->ref.path == "/b.jpg");
  CHECK(album::cover_of(a, {})->ref.path == "/a.jpg");
  CHECK(album::cover_of(a, [](const album::item_ref&) { return true; })->ref.path == "/a.jpg");
  // The owner's own choice holds.
  REQUIRE(mac.ed().set_cover(id, added[0]));
  CHECK(album::cover_of(*album::find(mac.s, id), avoid_a)->ref.path == "/a.jpg");
}

TEST_CASE("album: an item can be in many albums", "[album]") {
  device mac("mac", 'a');
  const std::string a = mac.ed().create("Trip");
  const std::string b = mac.ed().create("Best");
  mac.ed().add(a, {file("/x.jpg", print_of('9'))});
  mac.ed().add(b, {file("/x.jpg", print_of('9'))});
  CHECK(paths(mac.s, a) == std::vector<std::string>{"/x.jpg"});
  CHECK(paths(mac.s, b) == std::vector<std::string>{"/x.jpg"});
  const auto live = album::live(mac.s);
  REQUIRE(live.size() == 2);
  CHECK(live[0]->name.v == "Best");  // by name
}

TEST_CASE("album merge: commutative, idempotent, and converges whatever the order", "[album][sync]") {
  device mac("mac", 'a'), pc("pc", 'b'), phone("phone", 'c');
  const std::string id = mac.ed().create("Party");
  mac.ed().add(id, {on_server("r1", "p/1.jpg"), on_server("r1", "p/2.jpg")});
  pc.pull(mac);
  phone.pull(mac);

  // Offline: each does something.
  pc.ed().add(id, {on_server("r1", "p/3.jpg")});
  phone.ed().add(id, {on_server("r1", "p/4.jpg")});
  const auto first = album::ordered(*album::find(mac.s, id))[0]->id;
  mac.ed().remove(id, {first});

  // Merge in different orders on three fresh copies.
  album::state x, y, z;
  album::merge(x, mac.s), album::merge(x, pc.s), album::merge(x, phone.s);
  album::merge(y, phone.s), album::merge(y, mac.s), album::merge(y, pc.s);
  album::merge(z, pc.s), album::merge(z, phone.s), album::merge(z, mac.s), album::merge(z, pc.s);
  CHECK(album::encode(x) == album::encode(y));
  CHECK(album::encode(y) == album::encode(z));
  // Merging again changes nothing.
  CHECK(album::merge(x, y).changed.empty());
  // Adds on both devices survive; the remove on the Mac holds.
  const auto got = paths(x, id);
  CHECK(got.size() == 3);
  CHECK(std::find(got.begin(), got.end(), "r1/p/1.jpg") == got.end());
  CHECK(std::find(got.begin(), got.end(), "r1/p/3.jpg") != got.end());
  CHECK(std::find(got.begin(), got.end(), "r1/p/4.jpg") != got.end());
}

TEST_CASE("album conflict rule: the later edit of a field wins", "[album][sync]") {
  device mac("mac", 'a'), phone("phone", 'c');
  const std::string id = mac.ed().create("Untitled");
  phone.pull(mac);
  mac.ed().rename(id, "Mac's name");
  phone.now += 1000;  // later
  phone.ed().rename(id, "Phone's name");
  mac.pull(phone);
  phone.pull(mac);
  CHECK(album::find(mac.s, id)->name.v == "Phone's name");
  CHECK(album::find(phone.s, id)->name.v == "Phone's name");
}

TEST_CASE("album conflict rule: the same item added on two devices is one item", "[album][sync]") {
  device mac("mac", 'a'), pc("pc", 'b');
  const std::string id = mac.ed().create("Dogs");
  pc.pull(mac);
  mac.ed().add(id, {file("/dog.jpg", print_of('d'))});
  pc.ed().add(id, {file("/D:/dog.jpg", print_of('d'))});
  mac.pull(pc);
  CHECK(album::find(mac.s, id)->entries.size() == 2);   // both kept in the state...
  CHECK(album::ordered(*album::find(mac.s, id)).size() == 1);  // ...shown once
}

TEST_CASE("album conflict rule: remove vs add of the same entry, by time", "[album][sync]") {
  device mac("mac", 'a'), phone("phone", 'c');
  const std::string id = mac.ed().create("A");
  const auto e = mac.ed().add(id, {on_server("r", "x.jpg")});
  phone.pull(mac);
  // Phone removes it; later, the Mac (not having seen that) re-adds it after removing it itself.
  phone.ed().remove(id, e);
  mac.now = phone.now + 100;
  mac.ed().remove(id, e);
  mac.ed().add(id, {on_server("r", "x.jpg")});
  phone.pull(mac);
  mac.pull(phone);
  CHECK(paths(mac.s, id) == std::vector<std::string>{"r/x.jpg"});
  CHECK(paths(phone.s, id) == std::vector<std::string>{"r/x.jpg"});
}

TEST_CASE("album conflict rule: delete while another device edits keeps the edits, restorable", "[album][sync]") {
  device mac("mac", 'a'), phone("phone", 'c');
  const std::string id = mac.ed().create("Wedding");
  mac.ed().add(id, {on_server("r", "1.jpg")});
  phone.pull(mac);
  phone.ed().add(id, {on_server("r", "2.jpg")});  // offline
  mac.now = phone.now + 50;
  mac.ed().remove_album(id);  // later
  mac.pull(phone);
  phone.pull(mac);
  CHECK(album::live(phone.s).empty());
  REQUIRE(album::deleted(phone.s).size() == 1);
  // Restore brings everything back, the phone's add included.
  phone.now = mac.now + 50;
  REQUIRE(phone.ed().restore_album(id));
  mac.pull(phone);
  CHECK(album::live(mac.s).size() == 1);
  CHECK(paths(mac.s, id).size() == 2);
}

TEST_CASE("album conflict rule: concurrent reorders converge", "[album][sync]") {
  device mac("mac", 'a'), pc("pc", 'b');
  const std::string id = mac.ed().create("Order");
  const auto e = mac.ed().add(id, {on_server("r", "1"), on_server("r", "2"), on_server("r", "3"), on_server("r", "4")});
  pc.pull(mac);
  mac.ed().move(id, e[3], e[0]);  // 4 to the front
  pc.ed().move(id, e[2], e[0]);   // 3 to the front
  mac.pull(pc);
  pc.pull(mac);
  CHECK(paths(mac.s, id) == paths(pc.s, id));
  const auto got = paths(mac.s, id);
  CHECK(got.size() == 4);
  CHECK(got[2] == "r/1");
  CHECK(got[3] == "r/2");
}

TEST_CASE("album merge fills in a fingerprint learnt elsewhere without a new stamp", "[album][sync]") {
  device phone("phone", 'c'), mac("mac", 'a');
  const std::string id = phone.ed().create("From the phone");
  phone.ed().add(id, {on_server("r", "x.jpg")});
  mac.pull(phone);
  const auto before = album::newest(mac.s);
  album::item_ref known = on_server("r", "x.jpg");
  known.print = print_of('f');
  known.size = 1234;
  for (auto& [eid, e] : mac.s.collections.at(id).entries) CHECK(album::fill_ref(e, known));
  CHECK(album::newest(mac.s) == before);
  phone.pull(mac);
  CHECK(album::ordered(*album::find(phone.s, id))[0]->ref.print == print_of('f'));
}

TEST_CASE("album changed_since sends only what changed", "[album][sync]") {
  device mac("mac", 'a');
  const std::string a = mac.ed().create("A");
  const auto mark = album::newest(mac.s);
  const std::string b = mac.ed().create("B");
  const auto delta = album::changed_since(mac.s, mark);
  CHECK(delta.collections.size() == 1);
  CHECK(delta.collections.count(b) == 1);
}

TEST_CASE("album compact erases only long-deleted, unedited things", "[album]") {
  device mac("mac", 'a');
  const std::string a = mac.ed().create("Old");
  const std::string b = mac.ed().create("Keep");
  const auto e = mac.ed().add(b, {on_server("r", "1"), on_server("r", "2")});
  mac.ed().remove_album(a);
  mac.ed().remove(b, {e[0]});
  CHECK(album::compact(mac.s, mac.now + 1000) == 0);
  CHECK(album::compact(mac.s, mac.now + album::kKeepDeletedMs + 1000) == 2);
  CHECK(album::find(mac.s, a) == nullptr);
  CHECK(album::find(mac.s, b)->entries.size() == 1);
}

TEST_CASE("album file format round-trips and refuses what it does not know", "[album]") {
  device mac("mac", 'a');
  const std::string id = mac.ed().create("Café ☕");
  auto f = file("/a b/ü.jpg", print_of('a'));
  f.taken_at = 1717171717;
  mac.ed().add(id, {f, on_server("r", "x/y.mov")});
  album::item_ref p;
  p.src = album::source::photos;
  p.path = "ABC-123/L0/001";
  mac.ed().add(id, {p});
  mac.ed().remove_album(id);
  const std::string text = album::encode(mac.s);
  const auto back = album::decode(text);
  REQUIRE(back);
  CHECK(album::encode(*back) == text);
  CHECK(album::find(*back, id)->entries.size() == 3);

  CHECK_FALSE(album::decode(""));
  CHECK_FALSE(album::decode("{\"format\":2,\"collections\":[]}"));
  CHECK_FALSE(album::decode("{\"format\":1,\"collections\":[{\"id\":\"x\"}]}"));
  CHECK(album::decode("{\"format\":1,\"collections\":[],\"later\":true}"));
}

TEST_CASE("album resolve: here, moved by fingerprint, missing, remote", "[album]") {
  std::map<std::string, std::pair<std::uint64_t, std::string>> disk{
      {"/new/place.jpg", {100, print_of('1')}},
      {"/other.jpg", {100, print_of('2')}},
      {"/same.jpg", {100, print_of('3')}},
  };
  album::resolver r;
  r.size_of = [&](const std::string& p) -> std::optional<std::uint64_t> {
    auto it = disk.find(p);
    return it == disk.end() ? std::nullopt : std::optional(it->second.first);
  };
  r.print_of = [&](const std::string& p) { return disk.count(p) ? disk.at(p).second : std::string(); };
  r.same_size = [&](std::uint64_t size) {
    std::vector<album::candidate> out;
    for (const auto& [p, v] : disk) {
      if (v.first == size) out.push_back({p, size, 0});
    }
    return out;
  };
  CHECK(album::resolve(file("/same.jpg", print_of('3')), r).where == album::presence::here);
  const auto moved = album::resolve(file("/old/place.jpg", print_of('1')), r);
  CHECK(moved.where == album::presence::moved);
  CHECK(moved.path == "/new/place.jpg");
  // A different file now sits at the old path: not the same item.
  const auto replaced = album::resolve(file("/other.jpg", print_of('1')), r);
  CHECK(replaced.where == album::presence::moved);
  CHECK(replaced.path == "/new/place.jpg");
  CHECK(album::resolve(file("/gone.jpg", print_of('7')), r).where == album::presence::missing);
  CHECK(album::resolve(file("/gone.jpg"), r).where == album::presence::missing);  // no print: no search
  CHECK(album::resolve(on_server("r", "a"), r).where == album::presence::remote);
  // Without an index (no candidates), a move is missing.
  r.same_size = nullptr;
  CHECK(album::resolve(file("/old/place.jpg", print_of('1')), r).where == album::presence::missing);
}

TEST_CASE("album fingerprint: head, tail and size; never the whole file", "[album]") {
  const fs::path dir = fs::temp_directory_path() / ("mv_album_fp_" + album::random_hex(8));
  fs::create_directories(dir);
  auto write = [&](const char* name, std::size_t n, std::uint8_t seed, std::size_t flip_at = SIZE_MAX) {
    std::vector<std::uint8_t> b(n);
    for (std::size_t i = 0; i < n; ++i) b[i] = static_cast<std::uint8_t>(i * 31 + seed);
    if (flip_at < n) b[flip_at] ^= 0xFF;
    std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(n));
    return (dir / name).string();
  };
  const auto a = write("a.bin", 300000, 1);
  const auto a2 = write("a-copy.bin", 300000, 1);
  const auto mid = write("a-mid.bin", 300000, 1, 150000);   // differs only in the middle
  const auto tail = write("a-tail.bin", 300000, 1, 299999);  // differs in the tail
  const auto small = write("s.bin", 1000, 1);
  CHECK(album::fingerprint_file(a).size() == 64);
  CHECK(album::fingerprint_file(a) == album::fingerprint_file(a2));
  CHECK(album::fingerprint_file(a) == album::fingerprint_file(mid));  // documented: middle unread
  CHECK(album::fingerprint_file(a) != album::fingerprint_file(tail));
  CHECK(album::fingerprint_file(small).size() == 64);
  CHECK(album::fingerprint_file((dir / "none").string()).empty());
  fs::remove_all(dir);
}

TEST_CASE("album store: saves every edit, survives reload, never overwrites a bad file", "[album]") {
  const fs::path dir = fs::temp_directory_path() / ("mv_album_store_" + album::random_hex(8));
  const std::string path = (dir / "albums.json").string();
  std::string id;
  {
    album::store st(path);
    REQUIRE(st.load());
    REQUIRE(st.edit(1000, [&](album::editor& e) {
      id = e.create("Kept");
      return !id.empty();
    }));
    CHECK_FALSE(st.edit(1001, [&](album::editor& e) { return e.rename("nope", "x"); }));
  }
  {
    album::store st(path);
    REQUIRE(st.load());
    bool found = false;
    st.read([&](const album::state& s) { found = album::find(s, id) && album::find(s, id)->name.v == "Kept"; });
    CHECK(found);
  }
  std::ofstream(path, std::ios::trunc) << "{not json";
  {
    album::store st(path);
    CHECK_FALSE(st.load());
    CHECK(st.read_only());
    CHECK_FALSE(st.edit(2000, [&](album::editor& e) { return !e.create("x").empty(); }));
  }
  {
    std::ifstream in(path);  // closed before the folder goes (Windows will not remove an open file)
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text == "{not json");
  }
  fs::remove_all(dir);
}

// ---- collections: the shared type (owner, 2026-12-14) --------------------------------------

namespace {

album::suggestion lisbon_trip() {
  album::suggestion s;
  s.kind = album::kind::trip;
  s.first = 20260503;
  s.last = 20260507;
  s.place = "Lisbon";
  s.people = {"p2", "p1"};
  s.name = "Lisbon, 3–7 May 2026";
  s.items = {on_server("r", "l/1.jpg"), on_server("r", "l/2.jpg"), on_server("r", "l/3.jpg")};
  s.cover = 1;
  return s;
}

}  // namespace

TEST_CASE("collection suggestion ids: stable, and the documented formula", "[album][collection]") {
  const auto s = lisbon_trip();
  // Computed independently from the formula in album.h (FNV-1a 64, two offset bases).
  CHECK(album::suggestion_id(s) == "bd19eb75b2f574ea5cc9815446abff2f");
  // The timeline's own (PR #824 computes these without linking mv_album): they must agree.
  CHECK(album::suggestion_id(album::kind::on_this_day, 20241214, 20241214, "", {}) ==
        "bb07479a467b4e2cef67c305dfae7069");
  CHECK(album::suggestion_id(album::kind::trip, 20250501, 20250507, "38,-10", {}) ==
        "310faff3b8e126955344275390713216");
  // People in any order, items and name do not matter.
  auto t = s;
  t.people = {"p1", "p2"};
  t.items.pop_back();
  t.name = "Another name";
  CHECK(album::suggestion_id(t) == album::suggestion_id(s));
  // Kind, dates, place and people do.
  t = s;
  t.kind = album::kind::event;
  CHECK(album::suggestion_id(t) != album::suggestion_id(s));
  t = s;
  t.last = 20260508;
  CHECK(album::suggestion_id(t) != album::suggestion_id(s));
  t = s;
  t.place = "Porto";
  CHECK(album::suggestion_id(t) != album::suggestion_id(s));
  for (int k = 0; k < album::kKinds; ++k) {
    const auto kk = static_cast<album::kind>(k);
    CHECK(album::kind_of(album::kind_name(kk)) == kk);
  }
  CHECK(std::string(album::kind_name(album::kind::on_this_day)) == "on-this-day");
  CHECK_FALSE(album::kind_of("nope"));
}

TEST_CASE("collections: keep and dismiss, and an answered suggestion is never offered again", "[album][collection]") {
  device mac("mac", 'a');
  const std::string album_id = mac.ed().create("My album");
  auto trip = lisbon_trip();
  auto otd = trip;
  otd.kind = album::kind::on_this_day;
  otd.first = otd.last = 20251214;
  otd.place.clear();
  otd.people.clear();
  otd.name = "On this day, 2025";
  CHECK(album::pending(mac.s, {trip, otd}).size() == 2);

  const std::string kept = mac.ed().keep(trip);
  REQUIRE(kept == album::suggestion_id(trip));
  const album::collection* c = album::find(mac.s, kept);
  CHECK(c->kind == album::kind::trip);
  CHECK(c->origin == album::origin::app);
  CHECK(c->answer() == album::decision::kept);
  CHECK(c->first == 20260503);
  CHECK(c->place == "Lisbon");
  CHECK(c->people == std::vector<std::string>{"p1", "p2"});
  CHECK(paths(mac.s, kept).size() == 3);
  CHECK(album::cover_of(*c)->ref.path == "r/l/2.jpg");
  // An owner album is kind album, origin owner, kept.
  CHECK(album::find(mac.s, album_id)->kind == album::kind::album);
  CHECK(album::find(mac.s, album_id)->answer() == album::decision::kept);

  REQUIRE(mac.ed().dismiss(otd));
  CHECK(album::find(mac.s, album::suggestion_id(otd))->answer() == album::decision::dismissed);
  CHECK(album::find(mac.s, album::suggestion_id(otd))->entries.empty());

  // Recomputed (other items, other name): neither comes back.
  auto again = trip;
  again.items.pop_back();
  again.name = "Lisbon again";
  CHECK(album::pending(mac.s, {again, otd}).empty());
  CHECK(mac.ed().keep(again).empty());
  CHECK_FALSE(mac.ed().dismiss(again));
  // The Collections view: kept ones only, the album and the trip.
  CHECK(album::live(mac.s).size() == 2);
  // Deleting a kept suggestion does not bring it back either.
  REQUIRE(mac.ed().remove_album(kept));
  CHECK(album::pending(mac.s, {trip}).empty());
  // Empty suggestions are not kept.
  auto empty = otd;
  empty.first = empty.last = 20241214;
  empty.items.clear();
  CHECK(mac.ed().keep(empty).empty());
}

TEST_CASE("collections: a dismissal on one device holds on every device", "[album][collection][sync]") {
  device mac("mac", 'a'), phone("phone", 'c');
  const auto trip = lisbon_trip();
  REQUIRE(phone.ed().dismiss(trip));
  mac.pull(phone);
  CHECK(album::pending(mac.s, {trip}).empty());
  // Both answered offline, differently: the later answer wins everywhere.
  auto ev = trip;
  ev.kind = album::kind::event;
  REQUIRE(mac.ed().dismiss(ev));
  phone.now = mac.now + 100;
  REQUIRE_FALSE(phone.ed().keep(ev).empty());
  mac.pull(phone);
  phone.pull(mac);
  const auto id = album::suggestion_id(ev);
  CHECK(album::find(mac.s, id)->answer() == album::decision::kept);
  CHECK(album::encode(mac.s) == album::encode(phone.s));
}

TEST_CASE("collections: pinned first, then the owner's order, then by name", "[album][collection]") {
  device mac("mac", 'a');
  const std::string c = mac.ed().create("Cats");
  const std::string a = mac.ed().create("Apples");
  const std::string b = mac.ed().create("Boats");
  auto names = [&] {
    std::vector<std::string> out;
    for (const auto* x : album::live(mac.s)) out.push_back(x->name.v);
    return out;
  };
  CHECK(names() == std::vector<std::string>{"Apples", "Boats", "Cats"});
  REQUIRE(mac.ed().set_pinned(c, true));
  CHECK(names() == std::vector<std::string>{"Cats", "Apples", "Boats"});
  REQUIRE(mac.ed().move_collection(b, a));
  CHECK(names() == std::vector<std::string>{"Cats", "Boats", "Apples"});
  REQUIRE(mac.ed().move_collection(b, ""));
  CHECK(names() == std::vector<std::string>{"Cats", "Apples", "Boats"});
  REQUIRE(mac.ed().set_pinned(c, false));
  CHECK(names().size() == 3);
}

TEST_CASE("collections: compact keeps the records that stop a suggestion coming back", "[album][collection]") {
  device mac("mac", 'a');
  auto trip = lisbon_trip();
  auto ev = trip;
  ev.kind = album::kind::event;
  REQUIRE(mac.ed().dismiss(trip));
  const std::string kept = mac.ed().keep(ev);
  REQUIRE(mac.ed().remove_album(kept));
  album::compact(mac.s, mac.now + album::kKeepDeletedMs + 1000);
  CHECK(album::find(mac.s, album::suggestion_id(trip)));
  REQUIRE(album::find(mac.s, kept));
  CHECK(album::find(mac.s, kept)->entries.empty());
  CHECK(album::pending(mac.s, {trip, ev}).empty());
  // The collection fields round-trip through the file.
  const auto back = album::decode(album::encode(mac.s));
  REQUIRE(back);
  CHECK(album::encode(*back) == album::encode(mac.s));
  CHECK(album::find(*back, kept)->kind == album::kind::event);
  CHECK(album::find(*back, kept)->people == std::vector<std::string>{"p1", "p2"});
}

TEST_CASE("collections: a folder-following album refuses item edits and syncs its link", "[album][collection]") {
  device mac("mac", 'a'), pc("pc", 'b');
  const std::string id = mac.ed().create("Holiday folder");
  const auto e = mac.ed().add(id, {file("/h/1.jpg", print_of('1'))});
  REQUIRE(mac.ed().follow_folder(id, "/Users/me/Pictures/Holiday", true));
  const album::collection* c = album::find(mac.s, id);
  CHECK(c->follows_folder());
  CHECK(c->subfolders.v);
  CHECK(mac.ed().add(id, {file("/h/2.jpg", print_of('2'))}).empty());
  CHECK_FALSE(mac.ed().remove(id, e));
  CHECK_FALSE(mac.ed().move(id, e[0], ""));
  pc.pull(mac);
  CHECK(album::find(pc.s, id)->folder.v == "/Users/me/Pictures/Holiday");
  // Stop following: edits work again.
  REQUIRE(mac.ed().follow_folder(id, "", true));
  CHECK_FALSE(album::find(mac.s, id)->subfolders.v);
  CHECK(mac.ed().add(id, {file("/h/2.jpg", print_of('2'))}).size() == 1);
  const auto back = album::decode(album::encode(mac.s));
  REQUIRE(back);
  CHECK(album::encode(*back) == album::encode(mac.s));
}

TEST_CASE("albums: a big change goes as puts under the cap, and merging them in any order gives it whole",
          "[album]") {
  device mac("mac", 'a');
  const std::string big = mac.ed().create("Big");
  const std::string small = mac.ed().create("Small");
  std::vector<album::item_ref> items;
  for (int i = 0; i < 300; ++i) items.push_back(on_server("aaaaaaaaaaaaaaaa", "2024/IMG_" + std::to_string(i) + ".jpg"));
  REQUIRE(mac.ed().add(big, items).size() == 300);
  REQUIRE_FALSE(mac.ed().add(small, {on_server("aaaaaaaaaaaaaaaa", "x.jpg")}).empty());
  auto pieces = album::put_pieces(mac.s, 3500);
  REQUIRE(pieces.size() > 3);
  for (const auto& p : pieces) CHECK(p.size() <= 3500);
  CHECK(album::put_pieces(album::state{}, 3500).empty());
  std::reverse(pieces.begin(), pieces.end());
  album::state server;
  for (const auto& p : pieces) {
    auto in = album::decode(p);
    REQUIRE(in);
    album::merge(server, *in);
  }
  CHECK(album::encode(server) == album::encode(mac.s));
}
