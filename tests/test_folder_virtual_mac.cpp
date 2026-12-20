// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// shell/folder_model_mac (docs/design/26): a result list may hold VIRTUAL items (a
// Photos library asset, "photos:<id>") with no file: listed as given, their
// tiles from the virtual thumb provider under the same cache key as a file's.
// The real provider is PhotoKit (shell/photos_items_mac.mm); here it is a
// counter that hands back a JPEG.
#include "catch_compat.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "core/job_system.h"
#include "image/thumb.h"
#include "import_fixture.h"
#include "io/paths.h"
#include "shell/folder_model_mac.h"

using namespace mv::test;

namespace {

std::vector<std::uint8_t> red_jpeg() {
  std::vector<std::uint8_t> rgba(16 * 16 * 4, 0);
  for (std::size_t i = 0; i < rgba.size(); i += 4) {
    rgba[i] = 220;
    rgba[i + 3] = 255;
  }
  auto jpeg = mv::image::encode_thumb_rgba(rgba, 16, 16);
  REQUIRE(jpeg);
  return std::move(jpeg).value();
}

std::string wait_thumb(mv::shell::folder_model& folder, const std::string& key, std::int64_t mtime, std::uint64_t size) {
  std::atomic<bool> done{false};
  std::string got;
  std::mutex m;
  folder.request_thumb(key, mtime, size, [&](std::string, std::string thumb) {
    std::lock_guard lock(m);
    got = std::move(thumb);
    done.store(true);
  });
  for (int i = 0; i < 1000 && !done.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::lock_guard lock(m);
  return got;
}

}  // namespace

TEST_CASE("a list of virtual items lists as given and tiles through the provider", "[shell][folder][photos]") {
  scratch_dir d("folder_virtual");
  fs::create_directories(d / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(d / "thumbs"));
  mv::job_system jobs;
  REQUIRE(jobs.start(2) == mv::status::ok);
  std::atomic<int> asked{0};
  const std::vector<std::uint8_t> jpeg = red_jpeg();
  mv::shell::folder_model folder;
  folder.set_virtual_items("photos:", [&](const std::string& key, const mv::job_context*) -> mv::result<std::vector<std::uint8_t>> {
    ++asked;
    if (key == "photos:GONE") return mv::err(mv::status::not_found);
    return jpeg;
  });
  CHECK(folder.is_virtual_path("photos:ABC/L0/001"));
  CHECK_FALSE(folder.is_virtual_path("/Users/a/IMG_1.JPG"));
  CHECK_FALSE(folder.is_virtual_path("photos:"));

  // A real file beside the virtual ones: both kinds in one list.
  const fs::path real = d / "IMG_9.JPG";
  write_bytes(real, jpeg);
  std::vector<mv::shell::folder_model::list_entry> entries;
  mv::shell::folder_model::list_entry a;
  a.path_utf8 = "photos:ABC/L0/001";
  a.is_virtual = true;
  a.name_utf8 = "IMG_0412.HEIC";
  a.mtime_unix = 1'700'000'000;
  a.size = 12'000'000;
  entries.push_back(a);
  mv::shell::folder_model::list_entry v;
  v.path_utf8 = "photos:DEF/L0/002";
  v.is_virtual = true;
  v.name_utf8 = "IMG_0413.MOV";
  v.mtime_unix = 1'700'000'500;
  v.size = 8'000'000;
  entries.push_back(v);
  mv::shell::folder_model::list_entry nameless;  // dropped: nothing to show
  nameless.path_utf8 = "photos:NONAME";
  nameless.is_virtual = true;
  entries.push_back(nameless);
  mv::shell::folder_model::list_entry file;
  file.path_utf8 = utf8(real);
  entries.push_back(file);
  mv::shell::folder_model::list_entry missing;  // a file that is gone drops out, as before
  missing.path_utf8 = utf8(d / "gone.JPG");
  entries.push_back(missing);

  REQUIRE(folder.open_list("Photos Library", entries, jobs));
  const auto listing = folder.snapshot();
  CHECK(listing.is_list);
  CHECK(listing.title == "Photos Library");
  REQUIRE(listing.items.size() == 3);
  CHECK(listing.items[0].path_utf8 == "photos:ABC/L0/001");
  CHECK(listing.items[0].name_utf8 == "IMG_0412.HEIC");
  CHECK(listing.items[0].mtime_unix == 1'700'000'000);
  CHECK(listing.items[0].size == 12'000'000);
  CHECK(listing.items[1].name_utf8 == "IMG_0413.MOV");
  CHECK(listing.items[2].path_utf8 == utf8(real));
  CHECK(listing.items[2].name_utf8 == "IMG_9.JPG");

  // A virtual tile: the provider once, then the cache (same key as a file's).
  const std::string t1 = wait_thumb(folder, "photos:ABC/L0/001", 1'700'000'000, 12'000'000);
  CHECK_FALSE(t1.empty());
  CHECK(fs::exists(fs::path(t1)));
  CHECK(asked == 1);
  const std::string t2 = wait_thumb(folder, "photos:ABC/L0/001", 1'700'000'000, 12'000'000);
  CHECK(t2 == t1);
  CHECK(asked == 1);
  // A clip key never goes to the poster decoder (no file): the provider answers.
  const std::string t3 = wait_thumb(folder, "photos:DEF/L0/002", 1'700'000'500, 8'000'000);
  CHECK_FALSE(t3.empty());
  CHECK(asked == 2);
  // An asset that is gone: no tile, no crash.
  CHECK(wait_thumb(folder, "photos:GONE", 1, 1).empty());
  // An edit in Photos (a new stamp) is a new row.
  const std::string t4 = wait_thumb(folder, "photos:ABC/L0/001", 1'700'000'900, 12'000'000);
  CHECK_FALSE(t4.empty());
  CHECK(t4 != t1);

  folder.close();
  jobs.shutdown();
  mv::io::set_thumb_cache_dir_override("");
}

// docs/plans/edit-refresh.md S0: a saved edit of a library photo is a new photo,
// listed right after the one it was made from, with the change published as a
// relist is; never twice, never into a list that does not hold its source.
TEST_CASE("a new library photo is listed right after its source", "[shell][folder][photos]") {
  scratch_dir d("folder_virtual_insert");
  fs::create_directories(d / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(d / "thumbs"));
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  mv::shell::folder_model folder;
  auto entry = [](const char* key, const char* name) {
    mv::shell::folder_model::list_entry e;
    e.path_utf8 = key;
    e.is_virtual = true;
    e.name_utf8 = name;
    e.mtime_unix = 1'700'000'000;
    e.size = 12'000'000;
    return e;
  };
  // No list open: nothing to add to.
  CHECK_FALSE(folder.insert_virtual("photos:A", entry("photos:NEW", "IMG_0001-edit.jpg")));
  REQUIRE(folder.open_list("Photos Library", {entry("photos:A", "IMG_0001.HEIC"), entry("photos:B", "IMG_0002.HEIC")},
                           jobs));
  (void)folder.consume_changed();
  CHECK(folder.insert_virtual("photos:A", entry("photos:NEW", "IMG_0001-edit.jpg")));
  CHECK(folder.consume_changed());
  auto listing = folder.snapshot();
  REQUIRE(listing.items.size() == 3);
  CHECK(listing.items[0].path_utf8 == "photos:A");
  CHECK(listing.items[1].path_utf8 == "photos:NEW");
  CHECK(listing.items[1].name_utf8 == "IMG_0001-edit.jpg");
  CHECK(listing.items[2].path_utf8 == "photos:B");
  CHECK(listing.moments.size() == listing.items.size());
  // Already listed, an unknown source, or not virtual: refused.
  CHECK_FALSE(folder.insert_virtual("photos:B", entry("photos:NEW", "IMG_0001-edit.jpg")));
  CHECK_FALSE(folder.insert_virtual("photos:ZZZ", entry("photos:NEW2", "IMG_0009-edit.jpg")));
  auto plain = entry("photos:NEW3", "IMG_0003.jpg");
  plain.is_virtual = false;
  CHECK_FALSE(folder.insert_virtual("photos:A", plain));
  CHECK(folder.snapshot().items.size() == 3);
  folder.close();
  jobs.shutdown();
  mv::io::set_thumb_cache_dir_override("");
}

// docs/design/16 "Folder navigation": another computer's folder lists its folders
// as tiles, by key, ahead of its files -- and a folder of folders alone (a
// server's top) is a list too, not an empty one.
TEST_CASE("a remote list carries its folders as tiles, with or without files", "[shell][folder][remote]") {
  scratch_dir d("folder_virtual_remote");
  fs::create_directories(d / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(d / "thumbs"));
  mv::job_system jobs;
  REQUIRE(jobs.start(1) == mv::status::ok);
  mv::shell::folder_model folder;
  auto sub = [](const char* key, const char* name) {
    mv::io::subdir_entry s;
    s.path_utf8 = key;
    s.name_utf8 = name;
    return s;
  };
  REQUIRE(folder.open_list("FamilyNas", {}, jobs,
                           {sub("remote:0123456789abcdef/1111111111111111/", "Photos"),
                            sub("remote:0123456789abcdef/2222222222222222/", "Backups")}));
  auto listing = folder.snapshot();
  CHECK(listing.is_list);
  CHECK(listing.title == "FamilyNas");
  CHECK(listing.items.empty());
  REQUIRE(listing.subdirs.size() == 2);
  CHECK(listing.subdirs[0].path_utf8 == "remote:0123456789abcdef/1111111111111111/");
  CHECK(listing.subdirs[0].name_utf8 == "Photos");
  CHECK(listing.subdirs[1].name_utf8 == "Backups");
  CHECK(folder.subfolders().size() == 2);

  // Folders and files together: both kept, the folders as given.
  mv::shell::folder_model::list_entry f;
  f.path_utf8 = "remote:0123456789abcdef/1111111111111111/IMG_1.JPG";
  f.is_virtual = true;
  f.name_utf8 = "IMG_1.JPG";
  REQUIRE(folder.open_list("Photos", {f}, jobs, {sub("remote:0123456789abcdef/1111111111111111/2024/", "2024")}));
  listing = folder.snapshot();
  REQUIRE(listing.items.size() == 1);
  REQUIRE(listing.subdirs.size() == 1);
  CHECK(listing.subdirs[0].name_utf8 == "2024");

  // A search's result list has no folders.
  REQUIRE(folder.open_list("Results", {f}, jobs));
  CHECK(folder.snapshot().subdirs.empty());
  folder.close();
  jobs.shutdown();
  mv::io::set_thumb_cache_dir_override("");
}

// #836: another computer's tiles are each a whole original over the network. The cells on screen
// now, and the filmstrip around the photo, are the last asked for: they run first. A Photos
// asset's keep the lane's order.
TEST_CASE("another computer's tiles run newest first; Photos assets in order", "[shell][folder][remote]") {
  scratch_dir d("folder_virtual_order");
  fs::create_directories(d / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(d / "thumbs"));
  mv::job_system jobs;
  REQUIRE(jobs.start(2) == mv::status::ok);  // the background lane: one worker
  const std::vector<std::uint8_t> jpeg = red_jpeg();
  std::mutex m;
  std::vector<std::string> order;
  std::atomic<bool> gate{false};
  mv::shell::folder_model folder;
  const auto provider = [&](const std::string& key, const mv::job_context*) -> mv::result<std::vector<std::uint8_t>> {
    {
      std::lock_guard lock(m);
      order.push_back(key);
    }
    // The first holds the lane's only worker until everything else is queued.
    while (!gate.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return jpeg;
  };
  folder.set_virtual_items("remote:", provider);
  folder.set_virtual_items("photos:", provider);

  for (const std::string prefix : {"remote:0123456789abcdef/0123456789abcdef/", "photos:"}) {
    std::vector<mv::shell::folder_model::list_entry> entries;
    for (int i = 0; i < 5; ++i) {
      mv::shell::folder_model::list_entry e;
      e.path_utf8 = prefix + "IMG_" + std::to_string(i) + ".JPG";
      e.is_virtual = true;
      e.name_utf8 = "IMG_" + std::to_string(i) + ".JPG";
      e.mtime_unix = 1'700'000'000;
      e.size = 3'000'000;
      entries.push_back(e);
    }
    REQUIRE(folder.open_list("List", entries, jobs));
    {
      std::lock_guard lock(m);
      order.clear();
    }
    gate.store(false);
    std::atomic<int> done{0};
    for (const auto& e : entries) {
      folder.request_thumb(e.path_utf8, e.mtime_unix, e.size, [&](std::string, std::string) { ++done; });
      if (&e == &entries.front()) {
        // The first is running (holding the worker) before the rest are asked for.
        for (int i = 0; i < 1000; ++i) {
          std::lock_guard lock(m);
          if (!order.empty()) break;
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      }
    }
    gate.store(true);
    for (int i = 0; i < 2000 && done.load() < 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    REQUIRE(done.load() == 5);
    std::vector<std::string> want;
    want.push_back(entries[0].path_utf8);
    if (prefix == "photos:") {
      for (int i = 1; i < 5; ++i) want.push_back(entries[static_cast<std::size_t>(i)].path_utf8);
    } else {
      for (int i = 4; i >= 1; --i) want.push_back(entries[static_cast<std::size_t>(i)].path_utf8);
    }
    std::lock_guard lock(m);
    CHECK(order == want);
  }
  folder.close();
  jobs.shutdown();
  mv::io::set_thumb_cache_dir_override("");
}

// #835: another computer's tile whose cell has gone is called off through the provider's ctx,
// while it waits and while it fetches; one still on screen is made. Opening another list calls
// off every one.
TEST_CASE("a remote tile whose cell went is called off through the provider's ctx", "[shell][folder][remote]") {
  scratch_dir d("folder_virtual_gone");
  fs::create_directories(d / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(d / "thumbs"));
  mv::job_system jobs;
  REQUIRE(jobs.start(4) == mv::status::ok);
  const std::vector<std::uint8_t> jpeg = red_jpeg();
  std::atomic<int> running{0}, cancelled{0}, made{0};
  mv::shell::folder_model folder;
  folder.set_virtual_items("remote:", [&](const std::string&, const mv::job_context* ctx) -> mv::result<std::vector<std::uint8_t>> {
    REQUIRE(ctx);
    ++running;
    // A fetch: it polls its ctx, as library::tile does, for up to 5 s.
    for (int i = 0; i < 2500; ++i) {
      if (ctx->cancelled()) {
        ++cancelled;
        return mv::err(mv::status::cancelled);
      }
      if (i == 50) break;  // 100 ms: done, unless called off first
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ++made;
    return jpeg;
  });
  const std::string prefix = "remote:0123456789abcdef/0123456789abcdef/";
  std::vector<mv::shell::folder_model::list_entry> entries;
  for (int i = 0; i < 3; ++i) {
    mv::shell::folder_model::list_entry e;
    e.path_utf8 = prefix + "IMG_" + std::to_string(i) + ".JPG";
    e.is_virtual = true;
    e.name_utf8 = "IMG_" + std::to_string(i) + ".JPG";
    e.mtime_unix = 1'700'000'000 + i;
    e.size = 3'000'000;
    entries.push_back(e);
  }
  REQUIRE(folder.open_list("List", entries, jobs));
  std::mutex m;
  std::vector<std::pair<std::string, std::string>> ready;
  const auto on_ready = [&](std::string path, std::string thumb) {
    std::lock_guard lock(m);
    ready.emplace_back(std::move(path), std::move(thumb));
  };
  folder.request_thumb(entries[0].path_utf8, entries[0].mtime_unix, entries[0].size, on_ready);
  folder.request_thumb(entries[1].path_utf8, entries[1].mtime_unix, entries[1].size, on_ready);
  for (int i = 0; i < 500 && running.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  folder.thumb_gone(entries[0].path_utf8);  // scrolled away mid-fetch
  for (int i = 0; i < 2000; ++i) {
    {
      std::lock_guard lock(m);
      if (ready.size() == 2) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  {
    std::lock_guard lock(m);
    REQUIRE(ready.size() == 2);
    for (const auto& [path, thumb] : ready) {
      if (path == entries[0].path_utf8) CHECK(thumb.empty());
      if (path == entries[1].path_utf8) CHECK_FALSE(thumb.empty());
    }
    ready.clear();
  }
  CHECK(cancelled.load() == 1);
  CHECK(made.load() == 1);
  // Asked again (it came back on screen): a new request, made.
  folder.request_thumb(entries[0].path_utf8, entries[0].mtime_unix, entries[0].size, on_ready);
  // And one asked as another list opens is called off by the open.
  folder.request_thumb(entries[2].path_utf8, entries[2].mtime_unix, entries[2].size, on_ready);
  for (int i = 0; i < 500 && running.load() < 4; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(folder.open_list("Other", {}, jobs));
  for (int i = 0; i < 2000; ++i) {
    {
      std::lock_guard lock(m);
      if (ready.size() == 2) break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  {
    std::lock_guard lock(m);
    CHECK(ready.size() == 2);
  }
  CHECK(cancelled.load() == 3);
  folder.close();
  jobs.shutdown();
  mv::io::set_thumb_cache_dir_override("");
}
