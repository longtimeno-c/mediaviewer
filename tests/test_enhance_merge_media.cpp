// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's merges over the real host table (docs/design/29 "Merge"): the
// hosts' decoders and writer (abi/addon_media), the rows (addon/host.cpp), the
// add-on's port of them and its runner. Files made here, then a hidden case
// for real sequences:
//   MV_MERGE_SET=<folder> [MV_MERGE_KIND=hdr|panorama|focus] [MV_MERGE_CANVAS=1]
//   [MV_MERGE_LOOK=vivid] [MV_MERGE_NO_DEGHOST=1]  mv_ai_tests "[.merge-real]"
// prints what the card would offer, then writes the new file in that folder.
#include "catch_compat.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "abi/addon_media.h"
#include "addon/host.h"
#include "addons/enhance/host_port.h"
#include "addons/enhance/merge.h"
#include "addons/enhance/merge_groups.h"
#include "addons/enhance/runner.h"
#include "codec/decode.h"
#include "codec/exif.h"
#include "edit/encode.h"
#include "import_fixture.h"

using namespace mv::enhance;
using mv::test::scratch_dir;
using mv::test::utf8;

namespace {

namespace fs = std::filesystem;

mv::addon::host_services merge_services() {
  mv::addon::host_services svc;
  svc.still_rgb = &mv::addon::media::decode_still;  // the overlap check's small pictures
  svc.full_still = &mv::addon::media::full_still;
  svc.write_still = &mv::addon::media::write_still;
  svc.still_as_shot = &mv::addon::media::as_shot_still;
  svc.still_scene_linear = &mv::addon::media::scene_linear_still;
  svc.tag_values = &mv::addon::media::tag_values;
  svc.write_merged = &mv::addon::media::write_merged;
  return svc;
}

struct ended {
  std::mutex m;
  std::condition_variable cv;
  bool done = false, ok = false;
  std::string name, message;
};

void run_merge(run_port port, const std::string& path, job_request::merge_part part, ended& out,
               std::function<void(double)> progress = {}) {
  job_runner r(std::move(port));
  job_request req;
  req.path = path;
  req.item = item_kind::still;
  req.merge = std::move(part);
  const std::string refused = r.check(req);
  INFO(refused);
  REQUIRE(refused.empty());
  job_events ev;
  ev.progress = std::move(progress);
  ev.done = [&](bool ok, const std::string& name, const std::string& message) {
    std::lock_guard lock(out.m);
    out.done = true;
    out.ok = ok;
    out.name = name;
    out.message = message;
    out.cv.notify_all();
  };
  r.start(std::move(req), std::move(ev));
  std::unique_lock lock(out.m);
  REQUIRE(out.cv.wait_for(lock, std::chrono::minutes(15), [&] { return out.done; }));
}

std::vector<std::uint8_t> picture(int w, int h, int blur_side) {
  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4, 255);
  const auto at = [](int x, int y) {
    std::uint32_t n = static_cast<std::uint32_t>(x / 5) * 374761393u + static_cast<std::uint32_t>(y / 5) * 668265263u;
    n = (n ^ (n >> 13)) * 1274126177u;
    return 40 + static_cast<int>((n >> 16) % 170);
  };
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      int v = at(x, y);
      if ((x < w / 2) == (blur_side == 0)) {
        v = 0;
        for (int d = -6; d <= 6; ++d) v += at(std::max(0, x + d), y) + at(x, std::max(0, y + d));
        v /= 26;
      }
      for (int c = 0; c < 3; ++c) rgba[(static_cast<std::size_t>(y) * w + x) * 4 + c] = static_cast<std::uint8_t>(v);
    }
  }
  mv::codec::raster r;
  r.width = static_cast<std::uint32_t>(w);
  r.height = static_cast<std::uint32_t>(h);
  r.rgba = rgba;
  mv::edit::encode_options o;
  o.format = mv::edit::image_format::jpeg;
  o.quality = 95;
  auto b = mv::edit::encode(r, o, {});
  REQUIRE(b);
  return *b;
}

}  // namespace

TEST_CASE("merge: through the host table, one new file that names its sources", "[enhance][merge]") {
  mv::addon::host_table table(merge_services());
  REQUIRE(has_merge_rows(table.api()));
  if (!merge::available() || !merge::built(merge::kind::focus)) SKIP("built without OpenCV, or without focus stacking");
  scratch_dir s("enhance_merge");
  const fs::path a = s / "IMG_1.JPG", b = s / "IMG_2.JPG";
  mv::test::write_bytes(a, picture(480, 320, 0));
  mv::test::write_bytes(b, picture(480, 320, 1));
  const auto before_a = mv::test::read_bytes(a), before_b = mv::test::read_bytes(b);
  job_request::merge_part part;
  part.k = merge::kind::focus;
  part.paths = {utf8(a), utf8(b)};
  ended out;
  run_merge(run_port_of(table.api(), ""), utf8(a), part, out);
  INFO(out.message);
  REQUIRE(out.ok);
  CHECK(mv::test::read_bytes(a) == before_a);
  CHECK(mv::test::read_bytes(b) == before_b);
  const fs::path made = fs::path(out.name).is_absolute() ? fs::path(out.name) : s / out.name;
  CHECK(made.filename().string().find("-focus") != std::string::npos);
  const auto bytes = mv::test::read_bytes(made);
  REQUIRE(mv::codec::decode(bytes));
  // The sources, by name, in the new file's XMP.
  const std::string text(bytes.begin(), bytes.end());
  CHECK(text.find("IMG_1.JPG") != std::string::npos);
  CHECK(text.find("IMG_2.JPG") != std::string::npos);
  // Never a folder's path.
  CHECK(text.find(utf8(a.parent_path())) == std::string::npos);
}

TEST_CASE("merge: merge_xmp keeps a packet's own facts", "[enhance][merge]") {
  const std::vector<std::string> names = {"A & B.jpg", "C.CR3"};
  const auto fresh = mv::addon::media::merge_xmp({}, names, "Enhance HDR");
  const std::string t(fresh.begin(), fresh.end());
  CHECK(t.find("A &amp; B.jpg") != std::string::npos);
  CHECK(t.find("C.CR3") != std::string::npos);
  // Once more over its own output: still one packet, the new names.
  const std::vector<std::string> other = {"D.jpg", "E.jpg"};
  const auto twice = mv::addon::media::merge_xmp(fresh, other, "Enhance HDR");
  const std::string u(twice.begin(), twice.end());
  CHECK(u.find("D.jpg") != std::string::npos);
}

TEST_CASE("merge: a real sequence", "[.merge-real]") {
  const char* dir = std::getenv("MV_MERGE_SET");
  if (!dir) SKIP("MV_MERGE_SET not set");
  std::vector<std::string> files;
  for (const auto& e : fs::directory_iterator(dir)) {
    const std::string n = e.path().filename().string();
    if (n.empty() || n[0] == '.' || n.find("tonemapped") != std::string::npos || n.find("expected") != std::string::npos ||
        n.find("-hdr") != std::string::npos || n.find("-pano") != std::string::npos || n.find("-focus") != std::string::npos) {
      continue;
    }
    files.push_back(utf8(e.path()));
  }
  std::sort(files.begin(), files.end());
  REQUIRE(files.size() >= 2);
  mv::addon::host_table table(merge_services());
  run_port port = run_port_of(table.api(), "");
  job_runner finder(port);
  const auto now = [] { return std::chrono::steady_clock::now(); };
  const auto secs = [](auto d) { return std::chrono::duration<double>(d).count(); };
  auto t0 = now();
  const auto name = [](merge::kind k) {
    return k == merge::kind::hdr ? "hdr" : k == merge::kind::focus ? "focus" : "panorama";
  };
  if (const auto f = finder.find_merge(files[files.size() / 2], {})) {
    std::printf("suggested: %s, %zu photos: %s (%.2f s)\n", name(f->k), f->paths.size(), f->what.c_str(), secs(now() - t0));
  } else {
    std::printf("suggested: nothing (%.2f s)\n", secs(now() - t0));
  }
  t0 = now();
  const auto marked = finder.find_merge(files[0], files);
  REQUIRE(marked);
  std::printf("marked: %s, %zu photos: %s, %u x %u (%.2f s)\n", name(marked->k), marked->paths.size(),
              marked->what.c_str(), marked->width, marked->height, secs(now() - t0));
  job_request::merge_part part;
  part.k = marked->k;
  part.paths = marked->paths;
  part.width = marked->width;
  part.height = marked->height;
  if (const char* k = std::getenv("MV_MERGE_KIND")) {
    const std::string kind = k;
    part.k = kind == "hdr" ? merge::kind::hdr : kind == "focus" ? merge::kind::focus : merge::kind::panorama;
  }
  part.keep_canvas = std::getenv("MV_MERGE_CANVAS") != nullptr;
  part.deghost = std::getenv("MV_MERGE_NO_DEGHOST") == nullptr;
  if (const char* look = std::getenv("MV_MERGE_LOOK")) part.look = look;
  t0 = now();
  ended out;
  const bool stages = std::getenv("MV_MERGE_STAGES") != nullptr;  // where the time goes
  run_merge(port, files[0], part, out, [&](double f) {
    if (stages) std::printf("  %5.1f s  %3.0f %%\n", secs(now() - t0), f * 100);
  });
  std::printf("%s: %s %s %s in %.1f s\n", name(part.k), out.ok ? "ok" : "FAILED", out.name.c_str(), out.message.c_str(),
              secs(now() - t0));
  CHECK(out.ok);
}
