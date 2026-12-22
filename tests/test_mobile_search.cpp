// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md M5 / M6 local half: src/mobile against a generation the publisher really
// builds. No model is loaded here: tools/ios/run-parity.sh proves the engine with the real tower.
#include "catch_compat.h"

#include <sqlite3.h>

#include <array>
#include <chrono>
#include <future>
#include <thread>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "addons/ai/catalog.h"
#include "addons/ai/index_db.h"
#include "addons/ai/tiers.h"
#include "core/json.h"
#include "infer/audio_models.h"
#include "infer/models.h"
#include "mobile/catalogue.h"
#include "mobile/mv_mobile_search.h"
#include "mobile/search.h"
#include "mobile/sound_tower.h"
#include "mobile/testing.h"
#include "mobile_generation_fixture.h"

namespace fs = std::filesystem;
namespace cat = mv::ai::catalog;

namespace {

struct generation_fixture {
  fs::path root;
  fs::path nas;
  fs::path gen;
  std::string uuid = "aaaaaaaa-0000-4000-8000-000000000001";

  // `extra_rel`: one more photo, at this path under the root (a hostile path, say).
  explicit generation_fixture(const std::string& name, const std::string& spec = "clip-vit-l14/fp16/pre1",
                              const std::string& extra_rel = "", int variant = 0) {
    root = fs::temp_directory_path() / ("mv-mobile-test-" + name + "-" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
    std::vector<char> g(8192), l(8192);
    REQUIRE(mv_mobile_test_make_generation(root.string().c_str(), variant, 1, 3, spec.c_str(), extra_rel.c_str(), g.data(),
                                           static_cast<uint32_t>(g.size()), l.data(), static_cast<uint32_t>(l.size())) == 0);
    gen = g.data();
    nas = fs::path(l.data()).parent_path();
  }
  ~generation_fixture() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  mv_mobile_library* open(mv_mobile_status* status = nullptr) {
    const std::string g = gen.string(), l = (nas / ".mediaviewer").string(), w = (root / "work" / "000003").string();
    const mv_mobile_open_options o{sizeof o, g.c_str(), l.c_str(), w.c_str(), nullptr};
    mv_mobile_library* out = nullptr;
    const mv_mobile_status st = mv_mobile_library_open(&o, &out);
    if (status) *status = st;
    return out;
  }
};

std::string row_name(const mv_mobile_row& r) { return std::string(r.file_name, r.file_name_len); }

struct folder_row {
  std::string key, name;
  uint32_t items;
  uint32_t subs;
  uint32_t files = 0;
};
void add_folder(void* user, const mv_mobile_folder* f) {
  static_cast<std::vector<folder_row>*>(user)->push_back({f->key, f->name, f->item_count, f->has_subfolders, f->file_count});
}

}  // namespace

TEST_CASE("a generation opens as the phone's grid: newest first, folders, tiles", "[mobile]") {
  generation_fixture g("grid");
  mv_mobile_status st = MV_MOBILE_ERR_INTERNAL;
  mv_mobile_library* lib = g.open(&st);
  REQUIRE(st == MV_MOBILE_OK);
  REQUIRE(lib);

  mv_mobile_library_info info{};
  REQUIRE(mv_mobile_library_info_get(lib, &info) == MV_MOBILE_OK);
  CHECK(info.generation == 3);
  CHECK(info.assets == 3);  // the document is not a phone tile
  CHECK(info.has_tiny == 1);
  CHECK(std::string(info.active_spec) == "clip-vit-l14/fp16/pre1");

  mv_mobile_list* list = nullptr;
  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_EVERYTHING, nullptr, &list) == MV_MOBILE_OK);
  REQUIRE(mv_mobile_list_count(list) == 3);
  mv_mobile_row r{};
  REQUIRE(mv_mobile_list_row_at(list, 0, &r) == MV_MOBILE_OK);
  CHECK(row_name(r) == "b.jpg");
  CHECK(r.kind == MV_MOBILE_KIND_PHOTO);
  mv_mobile_list_row_at(list, 1, &r);
  CHECK(row_name(r) == "c.mov");
  CHECK(r.kind == MV_MOBILE_KIND_CLIP);
  CHECK(r.duration_ms == 9000);
  mv_mobile_list_row_at(list, 2, &r);
  CHECK(row_name(r) == "a.jpg");
  CHECK(r.wall_seconds == 1000000);
  CHECK(mv_mobile_list_month_count(list) == 1);
  mv_mobile_list_close(list);

  CHECK(r.tile_width == 0);
  mv_mobile_library_fill_aspects(lib);
  mv_mobile_library_row(lib, 1, &r);
  CHECK(r.tile_width == 48);
  CHECK(r.tile_height == 32);

  const uint8_t* bytes = nullptr;
  uint32_t length = 0;
  REQUIRE(mv_mobile_library_tile(lib, 2, &bytes, &length) == MV_MOBILE_OK);
  REQUIRE(length > 100);
  CHECK(bytes[0] == 0xFF);
  CHECK(bytes[1] == 0xD8);
  CHECK(mv_mobile_library_tile(lib, 99, &bytes, &length) == MV_MOBILE_ERR_NOT_FOUND);

  std::vector<folder_row> top, under;
  REQUIRE(mv_mobile_library_folders(lib, nullptr, &add_folder, &top) == MV_MOBILE_OK);
  REQUIRE(top.size() == 1);
  CHECK(top[0].name == "Photos");
  CHECK(top[0].items == 3);
  CHECK(top[0].subs == 1);
  REQUIRE(mv_mobile_library_folders(lib, top[0].key.c_str(), &add_folder, &under) == MV_MOBILE_OK);
  REQUIRE(under.size() == 1);
  CHECK(under[0].name == "trip");
  CHECK(under[0].items == 2);  // a folder counts what is beneath it
  CHECK(top[0].files == 2);     // the documents and audio, counted, never tiles
  CHECK(under[0].files == 2);
  // A folder holding only a document is still a folder: its files open from the server's folder.
  std::vector<folder_row> in_trip_folders;
  REQUIRE(mv_mobile_library_folders(lib, under[0].key.c_str(), &add_folder, &in_trip_folders) == MV_MOBILE_OK);
  REQUIRE(in_trip_folders.size() == 2);
  CHECK(in_trip_folders[0].name == "day1");
  CHECK(in_trip_folders[0].items == 1);
  CHECK(in_trip_folders[0].files == 1);
  CHECK(in_trip_folders[1].name == "papers");
  CHECK(in_trip_folders[1].items == 0);
  CHECK(in_trip_folders[1].files == 1);

  mv_mobile_list* in_trip = nullptr;
  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_FOLDER, under[0].key.c_str(), &in_trip) == MV_MOBILE_OK);
  CHECK(mv_mobile_list_count(in_trip) == 2);
  mv_mobile_list_close(in_trip);

  mv_mobile_details d{};
  REQUIRE(mv_mobile_library_details(lib, 1, &d) == MV_MOBILE_OK);
  CHECK(std::string(d.place) == "Ortisei, South Tyrol, Italy");
  CHECK(std::string(d.camera) == "Cam A");
  CHECK(std::string(d.folder) == "Photos");
  CHECK(std::string(d.format) == "JPG");
  CHECK(d.file_bytes == 11);

  std::vector<std::string> places, cameras;
  std::vector<int32_t> years;
  REQUIRE(mv_mobile_library_filter_options(
              lib, [](void* u, const char* v) { static_cast<std::vector<std::string>*>(static_cast<void**>(u)[0])->push_back(v); },
              [](void* u, const char* v) { static_cast<std::vector<std::string>*>(static_cast<void**>(u)[1])->push_back(v); },
              [](void* u, int32_t y) { static_cast<std::vector<int32_t>*>(static_cast<void**>(u)[2])->push_back(y); },
              std::array<void*, 3>{&places, &cameras, &years}.data()) == MV_MOBILE_OK);
  CHECK(places == std::vector<std::string>{"Ortisei"});
  CHECK(cameras == std::vector<std::string>{"Cam A", "Cam B"});
  CHECK(years == std::vector<int32_t>{1970});
  mv_mobile_library_close(lib);
}

// #814, #815: the Timeline over the catalogue: by capture day, the item with no capture time
// in No date (not on its file's day), a day range opens as a list, and On this day.
TEST_CASE("the timeline groups by the day taken, with No date last", "[mobile][timeline]") {
  generation_fixture g("timeline", "clip-vit-l14/fp16/pre1", "undated.jpg");
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  mv_mobile_list* list = nullptr;
  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_TIMELINE, nullptr, &list) == MV_MOBILE_OK);
  REQUIRE(mv_mobile_list_count(list) == 4);
  std::vector<std::string> names;
  for (uint32_t i = 0; i < 4; ++i) {
    mv_mobile_row r{};
    REQUIRE(mv_mobile_list_row_at(list, i, &r) == MV_MOBILE_OK);
    names.push_back(row_name(r));
  }
  // The undated photo's file time (500 s) is not a capture day: it is in No date, not 1 January.
  CHECK(names == std::vector<std::string>{"b.jpg", "c.mov", "a.jpg", "undated.jpg"});
  REQUIRE(mv_mobile_list_day_count(list) == 4);
  mv_mobile_day d{};
  REQUIRE(mv_mobile_list_day_at(list, 0, &d) == MV_MOBILE_OK);
  CHECK(d.key == 19700124);  // 2,000,000 s
  CHECK(d.first == 0);
  CHECK(d.count == 1);
  CHECK(d.cover_asset_id == 2);
  REQUIRE(mv_mobile_list_day_at(list, 3, &d) == MV_MOBILE_OK);
  CHECK(d.key == 0);
  CHECK(d.first == 3);
  CHECK(d.cover_asset_id == 5);
  CHECK(mv_mobile_list_day_at(list, 4, &d) == MV_MOBILE_ERR_INVALID_ARG);
  REQUIRE(mv_mobile_list_month_count(list) == 2);
  mv_mobile_month m{};
  REQUIRE(mv_mobile_list_month_at(list, 0, &m) == MV_MOBILE_OK);
  CHECK(m.key == 197001);
  CHECK(m.count == 3);
  REQUIRE(mv_mobile_list_month_at(list, 1, &m) == MV_MOBILE_OK);
  CHECK(m.key == 0);
  CHECK(m.first == 3);
  mv_mobile_list_close(list);

  // The everything list has no days.
  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_EVERYTHING, nullptr, &list) == MV_MOBILE_OK);
  CHECK(mv_mobile_list_day_count(list) == 0);
  mv_mobile_list_close(list);

  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_DAYS, "19700112-19700118,none", &list) == MV_MOBILE_OK);
  REQUIRE(mv_mobile_list_count(list) == 3);
  mv_mobile_row r{};
  mv_mobile_list_row_at(list, 0, &r);
  CHECK(row_name(r) == "c.mov");
  mv_mobile_list_row_at(list, 2, &r);
  CHECK(row_name(r) == "undated.jpg");
  mv_mobile_list_close(list);
  CHECK(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_DAYS, "1970-01-12", &list) == MV_MOBILE_ERR_INVALID_ARG);
  CHECK(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_DAYS, nullptr, &list) == MV_MOBILE_ERR_INVALID_ARG);

  struct seen {
    uint32_t kind;
    int32_t first, last;
    uint32_t count;
    int64_t cover;
    std::string name, id;
  };
  std::vector<seen> got;
  REQUIRE(mv_mobile_library_moments(
              lib, 19900112,
              [](void* u, const mv_mobile_moment* m) {
                static_cast<std::vector<seen>*>(u)->push_back({m->kind, m->first_day, m->last_day, m->count,
                                                               m->cover_asset_id, m->name, m->id});
              },
              &got) == MV_MOBILE_OK);
  REQUIRE(got.size() == 1);  // no positions in this catalogue: no trips
  CHECK(got[0].kind == MV_MOBILE_MOMENT_ON_THIS_DAY);
  CHECK(got[0].first == 19700112);
  CHECK(got[0].cover == 1);
  CHECK(got[0].id == "0204d06bfedab366926928d2f292afcb");  // albums' suggestion_id
  CHECK(mv_mobile_library_moments(lib, 19900230, [](void*, const mv_mobile_moment*) {}, nullptr) ==
        MV_MOBILE_ERR_INVALID_ARG);
  mv_mobile_library_close(lib);
}

TEST_CASE("a phone blurs what the desktop blurred, and only that", "[mobile][sensitive]") {
  generation_fixture f("sensitive");
  mv_mobile_library* lib = f.open();
  REQUIRE(lib);
  CHECK(mv_mobile_library_sensitive(lib, 2) == 1);  // trip/b.jpg
  CHECK(mv_mobile_library_sensitive(lib, 1) == 0);
  CHECK(mv_mobile_library_sensitive(lib, 3) == 0);
  CHECK(mv_mobile_library_sensitive(lib, 999) == 0);
  CHECK(mv_mobile_library_sensitive(nullptr, 2) == 0);
  // S5: its tile in tiny.pack is the blurred one; the others are as they were.
  const uint8_t* bytes = nullptr;
  uint32_t length = 0;
  REQUIRE(mv_mobile_library_tile(lib, 2, &bytes, &length) == MV_MOBILE_OK);
  CHECK(std::string(reinterpret_cast<const char*>(bytes), length).ends_with("#blurred"));
  REQUIRE(mv_mobile_library_tile(lib, 1, &bytes, &length) == MV_MOBILE_OK);
  CHECK_FALSE(std::string(reinterpret_cast<const char*>(bytes), length).ends_with("#blurred"));
  REQUIRE(mv_mobile_library_tile(lib, 3, &bytes, &length) == MV_MOBILE_OK);
  CHECK_FALSE(std::string(reinterpret_cast<const char*>(bytes), length).ends_with("#blurred"));
  // Its JPEG-512 is zeroed in the shared pack the phone reads; the others' stay.
  std::size_t packs = 0, zero_runs = 0;
  for (const auto& e : fs::recursive_directory_iterator(f.nas / ".mediaviewer")) {
    if (!e.is_regular_file() || e.path().extension() != ".pack" || e.path().filename().string() == "tiny.pack") continue;
    if (e.path().parent_path().filename() != "thumbs") continue;
    ++packs;
    std::ifstream in(e.path(), std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (body.find(std::string(64, '\0')) != std::string::npos) ++zero_runs;
  }
  CHECK(packs >= 1);
  CHECK(zero_runs == 1);
  mv_mobile_library_close(lib);
}

TEST_CASE("a generation's text tower is laid out as pack.cpp reads it", "[mobile]") {
  generation_fixture g("layout");
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  auto opened = mv::mobile::catalogue::open(g.gen.string(), (g.nas / ".mediaviewer").string());
  REQUIRE(opened);
  const fs::path work = g.root / "work2";
  REQUIRE(mv::mobile::lay_out_work_dir(**opened, work.string()));
  CHECK(fs::file_size(work / "index.db") == fs::file_size(g.gen / "catalog.db"));
  CHECK(fs::exists(work / "settings.json"));
  CHECK(fs::exists(work / "core" / "models" / "tower" / "text.onnx"));
  CHECK(fs::exists(work / "core" / "models" / "clip-tokenizer" / "merges.txt"));
  const std::string core = (work / "core").string();
  const auto profile = mv::ai::read_tier_profile(core, "default");
  CHECK(profile.picture_high == "models/tower");
  const auto spec = mv::infer::read_clip_spec(core + "/models/tower", core + "/models/tower");
  REQUIRE(spec);
  CHECK(spec->spec_key() == "clip-vit-l14/fp16/pre1");
  CHECK(spec->text_file == core + "/models/tower/text.onnx");
  CHECK(spec->vocab_file == core + "/models/clip-tokenizer/vocab.json");
  mv_mobile_library_close(lib);
}

namespace {
// A folder the size check takes for the pinned sound tower: model.json real (the Mac's values,
// padded to the pinned size), the rest sparse files of the pinned sizes.
void make_sound_folder(const fs::path& dir, bool verified) {
  namespace sound = mv::mobile::sound;
  fs::create_directories(dir);
  for (const auto& f : sound::kFiles) {
    const fs::path p = dir / std::string(f.name);
    if (f.name == "model.json") {
      std::string json =
          R"j({"id":"clap-general","name":"LAION CLAP (general)","precision":"fp16","dim":512,"audio":"audio.onnx",)j"
          R"j("text":"text.onnx","tokenizer":"clap-tokenizer","query_margin":0.04,"generic_prompts":["a sound."]})j";
      REQUIRE(json.size() <= f.size);
      json.resize(f.size, ' ');
      std::ofstream(p, std::ios::binary) << json;
    } else {
      std::ofstream(p, std::ios::binary).close();
      fs::resize_file(p, f.size);
    }
  }
  if (verified) std::ofstream(dir / std::string(sound::kVerified), std::ios::binary) << sound::verified_text();
}
}  // namespace

TEST_CASE("the sound text tower is laid out only once it is verified, and a folder without it is laid out again", "[mobile]") {
  namespace sound = mv::mobile::sound;
  generation_fixture g("sound");
  auto opened = mv::mobile::catalogue::open(g.gen.string(), (g.nas / ".mediaviewer").string());
  REQUIRE(opened);
  CHECK((*opened)->has_vectors(sound::kSpec));  // the fixture's clip was heard by the Mac's CLAP
  CHECK_FALSE((*opened)->has_vectors("clap-other/fp16/pre1"));
  const fs::path dir = g.root / "library" / "sound" / "clap-general";
  make_sound_folder(dir, false);
  const fs::path work = g.root / "work-sound";

  // Not verified: no sound, and the library says so.
  CHECK_FALSE(sound::ready(dir.string()));
  CHECK_FALSE(mv::mobile::sound_wanted(**opened, dir.string()));
  REQUIRE(mv::mobile::lay_out_work_dir(**opened, work.string(), dir.string()));
  CHECK(mv::ai::read_tier_profile((work / "core").string(), "default").sounds.empty());
  CHECK_FALSE(fs::exists(work / "core" / "models" / "sound"));

  // Verified: the same work folder is laid out again, with the sound slot and its files.
  std::ofstream(dir / std::string(sound::kVerified), std::ios::binary) << sound::verified_text();
  CHECK(sound::ready(dir.string()));
  CHECK(mv::mobile::sound_wanted(**opened, dir.string()));
  REQUIRE(mv::mobile::lay_out_work_dir(**opened, work.string(), dir.string()));
  const std::string core = (work / "core").string();
  CHECK(mv::ai::read_tier_profile(core, "default").sounds == "models/sound");
  CHECK(mv::ai::read_tier_profile(core, "default").picture_high == "models/tower");
  const auto spec = mv::infer::read_clap_spec(core + "/models/sound", core + "/models/sound");
  REQUIRE(spec);
  CHECK(spec->spec_key() == std::string(sound::kSpec));  // the index key of the clips' sound vectors
  CHECK(spec->text_file == core + "/models/sound/text.onnx");
  CHECK(spec->vocab_file == core + "/models/clap-tokenizer/vocab.json");
  CHECK(spec->merges_file == core + "/models/clap-tokenizer/merges.txt");
  CHECK(fs::file_size(fs::path(spec->text_file)) == fs::file_size(dir / "text.onnx"));
  CHECK_FALSE(fs::exists(work.string() + ".part"));

  // A second layout with nothing changed keeps the folder as it is.
  const auto stamp = fs::last_write_time(work / "core" / "models" / "tiers.json");
  REQUIRE(mv::mobile::lay_out_work_dir(**opened, work.string(), dir.string()));
  CHECK(bool(fs::last_write_time(work / "core" / "models" / "tiers.json") == stamp));

  // The library tells the app; a pin whose sizes are wrong is not taken.
  {
    const std::string gs = g.gen.string(), ls = (g.nas / ".mediaviewer").string(), ws = (g.root / "w3").string();
    const std::string ds = dir.string();
    const mv_mobile_open_options o{sizeof o, gs.c_str(), ls.c_str(), ws.c_str(), ds.c_str()};
    mv_mobile_library* lib = nullptr;
    REQUIRE(mv_mobile_library_open(&o, &lib) == MV_MOBILE_OK);
    mv_mobile_library_info info{};
    REQUIRE(mv_mobile_library_info_get(lib, &info) == MV_MOBILE_OK);
    CHECK(info.has_sound == 1);
    REQUIRE(mv_mobile_search_start(lib) == MV_MOBILE_OK);  // lays out work_dir + "+sound", not work_dir
    CHECK(fs::exists(g.root / "w3+sound" / "core" / "models" / "sound" / "text.onnx"));
    CHECK_FALSE(fs::exists(g.root / "w3"));
    mv_mobile_library_close(lib);
  }
  fs::resize_file(dir / "text.onnx", fs::file_size(dir / "text.onnx") - 1);
  CHECK_FALSE(sound::ready(dir.string()));
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  mv_mobile_library_info info{};
  REQUIRE(mv_mobile_library_info_get(lib, &info) == MV_MOBILE_OK);
  CHECK(info.has_sound == 0);  // no folder given at all
  mv_mobile_library_close(lib);
}

// Forget can remove the library while an open is still laying out its work folder: a layout that
// fails leaves no half folder behind to outlive the library.
TEST_CASE("a layout whose files have gone leaves no half work folder", "[mobile]") {
  generation_fixture g("layout-gone");
  auto opened = mv::mobile::catalogue::open(g.gen.string(), (g.nas / ".mediaviewer").string());
  REQUIRE(opened);
  for (const auto& m : (*opened)->info().models) fs::remove(m.path);  // the library, removed meanwhile
  const fs::path work = g.root / "engine" / "1-1";
  CHECK_FALSE(mv::mobile::lay_out_work_dir(**opened, work.string()));
  CHECK_FALSE(fs::exists(work.string() + ".part"));
  CHECK_FALSE(fs::exists(work));
}

struct person_row {
  std::string key, name;
  uint32_t items;
  int64_t asset;
  bool has_face;
};
void add_person(void* user, const mv_mobile_person* p) {
  static_cast<std::vector<person_row>*>(user)->push_back(
      {p->key, p->name, p->item_count, p->face_asset_id, p->has_face != 0});
}
void take_bytes(void* user, const uint8_t* bytes, uint32_t length) {
  static_cast<std::string*>(user)->assign(reinterpret_cast<const char*>(bytes), length);
}

// The People page's round icon is the person's own face, as the desktop's is: not a centre crop
// of a photo someone else fills (2026-11-27: "Nigel" showed as the baby in the middle). The
// publisher cuts it from the desktop's cover face; no face box leaves the Mac (call 7).
TEST_CASE("a person's cover is their own face, cut from the desktop's cover, and no box is sent", "[mobile]") {
  generation_fixture g("people-cover");
  {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open_v2((g.gen / "faces.db").string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* s = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "SELECT COUNT(*), COALESCE(SUM(x + y + w + h), 0), COALESCE(SUM(pinned), 0) FROM faces",
                               -1, &s, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(s) == SQLITE_ROW);
    CHECK(sqlite3_column_int(s, 0) == 3);         // Anna's three: the unnamed baby is not published
    CHECK(sqlite3_column_double(s, 1) == 0.0);    // no box
    CHECK(sqlite3_column_int(s, 2) == 0);
    sqlite3_finalize(s);
    sqlite3_close_v2(db);
  }

  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  std::vector<person_row> people;
  REQUIRE(mv_mobile_library_people(lib, &add_person, &people) == MV_MOBILE_OK);
  REQUIRE(people.size() == 1);
  CHECK(people[0].name == "Anna");
  CHECK(people[0].items == 3);
  CHECK(people[0].has_face);
  std::string face;
  REQUIRE(mv_mobile_library_person_face(lib, people[0].key.c_str(), &take_bytes, &face) == MV_MOBILE_OK);
  REQUIRE(face.size() > 2);
  CHECK(static_cast<unsigned char>(face[0]) == 0xFF);
  CHECK(static_cast<unsigned char>(face[1]) == 0xD8);
  // Cut from the face she was named by (pinned), not her highest-scoring one in b.jpg, her
  // clearest in the clip, or the baby's in the middle of a.jpg.
  CHECK(face.substr(face.find("|face")) == "|face a.jpg -1 0.70 0.05 0.20 0.25");

  std::string none;
  CHECK(mv_mobile_library_person_face(lib, "99", &take_bytes, &none) == MV_MOBILE_ERR_NOT_FOUND);
  CHECK(mv_mobile_library_person_face(lib, "1; DROP", &take_bytes, &none) == MV_MOBILE_ERR_INVALID_ARG);
  CHECK(none.empty());
  mv_mobile_library_close(lib);
}

TEST_CASE("a truncated catalogue is refused", "[mobile]") {
  generation_fixture g("truncated");
  fs::resize_file(g.gen / "catalog.db", fs::file_size(g.gen / "catalog.db") - 1);
  mv_mobile_status st = MV_MOBILE_OK;
  CHECK(g.open(&st) == nullptr);
  CHECK(st == MV_MOBILE_ERR_CORRUPT);
}

TEST_CASE("a library indexed with ViT-H/14 is refused with the plan's sentence", "[mobile]") {
  generation_fixture g("h14", "openclip-vit-h14-laion2b/fp16/pre1");
  mv_mobile_status st = MV_MOBILE_ERR_INTERNAL;
  mv_mobile_library* lib = g.open(&st);
  REQUIRE(st == MV_MOBILE_OK);  // browsing the library still works
  CHECK(mv_mobile_search_start(lib) == MV_MOBILE_ERR_UNSUPPORTED_TOWER);
  CHECK(mv_mobile_search_state(lib) == MV_MOBILE_SEARCH_UNSUPPORTED);
  CHECK(std::string(mv_mobile_status_message(MV_MOBILE_ERR_UNSUPPORTED_TOWER)) ==
        "This library uses the largest search model, which this phone can't run yet.");
  mv_mobile_results* r = nullptr;
  CHECK(mv_mobile_search_run(lib, "mountains", 0, 1000, &r) == MV_MOBILE_ERR_UNSUPPORTED_TOWER);
  mv_mobile_library_close(lib);
  CHECK(mv::mobile::tower_supported("clip-vit-b32/fp16/pre1"));
  CHECK_FALSE(mv::mobile::tower_supported("openclip-vit-h14-laion2b/fp16/pre1"));
}

TEST_CASE("a new generation opens beside the old one and the old one's rows outlive it", "[mobile]") {
  generation_fixture a("swap-a"), b("swap-b");
  mv_mobile_library* first = a.open();
  mv_mobile_library* second = b.open();
  REQUIRE(first);
  REQUIRE(second);
  mv_mobile_list* list = nullptr;
  REQUIRE(mv_mobile_list_open(first, MV_MOBILE_SCOPE_EVERYTHING, nullptr, &list) == MV_MOBILE_OK);
  mv_mobile_library_close(first);
  mv_mobile_row r{};
  mv_mobile_list_row_at(list, 0, &r);
  CHECK(row_name(r) == "b.jpg");
  mv_mobile_list_close(list);
  mv_mobile_library_close(second);
}

TEST_CASE("a catalogue path too deep or too long is refused, never walked on the stack", "[mobile]") {
  std::string deep;
  for (int i = 0; i < 3000; ++i) deep += "a/";  // 6 KB, 3000 folders: the review's crash
  generation_fixture g("deep", "clip-vit-l14/fp16/pre1", deep + "x.jpg");
  mv_mobile_status st = MV_MOBILE_OK;
  CHECK(g.open(&st) == nullptr);
  CHECK(st == MV_MOBILE_ERR_CORRUPT);

  // Opened on a thread with a small stack, as the review's was: refused, not crashed.
  std::thread small([&] { CHECK(g.open(&st) == nullptr); });
  small.join();

  std::string fine;
  for (int i = 0; i < 100; ++i) fine += "f" + std::to_string(i) + "/";
  generation_fixture ok("deep-ok", "clip-vit-l14/fp16/pre1", fine + "y.jpg");
  mv_mobile_library* lib = ok.open(&st);
  REQUIRE(st == MV_MOBILE_OK);
  mv_mobile_library_info info{};
  REQUIRE(mv_mobile_library_info_get(lib, &info) == MV_MOBILE_OK);
  CHECK(info.assets == 4);
  mv_mobile_library_close(lib);
}

TEST_CASE("names, dates and files answer without a model; meaning waits for one", "[mobile]") {
  // The fixture's text.onnx is no model, and no runtime is laid out here: the tower never loads.
  generation_fixture g("no-model");
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  REQUIRE(mv_mobile_search_start(lib) == MV_MOBILE_OK);
  for (int i = 0; i < 500 && mv_mobile_search_state(lib) == MV_MOBILE_SEARCH_WARMING; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(mv_mobile_search_state(lib) == MV_MOBILE_SEARCH_FAILED);

  const auto paths = [&](const char* q, mv_mobile_status* st) {
    std::vector<std::string> out;
    mv_mobile_results* r = nullptr;
    *st = mv_mobile_search_run(lib, q, 0, 10000, &r);
    if (*st != MV_MOBILE_OK) return out;
    for (uint32_t i = 0; i < mv_mobile_results_count(r); ++i) out.push_back(mv_mobile_results_path(r, i));
    mv_mobile_results_close(r);
    return out;
  };
  mv_mobile_status st = MV_MOBILE_ERR_INTERNAL;
  CHECK(paths("in:1970", &st).size() == 5);  // the documents too: kinds 0 is every kind
  CHECK(st == MV_MOBILE_OK);
  const auto by_file = paths("file:c", &st);
  CHECK(st == MV_MOBILE_OK);
  REQUIRE(by_file.size() == 1);
  CHECK(by_file[0] == "/" + g.uuid + "/trip/day1/c.mov");
  CHECK(paths("place:Ortisei", &st).size() == 2);
  CHECK(st == MV_MOBILE_OK);
  // A name: faces.db is read before the tower, so people answer without it.
  for (const char* q : {"@Anna", "person:Anna"}) {
    const auto by_name = paths(q, &st);
    CHECK(st == MV_MOBILE_OK);
    CHECK(std::set<std::string>(by_name.begin(), by_name.end()) ==
          std::set<std::string>{"/" + g.uuid + "/a.jpg", "/" + g.uuid + "/trip/b.jpg", "/" + g.uuid + "/trip/day1/c.mov"});
  }
  // A picture's meaning needs the tower: an error, never a silent "nothing found".
  CHECK(paths("mountains", &st).empty());
  CHECK(st == MV_MOBILE_ERR_IO);

  mv_mobile_row row{};
  CHECK(mv_mobile_library_row(lib, 1, &row) == MV_MOBILE_OK);
  mv_mobile_list* list = nullptr;
  REQUIRE(mv_mobile_list_open(lib, MV_MOBILE_SCOPE_EVERYTHING, nullptr, &list) == MV_MOBILE_OK);
  CHECK(mv_mobile_list_row_at(list, 99, &row) == MV_MOBILE_ERR_INVALID_ARG);
  mv_mobile_list_close(list);
  mv_mobile_library_close(lib);
}

TEST_CASE("cancel and state never wait for an engine that is starting", "[mobile]") {
  generation_fixture g("latch");
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  std::promise<void> entered, release;
  auto released = release.get_future().share();
  mv::mobile::testing::set_start_hook([&] {
    entered.set_value();
    released.wait();
  });
  std::thread starter([&] { (void)mv_mobile_search_start(lib); });
  REQUIRE(entered.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);

  // The start is held inside: neither call may wait for it.
  auto quick = std::async(std::launch::async, [&] {
    mv_mobile_search_cancel(lib);
    return mv_mobile_search_state(lib);
  });
  const bool answered = quick.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  release.set_value();
  starter.join();
  mv::mobile::testing::set_start_hook({});
  REQUIRE(answered);
  CHECK(quick.get() == MV_MOBILE_SEARCH_WARMING);
  mv_mobile_library_close(lib);
}

TEST_CASE("Clear-out over the catalogue answers its piles and changes nothing", "[mobile]") {
  // #832 S7: the phone reviews the server's folders with the desktop's rules, read only.
  generation_fixture g("no-model");
  mv_mobile_library* lib = g.open();
  REQUIRE(lib);
  std::string got;
  const auto take = [](void* user, const char* value) { *static_cast<std::string*>(user) = value; };
  CHECK(mv_mobile_clearout(lib, R"({"do":"summary"})", take, &got) == MV_MOBILE_ERR_NOT_FOUND);  // not started
  REQUIRE(mv_mobile_search_start(lib) == MV_MOBILE_OK);
  REQUIRE(mv_mobile_clearout(lib, R"({"do":"summary"})", take, &got) == MV_MOBILE_OK);
  CHECK(got.find("\"piles\"") != std::string::npos);
  CHECK(got.find("\"error\"") == std::string::npos);
  for (const char* write : {R"({"do":"decide","key":"a","decision":"bin"})", R"({"do":"commit"})",
                            R"({"do":"rates_reset"})", "not json"}) {
    REQUIRE(mv_mobile_clearout(lib, write, take, &got) == MV_MOBILE_OK);
    CHECK(got == R"({"error":"read_only"})");
  }
  CHECK(mv_mobile_clearout(lib, nullptr, take, &got) == MV_MOBILE_ERR_INVALID_ARG);
  mv_mobile_library_close(lib);
}
