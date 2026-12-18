// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 sensitive content in the app: the set the AI pack publishes
// (addon/sensitive_set.h). Pure C++: a stand-in pack. In mv_import_tests,
// which links mv_addon (on Windows mv_tests reaches the add-on host only
// through mediaviewer_core.dll); the blurred tile is test_sensitive_blur.cpp.
#include "catch_compat.h"

#include <cstdint>
#include <string>
#include <vector>

#include "addon/sensitive_set.h"

namespace {

struct fake_pack {
  std::vector<std::string> paths;
  std::uint64_t gen = 1;
  int reads = 0;
};

mv_status MV_CALL each(void* ctx, mv_addon_path_fn visit, void* user, uint64_t* out_gen) {
  auto* p = static_cast<fake_pack*>(ctx);
  ++p->reads;
  if (out_gen) *out_gen = p->gen;
  for (const auto& s : p->paths) {
    if (visit(user, s.c_str()) == 0) return MV_ERR_CANCELLED;
  }
  return MV_OK;
}
uint64_t MV_CALL generation(void* ctx) { return static_cast<fake_pack*>(ctx)->gen; }

}  // namespace

TEST_CASE("sensitive set: follows the pack's generation, reveals for the run", "[sensitive]") {
  mv::addon::reset_sensitive_for_tests();
  fake_pack pack;
  pack.paths = {"/p/a.jpg", "/p/c.mov"};
  mv_ai_api api{};
  api.struct_size = sizeof(api);
  api.ctx = &pack;
  // An older pack's table: no rows, nothing blurred.
  CHECK_FALSE(mv::addon::ai_sensitive(&api));
  api.each_sensitive = &each;
  api.sensitive_generation = &generation;
  mv::addon::publish_sensitive(mv::addon::ai_sensitive(&api));

  CHECK(mv::addon::is_sensitive("/p/a.jpg"));
  CHECK_FALSE(mv::addon::is_sensitive("/p/b.jpg"));
  CHECK(mv::addon::is_sensitive("/p/c.mov"));
  const int reads = pack.reads;
  (void)mv::addon::is_sensitive("/p/a.jpg");
  CHECK(pack.reads == reads);  // read again only when the generation moves

  const std::uint64_t g0 = mv::addon::sensitive_generation();
  mv::addon::reveal_sensitive("/p/a.jpg");
  CHECK_FALSE(mv::addon::is_sensitive("/p/a.jpg"));
  CHECK(mv::addon::in_sensitive_set("/p/a.jpg"));  // still kept off covers
  CHECK(mv::addon::is_revealed("/p/a.jpg"));
  const std::uint64_t g1 = mv::addon::sensitive_generation();
  CHECK(g1 != g0);

  pack.paths = {"/p/b.jpg"};
  ++pack.gen;
  CHECK(mv::addon::is_sensitive("/p/b.jpg"));
  CHECK_FALSE(mv::addon::in_sensitive_set("/p/c.mov"));
  CHECK(mv::addon::sensitive_generation() != g1);

  mv::addon::reveal_sensitive("/p/b.jpg");
  mv::addon::reveal_sensitive("/p/b.jpg", false);  // "Hide again"
  CHECK(mv::addon::is_sensitive("/p/b.jpg"));

  // The pack goes: nothing is blurred, nothing calls it.
  mv::addon::retract_sensitive();
  const int before = pack.reads;
  CHECK_FALSE(mv::addon::is_sensitive("/p/b.jpg"));
  CHECK(pack.reads == before);
  mv::addon::reset_sensitive_for_tests();
}
