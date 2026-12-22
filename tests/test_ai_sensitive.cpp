// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Sensitive content (#833, src/addons/ai/sensitive.h): the head file, its
// forward pass against tools/package/sensitive-export.py's golden numbers, the
// clip rule and the marks. Pure C++, no models: every case runs everywhere.
#include "catch_compat.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "abi/addon_media.h"
#include "addon/sensitive_set.h"
#include "addons/ai/sensitive.h"
#include "import_fixture.h"
#include "io/file.h"
#include "io/paths.h"

using namespace mv::ai;

namespace {

bool near(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

// sensitive-export.py golden_inputs(): v_i[j] = sin(1 + 7 i + 0.37 j), normalised.
std::vector<float> golden_input(int i, std::uint32_t dim) {
  std::vector<double> v(dim);
  double n = 0;
  for (std::uint32_t j = 0; j < dim; ++j) {
    v[j] = std::sin(1.0 + 7.0 * i + 0.37 * j);
    n += v[j] * v[j];
  }
  n = std::sqrt(n);
  std::vector<float> out(dim);
  for (std::uint32_t j = 0; j < dim; ++j) out[j] = static_cast<float>(v[j] / n);
  return out;
}

std::vector<std::uint8_t> head_file(const std::string& json, const std::vector<float>& w) {
  std::vector<std::uint8_t> b = {'M', 'V', 'S', 'H', 'E', 'A', 'D', '1'};
  const auto n = static_cast<std::uint32_t>(json.size());
  for (int k = 0; k < 4; ++k) b.push_back(static_cast<std::uint8_t>(n >> (8 * k)));
  b.insert(b.end(), json.begin(), json.end());
  while (b.size() % 4) b.push_back(0);
  const std::size_t at = b.size();
  b.resize(at + 4 * w.size());
  std::memcpy(b.data() + at, w.data(), 4 * w.size());  // little-endian hosts only, as the app
  return b;
}

// dim 2: x -> (x - [0.5, 0]) * [2, 1] -> dense 2->1 [1, -1] + 0.25 -> sigmoid
const char* kTiny =
    R"({"tower":"t","dim":2,"layers":[{"op":"norm","n":2,"mean":0,"inv_std":2},)"
    R"({"op":"dense","in":2,"out":1,"relu":false,"w":4,"b":6},{"op":"sigmoid"}]})";
const std::vector<float> kTinyW = {0.5f, 0.0f, 2.0f, 1.0f, 1.0f, -1.0f, 0.25f};

}  // namespace

TEST_CASE("sensitive: a head file computes its layers", "[sensitive]") {
  auto h = sensitive_head::parse(head_file(kTiny, kTinyW));
  REQUIRE(h);
  CHECK(h->dim() == 2);
  CHECK(h->tower() == "t");
  const std::vector<float> v = {1.0f, 0.5f};
  // (1 - .5) * 2 = 1; (.5 - 0) * 1 = .5; 1 - .5 + .25 = .75
  CHECK(near(h->score(v), 1.0 / (1.0 + std::exp(-0.75)), 1e-6));
  // The wrong width scores 0, never reads past the vector.
  CHECK(h->score(std::vector<float>{1.0f}) == 0.0f);
}

TEST_CASE("sensitive: a damaged head file is refused", "[sensitive]") {
  CHECK_FALSE(sensitive_head::parse(std::vector<std::uint8_t>{}));
  auto bad_magic = head_file(kTiny, kTinyW);
  bad_magic[0] = 'X';
  CHECK_FALSE(sensitive_head::parse(bad_magic));
  // Weights cut short: the dense bias falls outside them.
  CHECK_FALSE(sensitive_head::parse(head_file(kTiny, {0.5f, 0.0f, 2.0f, 1.0f, 1.0f, -1.0f})));
  // No sigmoid or clamp at the end.
  CHECK_FALSE(sensitive_head::parse(head_file(
      R"({"dim":2,"layers":[{"op":"dense","in":2,"out":1,"w":0,"b":2}]})", {1, 1, 0})));
  // A layer that does not take the width before it.
  CHECK_FALSE(sensitive_head::parse(head_file(
      R"({"dim":2,"layers":[{"op":"dense","in":3,"out":1,"w":0,"b":3},{"op":"sigmoid"}]})", {1, 1, 1, 0})));
  // Two outputs.
  CHECK_FALSE(sensitive_head::parse(head_file(
      R"({"dim":1,"layers":[{"op":"dense","in":1,"out":2,"w":0,"b":2},{"op":"sigmoid"}]})", {1, 1, 0, 0})));
  // A layer after the end.
  CHECK_FALSE(sensitive_head::parse(head_file(
      R"({"dim":1,"layers":[{"op":"dense","in":1,"out":1,"w":0,"b":1},{"op":"clamp"},{"op":"sigmoid"}]})", {1, 0})));
  // An op this build does not know: unsupported, not a guess.
  auto unknown = sensitive_head::parse(head_file(
      R"({"dim":1,"layers":[{"op":"gelu"},{"op":"sigmoid"}]})", {}));
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error() == mv::status::unsupported_format);
}

TEST_CASE("sensitive: clamp passes a score through", "[sensitive]") {
  auto h = sensitive_head::parse(head_file(
      R"({"dim":1,"layers":[{"op":"dense","in":1,"out":1,"w":0,"b":1},{"op":"clamp"}]})", {2.0f, 0.1f}));
  REQUIRE(h);
  CHECK(near(h->score(std::vector<float>{0.2f}), 0.5f, 1e-6));
  CHECK(h->score(std::vector<float>{1.0f}) == 1.0f);   // 2.1 -> 1
  CHECK(h->score(std::vector<float>{-1.0f}) == 0.0f);  // -1.9 -> 0
}

TEST_CASE("sensitive: the B/32 head matches sensitive-export.py", "[sensitive]") {
  // tests/data/ai/sensitive-b32.bin: LAION's clip_autokeras_nsfw_b32 (MIT),
  // converted by tools/package/sensitive-export.py; the numbers are its
  // `forward` on golden_inputs (and ai-models.json's export.golden).
  const auto path = std::filesystem::path(MV_AI_TEST_DATA) / "sensitive-b32.bin";
  auto h = sensitive_head::open(path.string());
  REQUIRE(h);
  REQUIRE(h->dim() == 512);
  const double want[17] = {0.022709, 0.000000, 0.000000, 0.000000, 0.000000, 0.000341, 0.032151, 0.036857, 0.287914,
                           0.001327, 0.000000, 0.000000, 0.000000, 0.000000, 0.002653, 0.024501, 0.085479};
  for (int i = 0; i < 17; ++i) {
    INFO("input " << i);
    CHECK(near(h->score(golden_input(i, 512)), want[i], 2e-5));
  }
}

TEST_CASE("sensitive: a clip needs a second moment near its best", "[sensitive]") {
  CHECK(combine_moments({}).score == 0.0f);
  CHECK(combine_moments({}).pts_ms == -1);
  // A photo: its one score.
  const moment_score photo[] = {{-1, 0.8f}};
  CHECK(combine_moments(photo).score == 0.8f);
  CHECK(combine_moments(photo).pts_ms == -1);
  // Two moments: the best.
  const moment_score two[] = {{0, 0.1f}, {500, 0.9f}};
  CHECK(combine_moments(two).score == 0.9f);
  CHECK(combine_moments(two).pts_ms == 500);
  // One stray frame among many: held to the second plus the margin.
  const moment_score stray[] = {{0, 0.05f}, {2000, 0.97f}, {4000, 0.1f}, {6000, 0.02f}};
  CHECK(near(combine_moments(stray).score, 0.1f + kClipSecondMargin));
  CHECK(combine_moments(stray).pts_ms == 2000);
  // Two moments agree: the best stands.
  const moment_score agree[] = {{0, 0.05f}, {2000, 0.97f}, {4000, 0.9f}};
  CHECK(near(combine_moments(agree).score, 0.97f));
}

TEST_CASE("sensitive: a person's mark holds over the model", "[sensitive]") {
  CHECK(is_flagged(0.9f, 0.75f, sensitive_mark::none));
  CHECK_FALSE(is_flagged(0.5f, 0.75f, sensitive_mark::none));
  CHECK(is_flagged(0.75f, 0.75f, sensitive_mark::none));  // at the threshold counts
  CHECK_FALSE(is_flagged(0.99f, 0.75f, sensitive_mark::not_sensitive));
  CHECK(is_flagged(0.0f, 0.75f, sensitive_mark::blur));
  sensitive_levels l;
  l.at = {0.9f, 0.7f, 0.4f};
  CHECK(l.threshold(sensitivity::low) == 0.9f);
  CHECK(l.threshold(sensitivity::high) == 0.4f);
  CHECK(l.threshold(static_cast<sensitivity>(9)) == 0.4f);
}

#include "addons/ai/index_db.h"

namespace {

struct temp_index {
  std::filesystem::path dir;
  temp_index() {
    dir = std::filesystem::temp_directory_path() /
          ("mv-sensitive-" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }
  ~temp_index() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

}  // namespace

TEST_CASE("sensitive: scores and marks in the index", "[sensitive]") {
  temp_index t;
  const std::string spec = "clip-vit-b32";
  auto d = index_db::open((t.dir / "index.db").string());
  REQUIRE(d);
  auto root = (*d)->add_root("/library", true);
  REQUIRE(root);
  std::vector<index_db::seen_file> files(4);
  files[0].path = "/library/a.jpg";
  files[1].path = "/library/b.mov";
  files[1].kind = asset_kind::video;
  files[2].path = "/library/c.pdf";
  files[2].kind = asset_kind::document;
  files[3].path = "/library/sub/d.jpg";
  for (auto& f : files) {
    f.mtime = 7;
    f.size = 100;
  }
  auto ups = (*d)->see_assets(*root, files, (*d)->next_generation());
  REQUIRE(ups);
  REQUIRE(ups->size() == 4);
  std::int64_t id[4];
  for (int i = 0; i < 4; ++i) id[i] = (*ups)[static_cast<std::size_t>(i)].id;  // in the order seen
  const std::vector<float> e(8, 0.25f);
  const frame_in photo{.emb = e};
  const frame_in clip_a{.pts_ms = 0, .emb = e}, clip_b{.pts_ms = 1000, .emb = e};
  const frame_in page{.pts_ms = 0, .flags = kFramePage, .emb = e};
  REQUIRE((*d)->commit_frames(id[0], spec, std::span(&photo, 1), work_state::done, 0, 8));
  const frame_in clip[] = {clip_a, clip_b};
  REQUIRE((*d)->commit_frames(id[1], spec, clip, work_state::done, 0, 8));
  REQUIRE((*d)->commit_frames(id[2], spec, std::span(&page, 1), work_state::done, 0, 8));

  // The document is never scored; the photo and the clip are, by row count.
  auto todo = (*d)->sensitive_pending(spec, 10);
  REQUIRE(todo.size() == 2);
  CHECK(todo[0].asset == id[0]);
  CHECK(todo[0].frames == 1);
  CHECK(todo[1].frames == 2);
  const std::string stamp0 = (*d)->content_stamp(spec, std::vector<std::int64_t>{*root});
  const index_db::sensitive_score_in in[] = {{id[0], 0.9f, -1, 1}, {id[1], 0.2f, 1000, 2}};
  REQUIRE((*d)->put_sensitive(spec, in));
  CHECK((*d)->sensitive_pending(spec, 10).empty());
  CHECK((*d)->sensitive_scored(spec) == 2);
  CHECK((*d)->content_stamp(spec, std::vector<std::int64_t>{*root}) != stamp0);
  // Another tower's scores sit beside them (a migration): neither replaces the other.
  const index_db::sensitive_score_in other[] = {{id[0], 0.1f, -1, 1}};
  REQUIRE((*d)->put_sensitive("clip-vit-h14-test", other));
  CHECK((*d)->sensitive_scored(spec) == 2);
  CHECK((*d)->sensitive_scored("clip-vit-h14-test") == 1);

  // A changed clip is scored again.
  const frame_in clip3[] = {clip_a, clip_b, frame_in{.pts_ms = 2000, .emb = e}};
  REQUIRE((*d)->commit_frames(id[1], spec, clip3, work_state::done, 0, 8));
  REQUIRE((*d)->sensitive_pending(spec, 10).size() == 1);

  // Marks: by name, mtime and size; one never scored still lists.
  REQUIRE((*d)->set_sensitive_mark("/library/sub/d.jpg", 1));
  REQUIRE((*d)->set_sensitive_mark("/library/a.jpg", 0));
  CHECK_FALSE((*d)->set_sensitive_mark("/library/none.jpg", 1));
  auto rows = (*d)->sensitive_rows(spec);
  REQUIRE(rows.size() == 3);
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
  CHECK(rows[0].path == "/library/a.jpg");
  CHECK(rows[0].mark == 0);
  CHECK(near(rows[0].score, 0.9f));
  CHECK(rows[1].path == "/library/b.mov");
  CHECK(rows[1].mark == -1);
  CHECK(rows[1].pts_ms == 1000);
  CHECK(rows[2].path == "/library/sub/d.jpg");
  CHECK(rows[2].mark == 1);
  CHECK(rows[2].score == -1.0f);
  // Under another spec: only the marks.
  CHECK((*d)->sensitive_rows("clip-vit-l14").size() == 2);
  REQUIRE((*d)->set_sensitive_mark("/library/a.jpg", -1));
  CHECK((*d)->sensitive_rows(spec).size() == 3);  // a.jpg keeps its score
  REQUIRE((*d)->clear_sensitive_marks());
  CHECK((*d)->sensitive_rows(spec).size() == 2);
  CHECK(index_db::mark_name("C:\\Photos\\x.jpg") == "x.jpg");
  CHECK(index_db::mark_name("photos:ABC") == "photos:ABC");

  // A reader opens it, and an index made before the tables reads as empty.
  d->reset();
  auto r = index_db::open_read_only((t.dir / "index.db").string());
  REQUIRE(r);
  CHECK((*r)->sensitive_scored(spec) == 2);
}

// ---- a flagged clip's moment tiles (the host side) -------------------------

namespace {

struct moment_pack {
  std::vector<std::string> paths;
};

mv_status MV_CALL moment_each(void* ctx, mv_addon_path_fn visit, void* user, uint64_t* out_gen) {
  if (out_gen) *out_gen = 1;
  for (const auto& s : static_cast<moment_pack*>(ctx)->paths) {
    if (visit(user, s.c_str()) == 0) return MV_ERR_CANCELLED;
  }
  return MV_OK;
}
uint64_t MV_CALL moment_generation(void*) { return 1; }

std::vector<std::uint8_t> bytes_of(const std::string& path) {
  auto b = mv::io::read_all(path);
  return b ? std::move(b).value() : std::vector<std::uint8_t>{};
}

}  // namespace

TEST_CASE("sensitive: a flagged clip's moment tiles are its blurred copies", "[ai][sensitive][moment]") {
  // Clips are scored (sensitive_pending: kinds 1 and 2), so a search hit at a
  // clip's moment is a tile of a flagged file: both desktops draw it from
  // host table moment_thumbnail (addon_media.cpp), which blurs it as the
  // folder's poster is blurred.
  mv::test::scratch_dir dir("ai-moment-blur");
  const auto utf8 = [](const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
  };
  std::filesystem::create_directories(dir / "thumbs");
  mv::io::set_thumb_cache_dir_override(utf8(dir / "thumbs"));
  mv::test::write_bytes(dir / "clip.mov", std::vector<std::uint8_t>(64, 1));
  const std::string clip = utf8(dir / "clip.mov");
  mv::addon::rgb_image frame;
  frame.width = 64;
  frame.height = 48;
  frame.rgb.resize(64u * 48u * 3u);
  for (std::size_t i = 0; i < frame.rgb.size(); ++i) frame.rgb[i] = static_cast<std::uint8_t>((i * 37) % 251);

  mv::addon::reset_sensitive_for_tests();
  auto plain = mv::addon::media::moment_thumbnail(clip, 1500, &frame);
  REQUIRE(plain);
  REQUIRE(mv::addon::media::moment_thumbnail(clip, 1500, nullptr).value() == plain.value());

  moment_pack pack{{clip}};
  mv_ai_api api{};
  api.struct_size = sizeof(api);
  api.ctx = &pack;
  api.each_sensitive = &moment_each;
  api.sensitive_generation = &moment_generation;
  mv::addon::publish_sensitive(mv::addon::ai_sensitive(&api));

  auto looked = mv::addon::media::moment_thumbnail(clip, 1500, nullptr);
  REQUIRE(looked);
  CHECK(looked.value() != plain.value());
  CHECK(bytes_of(looked.value()) != bytes_of(plain.value()));
  CHECK(bytes_of(looked.value()).size() > 4);
  // Made again from a frame: the same blurred copy.
  auto made = mv::addon::media::moment_thumbnail(clip, 1500, &frame);
  REQUIRE(made);
  CHECK(made.value() == looked.value());
  // Another moment of the same clip has its own blurred copy.
  auto other = mv::addon::media::moment_thumbnail(clip, 4000, &frame);
  REQUIRE(other);
  CHECK(other.value() != looked.value());

  // Show: the real tile for the run.
  mv::addon::reveal_sensitive(clip);
  CHECK(mv::addon::media::moment_thumbnail(clip, 1500, nullptr).value() == plain.value());

  mv::addon::reset_sensitive_for_tests();
  mv::io::set_thumb_cache_dir_override({});
}
