// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// shell/photos_backup (docs/design/26 "Backup"): the engine over a fake library. The
// real one is PhotoKit (shell/photos_backup_mac.mm) and needs the user's
// permission, so what is proved here is the engine: layout, verified copies,
// the manifest making a second run free, a deleted file held until someone chooses (and Leave deleted by hash), a cloud
// fetch, a name collision, a cancel that leaves nothing behind, and the
// folder layouts (issue #414) with a manifest that finds a file in any of them.
#include "catch_compat.h"

#include <exiv2/exiv2.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "fixtures.h"
#include "import_fixture.h"
#include "io/content_hash.h"
#include "io/file_port.h"
#include "io/verified_copy.h"
#include "meta/meta.h"
#include "shell/photos_backup.h"
#include "shell/photos_backup_complete.h"

using namespace mv::test;
namespace bk = mv::shell::backup;

namespace {

struct fake_file {
  bk::asset_file meta;
  std::vector<std::uint8_t> bytes;
  bool local = true;  // on "this Mac": local_file answers a path; else fetched
  std::string path;   // where the fake library keeps it
};

class fake_library final : public bk::source {
 public:
  std::vector<fake_file> files;
  std::atomic<int> fetches{0};
  std::atomic<int> enumerations{0};
  // A fetch that waits, so a cancel can land mid-run.
  std::atomic<bool> slow_fetch{false};
  // What Photos' history says was deleted, and what the run said it finished with.
  std::vector<std::string> gone;
  // Outlives the library, which the engine owns and frees.
  std::shared_ptr<std::vector<std::string>> handled = std::make_shared<std::vector<std::string>>();

  std::vector<std::string> deleted() override { return gone; }
  std::vector<std::string> journal;  // #832 S4: Clear out's deletions on purpose
  std::vector<std::string> deliberate() override { return journal; }
  void deleted_handled(const std::vector<std::string>& ids) override { *handled = ids; }

  mv::result<std::vector<bk::asset_file>> enumerate(const std::atomic<bool>*) override {
    ++enumerations;
    std::vector<bk::asset_file> out;
    for (const auto& f : files) out.push_back(f.meta);
    return out;
  }
  mv::result<std::string> local_file(const bk::asset_file& file) override {
    for (const auto& f : files) {
      if (f.meta.id == file.id && f.meta.kind == file.kind) return f.local ? f.path : std::string();
    }
    return mv::err(mv::status::not_found);
  }
  mv::expected fetch(const bk::asset_file& file, const std::string& tmp, const std::atomic<bool>* cancel) override {
    ++fetches;
    for (const auto& f : files) {
      if (f.meta.id != file.id || f.meta.kind != file.kind) continue;
      if (slow_fetch) {
        for (int i = 0; i < 200 && !(cancel && cancel->load()); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (cancel && cancel->load()) return mv::err(mv::status::cancelled);
      }
      write_bytes(fs::path(tmp), f.bytes);
      return {};
    }
    return mv::err(mv::status::not_found);
  }
};

std::vector<std::uint8_t> blob(std::size_t n, std::uint8_t seed) {
  std::vector<std::uint8_t> b(n);
  for (std::size_t i = 0; i < n; ++i) b[i] = static_cast<std::uint8_t>(seed + i * 7 + (i >> 8));
  return b;
}

// 2024-05-17 10:00 UTC (the layout folders are local time; the test derives
// the expected folder the same way).
constexpr std::int64_t kDay1 = 1715940000;
constexpr std::int64_t kDay2 = kDay1 + 86400 * 3;

fake_file make(const scratch_dir& lib, const char* id, bk::file_kind kind, const char* name,
               std::int64_t created, std::size_t bytes, std::uint8_t seed, bool local) {
  fake_file f;
  f.meta.id = id;
  f.meta.kind = kind;
  f.meta.filename = name;
  f.meta.created_unix = created;
  f.bytes = blob(bytes, seed);
  f.local = local;
  f.path = utf8(lib / (std::string(id) + "-" + std::to_string(static_cast<int>(kind)) + "-" + name));
  write_bytes(fs::path(f.path), f.bytes);
  return f;
}

bk::progress run_to_end(bk::engine& e) {
  e.join();
  return e.snapshot();
}

// The asset's date as the layout names it, derived here independently.
std::string local(std::int64_t unix, const char* format) {
  const time_t t = static_cast<time_t>(unix);
  struct tm tmv {};
#if defined(_WIN32)
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  char out[32] = {};
  std::strftime(out, sizeof(out), format, &tmv);
  return out;
}

bk::options opts_for(const fs::path& dest, const scratch_dir& scratch, bk::layout folders) {
  bk::options o{utf8(dest), utf8(scratch / "tmp")};
  o.folders = folders;
  return o;
}

// Every file under `root`, the housekeeping folder left out, as '/'-joined
// places relative to it.
std::vector<std::string> files_under(const fs::path& root) {
  std::vector<std::string> out;
  for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
    if (it->is_directory() && it->path().filename() == ".mediaviewer-photos-backup") {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file()) out.push_back(fs::relative(it->path(), root).generic_string());
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::string hex_of(const fs::path& p) {
  auto h = mv::io::hash_file(utf8(p), mv::io::read_mode::sequential);
  REQUIRE(h);
  return h->hex();
}

}  // namespace

TEST_CASE("a first backup copies every original into YYYY/YYYY-MM-DD, verified", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib");
  scratch_dir dest("pb_dest");
  scratch_dir scratch("pb_scratch");
  auto src = std::make_unique<fake_library>();
  src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 300'000, 1, true));
  src->files.push_back(make(lib, "A", bk::file_kind::paired_video, "IMG_0001.MOV", kDay1, 700'000, 2, false));
  src->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay2, 50'000, 3, false));
  src->files.push_back(make(lib, "B", bk::file_kind::alternate, "IMG_0002.DNG", kDay2, 900'000, 4, false));
  fake_library* raw = src.get();

  bk::engine e;
  REQUIRE(e.start(std::move(src), {utf8(dest.root()), utf8(scratch / "tmp")}));
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.total == 4);
  CHECK(p.done == 4);
  CHECK(p.skipped == 0);
  CHECK(p.failed == 0);
  CHECK(p.fetched == 3);
  CHECK(p.bytes == 300'000 + 700'000 + 50'000 + 900'000);
  CHECK(raw->fetches == 3);

  const std::string day1 = bk::layout_dir(utf8(dest.root()), kDay1);
  const std::string day2 = bk::layout_dir(utf8(dest.root()), kDay2);
  CHECK(day1 != day2);
  CHECK(day1.find(utf8(dest.root())) == 0);
  // <dest>/YYYY/YYYY-MM-DD: the day folder sits in its year folder.
  const fs::path d1(day1);
  CHECK(d1.parent_path().filename().string().size() == 4);
  CHECK(d1.filename().string().size() == 10);
  CHECK(d1.filename().string().substr(0, 4) == d1.parent_path().filename().string());

  CHECK(fs::exists(d1 / "IMG_0001.HEIC"));
  CHECK(fs::exists(d1 / "IMG_0001.MOV"));
  CHECK(fs::exists(fs::path(day2) / "IMG_0002.JPG"));
  CHECK(fs::exists(fs::path(day2) / "IMG_0002.DNG"));
  CHECK(hex_of(d1 / "IMG_0001.MOV") == hex_of(fs::path(raw->files[1].path)));
  CHECK(hex_of(fs::path(day2) / "IMG_0002.DNG") == hex_of(fs::path(raw->files[3].path)));
  // The scratch folder is gone; the manifest and the report are in the destination.
  CHECK_FALSE(fs::exists(scratch / "tmp"));
  const fs::path keep(bk::housekeeping_dir(utf8(dest.root())));
  CHECK(fs::exists(keep / "manifest.sqlite"));
  CHECK(fs::exists(keep / "last-run.txt"));
}

TEST_CASE("a copy carries the time its photo was taken; an older copy takes it on the next run",
          "[shell][photos_backup]") {
  // Owner, 2026-12-01: a photo taken days before showed in Finder, search and
  // on the phone as taken the day it was backed up.
  scratch_dir lib("pb_lib_time");
  scratch_dir dest("pb_dest_time");
  scratch_dir scratch("pb_scratch_time");
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 40'000, 9, true));
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.MOV", kDay2, 60'000, 8, false));
    return s;
  };
  const auto run = [&] {
    bk::engine e;
    REQUIRE(e.start(source(), {utf8(dest.root()), utf8(scratch / "tmp")}));
    return run_to_end(e);
  };
  const auto mtime = [](const fs::path& p) {
    const auto st = mv::io::stat_path(utf8(p));
    REQUIRE(st);
    return st->mtime_unix;
  };
  REQUIRE(run().done == 2);
  const fs::path a = fs::path(bk::layout_dir(utf8(dest.root()), kDay1)) / "IMG_0001.JPG";
  const fs::path b = fs::path(bk::layout_dir(utf8(dest.root()), kDay2)) / "IMG_0002.MOV";
  CHECK(mtime(a) == kDay1);
  CHECK(mtime(b) == kDay2);

  // A copy made before this fix: the time it was copied. The next run stamps it.
  const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
  REQUIRE(mv::io::set_file_times(utf8(a), now));
  REQUIRE(mtime(a) == now);
  const bk::progress p = run();
  CHECK(p.done == 0);
  CHECK(p.skipped == 2);
  CHECK(mtime(a) == kDay1);
  CHECK(mtime(b) == kDay2);
}

namespace {

// A plain JPEG; `own_date`: one with its own DateTimeOriginal, as a camera writes.
std::vector<std::uint8_t> plain_jpeg(bool own_date) {
  std::vector<std::uint8_t> rgb(64 * 48 * 3, 128);
  auto base = fixtures::jpeg_rgb(64, 48, rgb.data());
  if (!own_date) return base;
  auto image = Exiv2::ImageFactory::open(base.data(), base.size());
  Exiv2::ExifData exif;
  exif["Exif.Photo.DateTimeOriginal"] = "2022:03:04 05:06:07";
  image->setExifData(exif);
  image->writeMetadata();
  Exiv2::BasicIo& io = image->io();
  io.open();
  Exiv2::DataBuf buf = io.read(io.size());
  return {buf.c_data(), buf.c_data() + buf.size()};
}

fake_file located(const scratch_dir& lib, const char* id, const char* name, std::vector<std::uint8_t> bytes) {
  fake_file f;
  f.meta.id = id;
  f.meta.kind = bk::file_kind::original;
  f.meta.filename = name;
  f.meta.created_unix = kDay1;
  f.meta.has_location = true;
  f.meta.lat = 51.7539;
  f.meta.lon = -1.2595;
  f.bytes = std::move(bytes);
  f.path = utf8(lib / (std::string(id) + "-" + name));
  write_bytes(fs::path(f.path), f.bytes);
  return f;
}

}  // namespace

TEST_CASE("a copy gets the place and date the library knows and it lacks, and is not copied again",
          "[shell][photos_backup]") {
  // Owner, 2026-12-01: "double check location"; "update the file, re upload or whatever".
  scratch_dir lib("pb_lib_tags");
  scratch_dir dest("pb_dest_tags");
  scratch_dir scratch("pb_scratch_tags");
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(located(lib, "A", "shared.jpg", plain_jpeg(false)));
    s->files.push_back(located(lib, "B", "camera.jpg", plain_jpeg(true)));
    return s;
  };
  const auto run = [&](bool complete) {
    bk::engine e;
    bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
    if (complete) o.complete = &bk::complete_from_library;
    REQUIRE(e.start(source(), std::move(o)));
    return run_to_end(e);
  };
  REQUIRE(run(true).done == 2);
  const std::string day = bk::layout_dir(utf8(dest.root()), kDay1);
  const auto shared = mv::meta::read(utf8(fs::path(day) / "shared.jpg"));
  const auto camera = mv::meta::read(utf8(fs::path(day) / "camera.jpg"));
  REQUIRE(shared);
  REQUIRE(camera);
  REQUIRE(shared->s.where);
  CHECK(std::abs(shared->s.where->lat - 51.7539) < 1e-4);
  CHECK(std::abs(shared->s.where->lon - -1.2595) < 1e-4);
  CHECK(shared->s.date_taken == local(kDay1, "%Y-%m-%d %H:%M:%S"));
  // Its own date is never replaced; the place it lacked is added.
  CHECK(camera->s.date_taken == "2022-03-04 05:06:07");
  CHECK(camera->s.where);
  // Written in place, never a sidecar, and the time is still the photo's.
  CHECK_FALSE(fs::exists(fs::path(day) / "shared.xmp"));
  CHECK(mv::io::stat_path(utf8(fs::path(day) / "shared.jpg"))->mtime_unix == kDay1);

  // The manifest has the bytes as they are now: the next run copies nothing.
  const bk::progress again = run(true);
  CHECK(again.done == 0);
  CHECK(again.skipped == 2);
  CHECK(files_under(dest.root()).size() == 2);
}

TEST_CASE("a file the writer may not change in place is left as it came, with no sidecar beside it",
          "[shell][photos_backup]") {
  // Owner, 2026-12-01: "we shouldn't be writing our own .xmp".
  scratch_dir lib("pb_lib_side");
  scratch_dir dest("pb_dest_side");
  scratch_dir scratch("pb_scratch_side");
  std::vector<std::uint8_t> rgba(32 * 24 * 4, 200);
  const auto png = fixtures::png_rgba(32, 24, rgba.data());
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(located(lib, "A", "screenshot.png", png));
    return s;
  };
  const auto run = [&] {
    bk::engine e;
    bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
    o.complete = &bk::complete_from_library;
    REQUIRE(e.start(source(), std::move(o)));
    return run_to_end(e);
  };
  REQUIRE(run().done == 1);
  const fs::path day(bk::layout_dir(utf8(dest.root()), kDay1));
  CHECK(hex_of(day / "screenshot.png") == hex_of(fs::path(source()->files[0].path)));
  CHECK_FALSE(fs::exists(day / "screenshot.xmp"));
  CHECK(files_under(dest.root()).size() == 1);
  // Its time is still the photo's.
  CHECK(mv::io::stat_path(utf8(day / "screenshot.png"))->mtime_unix == kDay1);
  CHECK(run().done == 0);
}

TEST_CASE("a copy made before this gets the library's place on the next run, once", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib_tags2");
  scratch_dir dest("pb_dest_tags2");
  scratch_dir scratch("pb_scratch_tags2");
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(located(lib, "A", "shared.jpg", plain_jpeg(false)));
    return s;
  };
  const auto run = [&](bool complete) {
    bk::engine e;
    bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
    if (complete) o.complete = &bk::complete_from_library;
    REQUIRE(e.start(source(), std::move(o)));
    return run_to_end(e);
  };
  // An older build: copied as it was, with the time it was copied.
  REQUIRE(run(false).done == 1);
  const fs::path copy = fs::path(bk::layout_dir(utf8(dest.root()), kDay1)) / "shared.jpg";
  REQUIRE(mv::io::set_file_times(utf8(copy), static_cast<std::int64_t>(std::time(nullptr))));
  REQUIRE_FALSE(mv::meta::read(utf8(copy))->s.where);

  const bk::progress p = run(true);
  CHECK(p.done == 0);
  CHECK(p.skipped == 1);
  const auto now = mv::meta::read(utf8(copy));
  REQUIRE(now);
  CHECK(now->s.where);
  CHECK(mv::io::stat_path(utf8(copy))->mtime_unix == kDay1);
  // Not copied again, then or after.
  CHECK(run(true).done == 0);
  CHECK(files_under(dest.root()).size() == 1);
}

TEST_CASE("a second run writes nothing; a file deleted from the backup is copied back",
          "[shell][photos_backup]") {
  // Owner, 2026-12-01 (both backups the same; it was held before, 2026-11-14): a photo removed
  // from the folder after it was backed up is copied back, as the phone's backup does.
  scratch_dir lib("pb_lib2");
  scratch_dir dest("pb_dest2");
  scratch_dir scratch("pb_scratch2");
  auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 120'000, 5, true));
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.MOV", kDay1, 400'000, 6, false));
    return s;
  };
  const auto run = [&](std::unique_ptr<fake_library> s, bool check_only = false) {
    bk::engine e;
    bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
    o.check_only = check_only;
    REQUIRE(e.start(std::move(s), std::move(o)));
    const bk::progress p = run_to_end(e);
    return std::make_pair(p, e.last_check());
  };
  CHECK(run(source()).first.done == 2);
  {
    const bk::progress p = run(source()).first;
    CHECK(p.state == bk::run_state::done);
    CHECK(p.done == 0);
    CHECK(p.skipped == 2);
    CHECK(p.bytes == 0);  // nothing was fetched from the "cloud" or written again
  }
  const fs::path gone = fs::path(bk::layout_dir(utf8(dest.root()), kDay1)) / "IMG_0002.MOV";
  REQUIRE(fs::exists(gone));
  fs::remove(gone);
  // Check library lists it as one to copy, not as deleted.
  {
    const auto [p, rep] = run(source(), true);
    CHECK(p.state == bk::run_state::done);
    CHECK(rep.deleted.empty());
    CHECK(rep.to_copy == 1);
  }
  {
    const bk::progress p = run(source()).first;
    CHECK(p.done == 1);
    CHECK(p.held == 0);
    CHECK(p.skipped == 1);
    CHECK(fs::exists(gone));
  }
  // An unknown file is refused and nothing changes.
  CHECK_FALSE(bk::decide_deleted(utf8(dest.root()), {{"Z", bk::file_kind::original, false}}));
}

TEST_CASE("a photo deleted from Photos has its copy moved to the trash, as on the phone", "[shell][photos_backup]") {
  // Owner, 2026-12-01: both backups the same (src/mobile/backup.cpp trash_deleted).
  scratch_dir lib("pb_lib_trash");
  scratch_dir dest("pb_dest_trash");
  scratch_dir scratch("pb_scratch_trash");
  const auto run = [&](std::unique_ptr<fake_library> s) {
    bk::engine e;
    REQUIRE(e.start(std::move(s), {utf8(dest.root()), utf8(scratch / "tmp")}));
    return run_to_end(e);
  };
  const auto all = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 20'000, 1, true));
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.HEIC", kDay1, 21'000, 2, true));
    s->files.push_back(make(lib, "B", bk::file_kind::paired_video, "IMG_0002.MOV", kDay1, 22'000, 3, true));
    s->files.push_back(make(lib, "C", bk::file_kind::original, "IMG_0003.HEIC", kDay1, 23'000, 4, true));
    return s;
  };
  REQUIRE(run(all()).done == 4);
  const fs::path day(bk::layout_dir(utf8(dest.root()), kDay1));

  // B deleted from Photos; C reported deleted but back in Photos (restored): stays.
  auto s = all();
  s->files.erase(std::remove_if(s->files.begin(), s->files.end(), [](const fake_file& f) { return f.meta.id == "B"; }),
                 s->files.end());
  s->gone = {"B", "C", "never-backed-up"};
  const auto handled = s->handled;
  const bk::progress p = run(std::move(s));
  CHECK(p.trashed == 2);
  CHECK(p.done == 0);
  CHECK_FALSE(fs::exists(day / "IMG_0002.HEIC"));
  CHECK_FALSE(fs::exists(day / "IMG_0002.MOV"));
  CHECK(fs::exists(day / "IMG_0003.HEIC"));
  const fs::path trash = dest.root() / ".mediaviewer-trash" / local(std::time(nullptr), "%Y-%m-%d") /
                         fs::relative(day, dest.root());
  CHECK(fs::exists(trash / "IMG_0002.HEIC"));
  CHECK(fs::exists(trash / "IMG_0002.MOV"));
  std::sort(handled->begin(), handled->end());
  CHECK(*handled == std::vector<std::string>{"B", "C", "never-backed-up"});

  // B is not copied again, and nothing else moves.
  auto again = all();
  again->files.erase(std::remove_if(again->files.begin(), again->files.end(),
                                    [](const fake_file& f) { return f.meta.id == "B"; }),
                     again->files.end());
  const bk::progress q = run(std::move(again));
  CHECK(q.done == 0);
  CHECK(q.trashed == 0);
  // #832 S4: recovered from Recently Deleted after a clear-out, B is sent again.
  const bk::progress back = run(all());
  CHECK(back.done == 2);
  CHECK(fs::exists(day / "IMG_0002.HEIC"));
  CHECK(fs::exists(day / "IMG_0002.MOV"));
}

TEST_CASE("more photos deleted at once than a person deletes leaves every copy where it is",
          "[shell][photos_backup]") {
  scratch_dir lib("pb_lib_bulk");
  scratch_dir dest("pb_dest_bulk");
  scratch_dir scratch("pb_scratch_bulk");
  const std::size_t n = bk::kMaxDeletedAtOnce + 1;
  auto s = std::make_unique<fake_library>();
  for (std::size_t i = 0; i < n; ++i) {
    const std::string id = "P" + std::to_string(i);
    const std::string name = "IMG_" + std::to_string(1000 + i) + ".JPG";
    s->files.push_back(make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 1'000, static_cast<std::uint8_t>(i), true));
  }
  {
    bk::engine e;
    REQUIRE(e.start(std::move(s), {utf8(dest.root()), utf8(scratch / "tmp")}));
    REQUIRE(run_to_end(e).done == n);
  }
  // iCloud Photos turned off with "Remove from Mac": every one reads as deleted.
  auto none = std::make_unique<fake_library>();
  for (std::size_t i = 0; i < n; ++i) none->gone.push_back("P" + std::to_string(i));
  const auto handled = none->handled;
  bk::engine e;
  REQUIRE(e.start(std::move(none), {utf8(dest.root()), utf8(scratch / "tmp")}));
  const bk::progress p = run_to_end(e);
  CHECK(p.trashed == 0);
  CHECK_FALSE(fs::exists(dest.root() / ".mediaviewer-trash"));
  CHECK(files_under(dest.root()).size() == n);
  CHECK(handled->size() == n);  // done with, never mirrored later either
}

// #832 S4: 300 screenshots Clear out deleted on purpose (its journal) are moved to the
// trash, past the 100-at-once guard; the guard still holds for the rest.
TEST_CASE("a clear-out's deletions move their copies to the trash however many there are",
          "[shell][photos_backup][backup][clearout]") {
  scratch_dir lib("pb_lib_journal");
  scratch_dir dest("pb_dest_journal");
  scratch_dir scratch("pb_scratch_journal");
  const std::size_t n = 300;
  const auto library = [&] {
    auto s = std::make_unique<fake_library>();
    for (std::size_t i = 0; i < 2 * n; ++i) {
      const std::string id = "S" + std::to_string(i);
      const std::string name = "IMG_" + std::to_string(4000 + i) + ".PNG";
      s->files.push_back(make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 1'000,
                              static_cast<std::uint8_t>(i), true));
    }
    return s;
  };
  {
    bk::engine e;
    REQUIRE(e.start(library(), {utf8(dest.root()), utf8(scratch / "tmp")}));
    REQUIRE(run_to_end(e).done == 2 * n);
  }
  // 300 binned by Clear out, and 300 more gone without a journal entry (a reset, say).
  auto after = std::make_unique<fake_library>();
  for (std::size_t i = 0; i < 2 * n; ++i) after->gone.push_back("S" + std::to_string(i));
  for (std::size_t i = 0; i < n; ++i) after->journal.push_back("S" + std::to_string(i));
  const auto handled = after->handled;
  bk::engine e;
  REQUIRE(e.start(std::move(after), {utf8(dest.root()), utf8(scratch / "tmp")}));
  const bk::progress p = run_to_end(e);
  CHECK(p.trashed == n);  // the journalled ones only
  CHECK(files_under(dest.root() / ".mediaviewer-trash").size() == n);
  CHECK(handled->size() == 2 * n);

  // Unjournalled alone, as many: every copy stays (the guard is unchanged).
  scratch_dir dest2("pb_dest_journal2");
  {
    bk::engine e2;
    REQUIRE(e2.start(library(), {utf8(dest2.root()), utf8(scratch / "tmp2")}));
    REQUIRE(run_to_end(e2).done == 2 * n);
  }
  auto reset = std::make_unique<fake_library>();
  for (std::size_t i = 0; i < n; ++i) reset->gone.push_back("S" + std::to_string(i));
  bk::engine e3;
  REQUIRE(e3.start(std::move(reset), {utf8(dest2.root()), utf8(scratch / "tmp2")}));
  CHECK(run_to_end(e3).trashed == 0);
  CHECK_FALSE(fs::exists(dest2.root() / ".mediaviewer-trash"));
}

TEST_CASE("Leave deleted is remembered by hash, whatever asset the bytes come back as", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib2b");
  scratch_dir dest("pb_dest2b");
  scratch_dir scratch("pb_scratch2b");
  const auto run = [&](std::unique_ptr<fake_library> s, bool check_only = false) {
    bk::engine e;
    bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
    o.check_only = check_only;
    REQUIRE(e.start(std::move(s), std::move(o)));
    const bk::progress p = run_to_end(e);
    return std::make_pair(p, e.last_check());
  };
  auto first = std::make_unique<fake_library>();
  first->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 120'000, 7, true));
  first->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 90'000, 8, true));
  REQUIRE(run(std::move(first)).first.done == 2);
  const fs::path gone = fs::path(bk::layout_dir(utf8(dest.root()), kDay1)) / "IMG_0002.JPG";
  fs::remove(gone);
  REQUIRE(bk::decide_deleted(utf8(dest.root()), {{"B", bk::file_kind::original, false}}));

  // The same asset: left deleted, not held, not copied.
  {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 120'000, 7, true));
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 90'000, 8, true));
    const bk::progress p = run(std::move(s)).first;
    CHECK(p.done == 0);
    CHECK(p.held == 0);
    CHECK(p.left_deleted == 1);
  }
  // The photo comes back into Photos as a new asset (re-downloaded, re-imported):
  // its bytes are still left deleted.
  {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 120'000, 7, true));
    s->files.push_back(make(lib, "B2", bk::file_kind::original, "IMG_0002 copy.JPG", kDay2, 90'000, 8, false));
    const bk::progress p = run(std::move(s)).first;
    CHECK(p.done == 0);
    CHECK(p.left_deleted == 1);  // B2's bytes: fetched to learn them, then not written
    CHECK(p.bytes == 0);
    CHECK(files_under(dest.root()).size() == 1);
  }
  // Recorded for B2 too: the next run does not fetch it again.
  {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "B2", bk::file_kind::original, "IMG_0002 copy.JPG", kDay2, 90'000, 8, false));
    fake_library* raw = s.get();
    bk::engine e;
    REQUIRE(e.start(std::move(s), {utf8(dest.root()), utf8(scratch / "tmp")}));
    const bk::progress p = run_to_end(e);
    CHECK(p.left_deleted == 1);
    CHECK(p.done == 0);
    CHECK(raw->fetches == 0);
  }
  // Check library shows the choice, and Copy again undoes it.
  {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 90'000, 8, true));
    const auto [p, rep] = run(std::move(s), true);
    REQUIRE(rep.deleted.size() == 1);
    CHECK(rep.deleted[0].left);
  }
  REQUIRE(bk::decide_deleted(utf8(dest.root()), {{"B", bk::file_kind::original, true}}));
  {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 90'000, 8, true));
    const bk::progress p = run(std::move(s)).first;
    CHECK(p.done == 1);
    CHECK(fs::exists(gone));
  }
}

TEST_CASE("two assets with one name on one day never overwrite each other", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib3");
  scratch_dir dest("pb_dest3");
  scratch_dir scratch("pb_scratch3");
  auto src = std::make_unique<fake_library>();
  src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 10'000, 7, true));
  src->files.push_back(make(lib, "Z", bk::file_kind::original, "IMG_0001.JPG", kDay1 + 60, 20'000, 8, true));
  bk::engine e;
  REQUIRE(e.start(std::move(src), {utf8(dest.root()), utf8(scratch / "tmp")}));
  const bk::progress p = run_to_end(e);
  CHECK(p.done == 2);
  const fs::path day(bk::layout_dir(utf8(dest.root()), kDay1));
  CHECK(fs::exists(day / "IMG_0001.JPG"));
  CHECK(fs::exists(day / "IMG_0001 (2).JPG"));
  CHECK(fs::file_size(day / "IMG_0001.JPG") == 10'000);
  CHECK(fs::file_size(day / "IMG_0001 (2).JPG") == 20'000);
}

TEST_CASE("cancel stops the run and leaves no part file or scratch behind", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib4");
  scratch_dir dest("pb_dest4");
  scratch_dir scratch("pb_scratch4");
  auto src = std::make_unique<fake_library>();
  src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 10'000, 9, true));
  src->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.MOV", kDay1, 300'000, 10, false));
  src->files.push_back(make(lib, "C", bk::file_kind::original, "IMG_0003.JPG", kDay1, 10'000, 11, true));
  src->slow_fetch = true;
  bk::engine e;
  REQUIRE(e.start(std::move(src), {utf8(dest.root()), utf8(scratch / "tmp")}));
  // Let the first file land and the slow fetch begin, then cancel.
  for (int i = 0; i < 400 && e.snapshot().done < 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  e.cancel();
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::cancelled);
  CHECK(p.done == 1);
  const fs::path day(bk::layout_dir(utf8(dest.root()), kDay1));
  CHECK(fs::exists(day / "IMG_0001.JPG"));
  CHECK_FALSE(fs::exists(day / "IMG_0002.MOV"));
  CHECK_FALSE(fs::exists(day / "IMG_0003.JPG"));
  CHECK_FALSE(fs::exists(scratch / "tmp"));
  for (const auto& entry : fs::recursive_directory_iterator(dest.root())) {
    CHECK(entry.path().extension() != ".mvtmp");
    CHECK(entry.path().extension() != ".part");
  }
}

TEST_CASE("a backup moved to a new mount point is still found; nothing is copied twice", "[shell][photos_backup]") {
  // A NAS share remounts as /Volumes/photos-1 when a stale /Volumes/photos is
  // in the way: the manifest keeps each file's place under the destination,
  // not its absolute path, so the next run sees the same backup.
  scratch_dir lib("pb_lib5");
  scratch_dir dest("pb_dest5");
  scratch_dir scratch("pb_scratch5");
  auto first = std::make_unique<fake_library>();
  first->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 120'000, 12, true));
  first->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.MOV", kDay2, 200'000, 13, false));
  auto second = std::make_unique<fake_library>();
  second->files = first->files;
  fake_library* raw2 = second.get();

  const fs::path old_root = dest / "photos";
  const fs::path new_root = dest / "photos-1";
  {
    bk::engine e;
    REQUIRE(e.start(std::move(first), {utf8(old_root), utf8(scratch / "tmp")}));
    CHECK(run_to_end(e).done == 2);
  }
  fs::rename(old_root, new_root);
  {
    bk::engine e;
    REQUIRE(e.start(std::move(second), {utf8(new_root), utf8(scratch / "tmp")}));
    const bk::progress p = run_to_end(e);
    CHECK(p.state == bk::run_state::done);
    CHECK(p.skipped == 2);
    CHECK(p.done == 0);
    CHECK(raw2->fetches == 0);
  }
  CHECK_FALSE(fs::exists(fs::path(bk::layout_dir(utf8(new_root), kDay1)) / "IMG_0001 (2).HEIC"));
}

namespace {

// A library whose fetch pulls the destination out from under the run, as a
// NAS dropping off the network does.
class vanishing_destination final : public bk::source {
 public:
  fake_library inner;
  fs::path destination;
  std::atomic<int> fetches{0};
  std::atomic<bool> removed{false};

  mv::result<std::vector<bk::asset_file>> enumerate(const std::atomic<bool>* c) override { return inner.enumerate(c); }
  mv::result<std::string> local_file(const bk::asset_file& f) override { return inner.local_file(f); }
  mv::expected fetch(const bk::asset_file& f, const std::string& tmp, const std::atomic<bool>* c) override {
    if (++fetches == 1) {
      std::error_code ec;
      fs::remove_all(destination, ec);
      removed = !fs::exists(destination);
    }
    return inner.fetch(f, tmp, c);
  }
};

}  // namespace

TEST_CASE("a destination that disappears stops the run instead of failing every file", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib6");
  scratch_dir dest("pb_dest6");
  scratch_dir scratch("pb_scratch6");
  auto src = std::make_unique<vanishing_destination>();
  src->destination = dest / "nas";
  src->inner.files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 10'000, 14, false));
  src->inner.files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 10'000, 15, false));
  src->inner.files.push_back(make(lib, "C", bk::file_kind::original, "IMG_0003.JPG", kDay2, 10'000, 16, false));
  vanishing_destination* raw = src.get();
  bk::engine e;
  // One file at a time, so the count below is exact (fetched ahead, the next few would be in
  // flight when the folder goes; the run then stops them and removes what they fetched).
  bk::options o{utf8(dest / "nas"), utf8(scratch / "tmp")};
  o.fetch_ahead = 0;
  REQUIRE(e.start(std::move(src), std::move(o)));
  const bk::progress p = run_to_end(e);
  // Windows will not delete a folder holding an open file, and the run keeps
  // its manifest open in the destination, so the folder cannot be pulled away
  // here; a share that drops off the network is a different event.
  if (!raw->removed) SKIP("the destination could not be removed while the manifest is open (Windows)");
  CHECK(p.state == bk::run_state::failed);
  CHECK(p.failed == 1);
  CHECK(p.done == 0);
  CHECK_FALSE(p.error.empty());
  CHECK(raw->fetches == 1);  // nothing more was downloaded for a folder that is gone
}

namespace {

// A library whose downloads fail a set number of times per asset, as an
// iCloud download that times out does, then work.
class flaky_downloads final : public bk::source {
 public:
  fake_library inner;
  std::map<std::string, int> fail_times;  // asset id -> downloads that fail first
  std::vector<std::string> fetched;       // ids, in the order asked

  mv::result<std::vector<bk::asset_file>> enumerate(const std::atomic<bool>* c) override { return inner.enumerate(c); }
  mv::result<std::string> local_file(const bk::asset_file& f) override { return inner.local_file(f); }
  mv::expected fetch(const bk::asset_file& f, const std::string& tmp, const std::atomic<bool>* c) override {
    fetched.push_back(f.id);
    if (auto it = fail_times.find(f.id); it != fail_times.end() && it->second > 0) {
      --it->second;
      return mv::err(mv::status::io);
    }
    return inner.fetch(f, tmp, c);
  }
};

std::string read_text(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("a file that fails is tried once more after the others; one that fails again is listed",
          "[shell][photos_backup]") {
  scratch_dir lib("pb_lib_retry");
  scratch_dir dest("pb_dest_retry");
  scratch_dir scratch("pb_scratch_retry");
  auto src = std::make_unique<flaky_downloads>();
  src->inner.files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 10'000, 21, false));
  src->inner.files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.JPG", kDay1, 10'000, 22, false));
  src->inner.files.push_back(make(lib, "C", bk::file_kind::original, "IMG_0003.JPG", kDay2, 10'000, 23, false));
  src->fail_times["A"] = 1;  // a passing fault: the retry gets it
  src->fail_times["C"] = 5;  // fails both times
  flaky_downloads* raw = src.get();
  // One file at a time: the order of the downloads is what is checked.
  bk::options one_at_a_time{utf8(dest.root()), utf8(scratch / "tmp")};
  one_at_a_time.fetch_ahead = 0;

  bk::engine e;
  REQUIRE(e.start(std::move(src), one_at_a_time));
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.total == 3);
  CHECK(p.done == 2);
  CHECK(p.failed == 1);
  CHECK(p.retrying == 2);
  CHECK(p.retried == 2);
  // Each failed file once more, after every other file, never a third time.
  CHECK(raw->fetched == std::vector<std::string>{"A", "B", "C", "A", "C"});
  CHECK(fs::exists(fs::path(bk::layout_dir(utf8(dest.root()), kDay1)) / "IMG_0001.JPG"));
  CHECK_FALSE(fs::exists(fs::path(bk::layout_dir(utf8(dest.root()), kDay2)) / "IMG_0003.JPG"));

  // Only the one still missing is in the report.
  const std::string report = read_text(fs::path(bk::housekeeping_dir(utf8(dest.root()))) / "last-run.txt");
  CHECK(report.find("failed: 1\n") != std::string::npos);
  CHECK(report.find("IMG_0003.JPG") != std::string::npos);
  CHECK(report.find("IMG_0001.JPG") == std::string::npos);

  // The next run tries it again (it never reached the manifest).
  {
    auto again = std::make_unique<flaky_downloads>();
    again->inner.files = raw->inner.files;
    flaky_downloads* raw2 = again.get();
    bk::engine e2;
    REQUIRE(e2.start(std::move(again), one_at_a_time));
    const bk::progress p2 = run_to_end(e2);
    CHECK(p2.done == 1);
    CHECK(p2.skipped == 2);
    CHECK(p2.failed == 0);
    CHECK(p2.retrying == 0);
    CHECK(raw2->fetched == std::vector<std::string>{"C"});
  }
}

TEST_CASE("each layout writes its own folders", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib7");
  scratch_dir dest("pb_dest7");
  scratch_dir scratch("pb_scratch7");
  const std::string y = local(kDay1, "%Y");
  const std::string ymd = local(kDay1, "%Y-%m-%d");
  struct expectation {
    bk::layout folders;
    std::string place;
  };
  const expectation cases[] = {
      {bk::layout::year, y + "/IMG_0001.HEIC"},
      {bk::layout::year_day, y + "/" + ymd + "/IMG_0001.HEIC"},
      {bk::layout::year_month, y + "/" + local(kDay1, "%m") + "/IMG_0001.HEIC"},
      {bk::layout::year_month_day, y + "/" + local(kDay1, "%m") + "/" + local(kDay1, "%d") + "/IMG_0001.HEIC"},
      {bk::layout::day, ymd + "/IMG_0001.HEIC"},
      {bk::layout::flat, "IMG_0001.HEIC"},
  };
  int n = 0;
  for (const expectation& c : cases) {
    const fs::path root = dest / ("d" + std::to_string(n++));
    auto src = std::make_unique<fake_library>();
    src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 20'000, 17, true));
    bk::engine e;
    REQUIRE(e.start(std::move(src), opts_for(root, scratch, c.folders)));
    CHECK(run_to_end(e).done == 1);
    // Only that file, in only that folder: no day folder under a year-only
    // backup, nothing but the file in a flat one.
    CHECK(files_under(root) == std::vector<std::string>{c.place});
    CHECK(fs::path(bk::layout_dir(utf8(root), kDay1, c.folders)) / "IMG_0001.HEIC" == root / fs::path(c.place));
  }
  CHECK(bk::layout_subdir(kDay1, bk::layout::flat).empty());
  CHECK(bk::layout_dir(utf8(dest.root()), kDay1, bk::layout::flat) == utf8(dest.root()));
}

TEST_CASE("two originals with one name in one year are name and name (2) under that year",
          "[shell][photos_backup]") {
  scratch_dir lib("pb_lib8");
  scratch_dir dest("pb_dest8");
  scratch_dir scratch("pb_scratch8");
  REQUIRE(local(kDay1, "%Y") == local(kDay2, "%Y"));
  auto src = std::make_unique<fake_library>();
  src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.JPG", kDay1, 10'000, 18, true));
  src->files.push_back(make(lib, "Z", bk::file_kind::original, "IMG_0001.JPG", kDay2, 20'000, 19, false));
  bk::engine e;
  REQUIRE(e.start(std::move(src), opts_for(dest.root(), scratch, bk::layout::year)));
  CHECK(run_to_end(e).done == 2);
  const fs::path year = dest / local(kDay1, "%Y");
  CHECK(fs::file_size(year / "IMG_0001.JPG") == 10'000);
  CHECK(fs::file_size(year / "IMG_0001 (2).JPG") == 20'000);
  CHECK(files_under(dest.root()).size() == 2);
}

TEST_CASE("a layout change moves nothing; only a new file is written in the new layout",
          "[shell][photos_backup]") {
  scratch_dir lib("pb_lib9");
  scratch_dir dest("pb_dest9");
  scratch_dir scratch("pb_scratch9");
  const fake_file a = make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 30'000, 20, false);
  const fake_file b = make(lib, "B", bk::file_kind::original, "IMG_0002.HEIC", kDay2, 40'000, 21, false);
  const fs::path old_root = dest / "photos";
  const fs::path new_root = dest / "photos-1";
  {
    auto src = std::make_unique<fake_library>();
    src->files.push_back(a);
    bk::engine e;
    REQUIRE(e.start(std::move(src), opts_for(old_root, scratch, bk::layout::year_day)));
    CHECK(run_to_end(e).done == 1);
  }
  const std::string kept = local(kDay1, "%Y") + "/" + local(kDay1, "%Y-%m-%d") + "/IMG_0001.HEIC";
  // The share remounts elsewhere too: only the place under the destination matches.
  fs::rename(old_root, new_root);
  auto src = std::make_unique<fake_library>();
  src->files = {a, b};
  fake_library* raw = src.get();
  bk::engine e;
  REQUIRE(e.start(std::move(src), opts_for(new_root, scratch, bk::layout::year)));
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.skipped == 1);
  CHECK(p.done == 1);
  CHECK(raw->fetches == 1);  // only the new one
  CHECK(files_under(new_root) == std::vector<std::string>{kept, local(kDay2, "%Y") + "/IMG_0002.HEIC"});

  // And a third run in the year layout finds both where they are.
  auto again = std::make_unique<fake_library>();
  again->files = {a, b};
  bk::engine e2;
  REQUIRE(e2.start(std::move(again), opts_for(new_root, scratch, bk::layout::year)));
  const bk::progress p2 = run_to_end(e2);
  CHECK(p2.skipped == 2);
  CHECK(p2.done == 0);
}

TEST_CASE("manifest rows from before 2026-10-05 (absolute paths) still match after a remount",
          "[shell][photos_backup]") {
  scratch_dir lib("pb_lib10");
  scratch_dir dest("pb_dest10");
  scratch_dir scratch("pb_scratch10");
  const fake_file a = make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 30'000, 22, false);
  const fs::path old_root = dest / "photos";
  const fs::path new_root = dest / "photos-1";
  {
    auto src = std::make_unique<fake_library>();
    src->files.push_back(a);
    bk::engine e;
    REQUIRE(e.start(std::move(src), opts_for(old_root, scratch, bk::layout::year_day)));
    CHECK(run_to_end(e).done == 1);
  }
  // Rewrite the row as the old engine stored it: the absolute path.
  const std::string absolute = bk::layout_dir(utf8(old_root), kDay1) + "/IMG_0001.HEIC";
  {
    sqlite3* db = nullptr;
    const std::string manifest = utf8(fs::path(bk::housekeeping_dir(utf8(old_root))) / "manifest.sqlite");
    REQUIRE(sqlite3_open(manifest.c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "UPDATE files SET path=?", -1, &st, nullptr) == SQLITE_OK);
    sqlite3_bind_text(st, 1, absolute.c_str(), -1, SQLITE_TRANSIENT);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    sqlite3_close(db);
  }
  fs::rename(old_root, new_root);
  REQUIRE_FALSE(fs::exists(absolute));
  auto src = std::make_unique<fake_library>();
  src->files.push_back(a);
  fake_library* raw = src.get();
  bk::engine e;
  REQUIRE(e.start(std::move(src), opts_for(new_root, scratch, bk::layout::flat)));
  const bk::progress p = run_to_end(e);
  CHECK(p.skipped == 1);
  CHECK(p.done == 0);
  CHECK(raw->fetches == 0);
  CHECK(files_under(new_root).size() == 1);
}

#if !defined(_WIN32)
TEST_CASE("a file whose stat is refused is never held as deleted", "[shell][photos_backup]") {
  scratch_dir lib("pb_lib_perm");
  scratch_dir dest("pb_dest_perm");
  scratch_dir scratch("pb_scratch_perm");
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 50'000, 3, true));
    return s;
  };
  {
    bk::engine e;
    REQUIRE(e.start(source(), {utf8(dest.root()), utf8(scratch / "tmp")}));
    REQUIRE(run_to_end(e).done == 1);
  }
  const fs::path day(bk::layout_dir(utf8(dest.root()), kDay1));
  fs::permissions(day, fs::perms::none);  // the folder answers nothing about its files
  bk::progress p;
  {
    bk::engine e;
    REQUIRE(e.start(source(), {utf8(dest.root()), utf8(scratch / "tmp")}));
    p = run_to_end(e);
  }
  fs::permissions(day, fs::perms::owner_all);
  CHECK(p.held == 0);
  CHECK(p.skipped == 1);
  CHECK(p.done == 0);
}
#endif

// ---- a server's folder as the destination (docs/design/26 "Backup to a server") ----------

namespace {

// A server's shared folder, as a folder here: what was sent, and what it answers.
class fake_server final : public bk::server_folder {
 public:
  fs::path root;
  bool up = true;
  int puts = 0;
  int stats = 0;
  int fail_from = -1;  // the put (0-based) at which the server drops away
  bool mute = false;       // answers that it is there, but not what it holds (a refused stat)
  int unplug_after = -1;   // stats after which its drive is gone: everything reads "not there"
  std::atomic<int> stops{0};

  bool reachable() override { return up; }
  void stop() noexcept override { ++stops; }
  mv::result<bool> has(const std::string& place) override {
    if (unplug_after >= 0 && stats >= unplug_after) {
      up = false;
      return false;
    }
    ++stats;
    if (!up || mute) return mv::err(mv::status::io);
    return fs::is_regular_file(root / fs::path(place));
  }
  mv::result<bk::put_done> put(const std::string& local, const std::string& sub, const std::string& name,
                               const bk::put_about&, const std::atomic<bool>*,
                               const std::function<void(std::uint64_t)>& on_bytes) override {
    if (fail_from >= 0 && puts >= fail_from) up = false;
    if (!up) return mv::err(mv::status::io);
    ++puts;
    const fs::path dir = sub.empty() ? root : root / fs::path(sub);
    fs::create_directories(dir);
    std::string got = name;
    for (int n = 2; fs::exists(dir / got); ++n) {
      const fs::path as(name);
      got = as.stem().string() + " (" + std::to_string(n) + ")" + as.extension().string();
    }
    fs::copy_file(fs::path(local), dir / got);
    if (on_bytes) on_bytes(fs::file_size(dir / got));
    return bk::put_done{got, true};
  }
};

}  // namespace

TEST_CASE("a backup to a server sends every original there and keeps its manifest here", "[shell][photos_backup]") {
  scratch_dir lib{"photos_backup_server_lib"}, far{"photos_backup_server_far"}, here{"photos_backup_server_here"};
  auto server = std::make_shared<fake_server>();
  server->root = far.root();
  const auto run = [&](bool check_only = false) {
    auto src = std::make_unique<fake_library>();
    src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 30'000, 1, true));
    src->files.push_back(make(lib, "B", bk::file_kind::original, "IMG_0002.MOV", kDay2, 70'000, 2, false));
    // Another asset's file of the same name on the same day: both kept.
    src->files.push_back(make(lib, "C", bk::file_kind::original, "IMG_0001.HEIC", kDay1, 31'000, 3, true));
    bk::options o = opts_for(here.root(), here, bk::layout::year_day);
    o.server = server;
    o.check_only = check_only;
    bk::engine e;
    REQUIRE(e.start(std::move(src), std::move(o)));
    return run_to_end(e);
  };
  const std::string day1 = local(kDay1, "%Y") + "/" + local(kDay1, "%Y-%m-%d");
  const std::string day2 = local(kDay2, "%Y") + "/" + local(kDay2, "%Y-%m-%d");

  bk::progress p = run();
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 3);
  CHECK(p.fetched == 1);
  CHECK(p.bytes == 131'000);
  CHECK(files_under(far.root()) ==
        std::vector<std::string>{day1 + "/IMG_0001 (2).HEIC", day1 + "/IMG_0001.HEIC", day2 + "/IMG_0002.MOV"});
  CHECK(fs::file_size(far.root() / fs::path(day2) / "IMG_0002.MOV") == 70'000);
  // Nothing of the photos on this machine: the manifest and the report only.
  CHECK(files_under(here.root()).empty());
  CHECK(fs::exists(here.root() / ".mediaviewer-photos-backup" / "manifest.sqlite"));

  // Again: nothing is sent, each file is asked for once.
  server->puts = 0;
  server->stats = 0;
  p = run();
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 0);
  CHECK(p.skipped == 3);
  CHECK(server->puts == 0);
  CHECK(server->stats == 3);

  // Deleted on the server: sent again, as the phone's backup does (owner, 2026-12-01).
  fs::remove(far.root() / fs::path(day2) / "IMG_0002.MOV");
  p = run();
  CHECK(p.held == 0);
  CHECK(p.done == 1);
  CHECK(p.skipped == 2);
  CHECK(server->puts == 1);
  CHECK(fs::exists(far.root() / fs::path(day2) / "IMG_0002.MOV"));
}

// Issue #817 (owner, 2026-12-14): a JPEG sent to a server gets the date Photos shows and the place
// it knows, in its own tags, as a copy into a folder does; the library's own file is never written.
TEST_CASE("a JPEG sent to a server carries Photos' date and place; the library's file is untouched",
          "[shell][photos_backup]") {
  scratch_dir lib{"pb_server_tags_lib"}, far{"pb_server_tags_far"}, here{"pb_server_tags_here"};
  auto server = std::make_shared<fake_server>();
  server->root = far.root();
  const auto source = [&] {
    auto s = std::make_unique<fake_library>();
    s->files.push_back(located(lib, "A", "shared.jpg", plain_jpeg(false)));
    s->files.push_back(located(lib, "B", "camera.jpg", plain_jpeg(true)));
    return s;
  };
  const auto read_all = [](const fs::path& f) {
    std::ifstream in(f, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  (void)source();  // writes the library's files
  const std::string shared_before = read_all(lib.root() / "A-shared.jpg");
  const std::string camera_before = read_all(lib.root() / "B-camera.jpg");
  const auto run = [&] {
    bk::options o = opts_for(here.root(), here, bk::layout::year_day);
    o.server = server;
    o.complete = &bk::complete_from_library;
    bk::engine e;
    REQUIRE(e.start(source(), std::move(o)));
    return run_to_end(e);
  };
  bk::progress p = run();
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 2);
  const fs::path day = far.root() / fs::path(local(kDay1, "%Y") + "/" + local(kDay1, "%Y-%m-%d"));
  const auto shared = mv::meta::read(utf8(day / "shared.jpg"));
  const auto camera = mv::meta::read(utf8(day / "camera.jpg"));
  REQUIRE(shared);
  REQUIRE(camera);
  CHECK(shared->s.date_taken == local(kDay1, "%Y-%m-%d %H:%M:%S"));
  REQUIRE(shared->s.where);
  CHECK(std::abs(shared->s.where->lat - 51.7539) < 1e-4);
  CHECK(camera->s.date_taken == "2022-03-04 05:06:07");  // its own date is never replaced
  // Photos' files are as they were, and nothing is left in the scratch folder.
  CHECK(read_all(lib.root() / "A-shared.jpg") == shared_before);
  CHECK(read_all(lib.root() / "B-camera.jpg") == camera_before);
  CHECK((!fs::exists(here.root() / "tmp") || files_under(here.root() / "tmp").empty()));
  CHECK_FALSE(fs::exists(day / "shared.xmp"));

  // The next run sends nothing.
  server->puts = 0;
  p = run();
  CHECK(p.done == 0);
  CHECK(p.skipped == 2);
  CHECK(server->puts == 0);
}

TEST_CASE("a server that cannot say is never taken for a deletion, and one that drops away stops the run",
          "[shell][photos_backup]") {
  scratch_dir lib{"photos_backup_server_drop_lib"}, far{"photos_backup_server_drop_far"},
      here{"photos_backup_server_drop_here"};
  auto server = std::make_shared<fake_server>();
  server->root = far.root();
  const auto run = [&] {
    auto src = std::make_unique<fake_library>();
    for (int i = 0; i < 4; ++i) {
      const std::string id = "A" + std::to_string(i);
      const std::string name = "IMG_000" + std::to_string(i) + ".HEIC";
      src->files.push_back(make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 10'000,
                                static_cast<std::uint8_t>(i), true));
    }
    bk::options o = opts_for(here.root(), here, bk::layout::flat);
    o.server = server;
    bk::engine e;
    REQUIRE(e.start(std::move(src), std::move(o)));
    return run_to_end(e);
  };
  // Not reachable at the start: nothing begins.
  server->up = false;
  bk::progress p = run();
  CHECK(p.state == bk::run_state::failed);
  CHECK(p.done == 0);

  // It drops away after one file: the run stops there, with one failure, not three.
  server->up = true;
  server->fail_from = 1;
  p = run();
  CHECK(p.state == bk::run_state::failed);
  CHECK(p.done == 1);
  CHECK(p.failed == 1);
  CHECK(p.error.find("server") != std::string::npos);

  // Back, but answering nothing about what it holds: the one file sent is skipped, never
  // held as deleted; the rest go.
  server->up = true;
  server->fail_from = -1;
  server->mute = true;
  p = run();
  CHECK(p.state == bk::run_state::done);
  CHECK(p.held == 0);
  CHECK(p.skipped == 1);
  CHECK(p.done == 3);
  CHECK(files_under(far.root()).size() == 4);

  // Its drive unplugged while the files are asked for (each then reads "not there"): the
  // run stops at the first such answer; nothing is held, and nothing is sent again.
  server->mute = false;
  server->stats = 0;
  server->puts = 0;
  server->unplug_after = 2;
  p = run();
  CHECK(p.state == bk::run_state::failed);
  CHECK(p.held == 0);
  CHECK(p.skipped == 2);
  CHECK(server->puts == 0);
  CHECK(server->stats == 2);  // not one wait per remaining file
}

TEST_CASE("cancelling a backup to a server tells the send in flight to stop", "[shell][photos_backup]") {
  scratch_dir lib{"photos_backup_server_stop_lib"}, far{"photos_backup_server_stop_far"},
      here{"photos_backup_server_stop_here"};
  auto server = std::make_shared<fake_server>();
  server->root = far.root();
  auto src = std::make_unique<fake_library>();
  src->files.push_back(make(lib, "A", bk::file_kind::original, "IMG_0001.MOV", kDay1, 10'000, 1, false));
  src->slow_fetch = true;  // the run is mid-file when the cancel lands
  fake_library* raw = src.get();
  bk::options o = opts_for(here.root(), here, bk::layout::flat);
  o.server = server;
  bk::engine e;
  REQUIRE(e.start(std::move(src), std::move(o)));
  while (raw->fetches.load() == 0) std::this_thread::yield();
  e.cancel();
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::cancelled);
  CHECK(server->stops.load() >= 1);
  CHECK(server->puts == 0);
}

// ---- fetched ahead (options::fetch_ahead; owner, 2026-12-07: "anyway to speed this up") ----

namespace {

// A library whose downloads take a while and count how many run at once.
class timed_downloads final : public bk::source {
 public:
  fake_library inner;
  std::atomic<int> active{0};
  std::atomic<int> most{0};
  std::atomic<int> fetches{0};
  std::chrono::milliseconds each{40};

  mv::result<std::vector<bk::asset_file>> enumerate(const std::atomic<bool>* c) override { return inner.enumerate(c); }
  mv::result<std::string> local_file(const bk::asset_file& f) override { return inner.local_file(f); }
  mv::expected fetch(const bk::asset_file& f, const std::string& tmp, const std::atomic<bool>* c) override {
    ++fetches;
    const int now = ++active;
    for (int seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);) {
    }
    for (auto waited = std::chrono::milliseconds(0); waited < each && !(c && c->load());
         waited += std::chrono::milliseconds(5)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    --active;
    if (c && c->load()) return mv::err(mv::status::cancelled);
    return inner.fetch(f, tmp, c);
  }
};

}  // namespace

TEST_CASE("the next iCloud originals are fetched while one is sent, a few at once", "[shell][photos_backup]") {
  scratch_dir lib{"pb_ahead_lib"}, far{"pb_ahead_far"}, here{"pb_ahead_here"};
  auto server = std::make_shared<fake_server>();
  server->root = far.root();
  auto src = std::make_unique<timed_downloads>();
  for (int i = 0; i < 8; ++i) {
    const std::string id = "A" + std::to_string(i);
    const std::string name = "IMG_000" + std::to_string(i) + ".HEIC";
    src->inner.files.push_back(make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 20'000,
                                    static_cast<std::uint8_t>(40 + i), false));
  }
  // One on this Mac among them: read in place, never fetched.
  src->inner.files.push_back(make(lib, "L", bk::file_kind::original, "IMG_0100.HEIC", kDay2, 20'000, 60, true));
  timed_downloads* raw = src.get();
  bk::options o = opts_for(here.root(), here, bk::layout::flat);
  o.server = server;
  o.fetch_ahead = 3;
  bk::engine e;
  REQUIRE(e.start(std::move(src), std::move(o)));
  const bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 9);
  CHECK(p.fetched == 8);
  CHECK(p.failed == 0);
  CHECK(raw->fetches == 8);
  CHECK(raw->most >= 2);  // overlapped
  CHECK(raw->most <= 3);  // never more than asked for
  CHECK(files_under(far.root()).size() == 9);
  for (int i = 0; i < 8; ++i) {
    CHECK(fs::file_size(far.root() / ("IMG_000" + std::to_string(i) + ".HEIC")) == 20'000);
  }
  CHECK_FALSE(fs::exists(here / "tmp"));

  // Again: every file has its row, so nothing is fetched ahead or at all.
  auto again = std::make_unique<timed_downloads>();
  again->inner.files = raw->inner.files;
  timed_downloads* raw2 = again.get();
  bk::options o2 = opts_for(here.root(), here, bk::layout::flat);
  o2.server = server;
  bk::engine e2;
  REQUIRE(e2.start(std::move(again), std::move(o2)));
  const bk::progress p2 = run_to_end(e2);
  CHECK(p2.skipped == 9);
  CHECK(raw2->fetches == 0);
}

TEST_CASE("files fetched ahead stay within the byte budget, and a larger one still goes", "[shell][photos_backup]") {
  scratch_dir lib{"pb_budget_lib"}, dest{"pb_budget_dest"}, scratch{"pb_budget_scratch"};
  auto src = std::make_unique<timed_downloads>();
  for (int i = 0; i < 4; ++i) {
    const std::string id = "B" + std::to_string(i);
    const std::string name = "CLIP_" + std::to_string(i) + ".MOV";
    fake_file f = make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 10'000,
                       static_cast<std::uint8_t>(70 + i), false);
    f.meta.size = 10'000;
    src->inner.files.push_back(std::move(f));
  }
  timed_downloads* raw = src.get();
  bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
  o.fetch_ahead = 3;
  o.fetch_ahead_bytes = 15'000;  // room for one of them, not three
  bk::engine e;
  REQUIRE(e.start(std::move(src), std::move(o)));
  bk::progress p = run_to_end(e);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 4);
  // Room for one ahead, plus the next file the run needs, which never waits on the budget.
  CHECK(raw->most <= 2);

  // Larger than the whole budget: fetched anyway, the next one the run waits for first.
  scratch_dir dest2{"pb_budget_dest2"};
  auto big = std::make_unique<timed_downloads>();
  big->inner.files = raw->inner.files;
  timed_downloads* raw2 = big.get();
  bk::options o2{utf8(dest2.root()), utf8(scratch / "tmp")};
  o2.fetch_ahead = 3;
  o2.fetch_ahead_bytes = 5'000;
  bk::engine e2;
  REQUIRE(e2.start(std::move(big), std::move(o2)));
  p = run_to_end(e2);
  CHECK(p.state == bk::run_state::done);
  CHECK(p.done == 4);
  CHECK(raw2->most == 1);
}

TEST_CASE("a cancel stops every fetch ahead and leaves nothing in the scratch folder", "[shell][photos_backup]") {
  scratch_dir lib{"pb_ahead_cancel_lib"}, dest{"pb_ahead_cancel_dest"}, scratch{"pb_ahead_cancel_scratch"};
  auto src = std::make_unique<timed_downloads>();
  src->each = std::chrono::milliseconds(5'000);
  for (int i = 0; i < 6; ++i) {
    const std::string id = "C" + std::to_string(i);
    const std::string name = "IMG_10" + std::to_string(i) + ".JPG";
    src->inner.files.push_back(make(lib, id.c_str(), bk::file_kind::original, name.c_str(), kDay1, 10'000,
                                    static_cast<std::uint8_t>(90 + i), false));
  }
  timed_downloads* raw = src.get();
  bk::options o{utf8(dest.root()), utf8(scratch / "tmp")};
  o.fetch_ahead = 3;
  bk::engine e;
  REQUIRE(e.start(std::move(src), std::move(o)));
  for (int i = 0; i < 400 && raw->active.load() < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(raw->active.load() == 3);
  const auto asked = std::chrono::steady_clock::now();
  e.cancel();
  const bk::progress p = run_to_end(e);
  CHECK(std::chrono::steady_clock::now() - asked < std::chrono::seconds(2));  // not the 5 s downloads
  CHECK(p.state == bk::run_state::cancelled);
  CHECK(p.done == 0);
  CHECK(raw->active.load() == 0);
  CHECK_FALSE(fs::exists(scratch / "tmp"));
  CHECK(files_under(dest.root()).empty());  // no photo, no part file
}
