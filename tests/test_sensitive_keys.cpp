// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 S6 (docs/plans/sensitive-shell-previews.md, option A): the keys the
// Explorer and Quick Look handlers check (io/sensitive_keys.h) and the app's
// writer that keeps them in step with the AI pack's set
// (addon/sensitive_keys_writer.h). In mv_import_tests, beside the set's tests.
#include "catch_compat.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "addon/sensitive_keys_writer.h"
#include "addon/sensitive_set.h"
#include "import_fixture.h"
#include "io/sensitive_keys.h"

namespace {

namespace keys = mv::io::sensitive_keys;
using mv::test::pattern;
using mv::test::read_bytes;
using mv::test::scratch_dir;
using mv::test::utf8;
using mv::test::write_bytes;

std::span<const std::uint8_t> head_of(const std::vector<std::uint8_t>& b) {
  return std::span<const std::uint8_t>(b).first(std::min(b.size(), keys::kEdgeBytes));
}
std::span<const std::uint8_t> tail_of(const std::vector<std::uint8_t>& b) {
  return std::span<const std::uint8_t>(b).last(std::min(b.size(), keys::kEdgeBytes));
}

struct fake_pack {
  std::vector<std::string> paths;
  std::uint64_t gen = 1;
};
mv_status MV_CALL each(void* ctx, mv_addon_path_fn visit, void* user, uint64_t* out_gen) {
  auto* p = static_cast<fake_pack*>(ctx);
  if (out_gen) *out_gen = p->gen;
  if (p->gen == 0) return MV_OK;
  for (const auto& s : p->paths) {
    if (visit(user, s.c_str()) == 0) return MV_ERR_CANCELLED;
  }
  return MV_OK;
}
uint64_t MV_CALL generation(void* ctx) { return static_cast<fake_pack*>(ctx)->gen; }

}  // namespace

TEST_CASE("sensitive keys: a content key is the size and both ends, salted", "[sensitive][sensitive-keys]") {
  scratch_dir dir("skeys");
  const auto small = pattern(1000, 1);
  const auto large = pattern(300 * 1024, 2);
  write_bytes(dir / "small.jpg", small);
  write_bytes(dir / "large.mov", large);
  auto salt = keys::load_or_make_salt(utf8(dir.root()));
  REQUIRE(salt);
  auto again = keys::load_or_make_salt(utf8(dir.root()));
  REQUIRE(again);
  CHECK(*again == *salt);  // one per install

  for (const auto* name : {"small.jpg", "large.mov"}) {
    const auto bytes = read_bytes(dir / name);
    auto k = keys::key_of_file(*salt, utf8(dir / name), keys::kind::content);
    REQUIRE(k);
    // What the Explorer handler computes from its stream.
    CHECK(*k == keys::content_key(*salt, bytes.size(), head_of(bytes), tail_of(bytes)));
  }

  // Another salt, another key: a key alone says nothing.
  keys::salt other = *salt;
  other[0] ^= 1;
  CHECK(keys::content_key(other, large.size(), head_of(large), tail_of(large)) !=
        keys::content_key(*salt, large.size(), head_of(large), tail_of(large)));
  // A rewrite that changes an end (a rotation rewrites the header) is a new key.
  auto edited = large;
  edited.back() ^= 0xff;
  CHECK(keys::content_key(*salt, edited.size(), head_of(edited), tail_of(edited)) !=
        keys::content_key(*salt, large.size(), head_of(large), tail_of(large)));
}

TEST_CASE("sensitive keys: a file key follows the file, not its bytes", "[sensitive][sensitive-keys]") {
  scratch_dir dir("skeysf");
  write_bytes(dir / "a.jpg", pattern(5000, 3));
  write_bytes(dir / "b.jpg", pattern(5000, 3));  // the same bytes, another file
  auto salt = keys::load_or_make_salt(utf8(dir.root()));
  REQUIRE(salt);
  auto a = keys::key_of_file(*salt, utf8(dir / "a.jpg"), keys::kind::file);
  auto a2 = keys::key_of_file(*salt, utf8(dir / "a.jpg"), keys::kind::file);
  auto b = keys::key_of_file(*salt, utf8(dir / "b.jpg"), keys::kind::file);
  REQUIRE(a);
  REQUIRE(a2);
  REQUIRE(b);
  CHECK(*a == *a2);
  CHECK(*a != *b);
  mv::test::set_mtime(dir / "a.jpg", 1'600'000'000);
  auto touched = keys::key_of_file(*salt, utf8(dir / "a.jpg"), keys::kind::file);
  REQUIRE(touched);
  CHECK(*touched != *a);
  CHECK_FALSE(keys::key_of_file(*salt, utf8(dir / "gone.jpg"), keys::kind::file));
}

TEST_CASE("sensitive keys: the file holds keys only and checks its salt", "[sensitive][sensitive-keys]") {
  scratch_dir dir("skeysw");
  const std::string d = utf8(dir.root());
  CHECK(keys::key_set::load(d).error() == mv::status::not_found);  // setting never on

  auto salt = keys::load_or_make_salt(d);
  REQUIRE(salt);
  keys::key k1{};
  keys::key k2{};
  k1.fill(7);
  k2.fill(3);
  REQUIRE(keys::write_keys(d, *salt, keys::kind::content, {k1, k2, k1}));
  // A header and two keys: nothing else (no names, no scores).
  CHECK(read_bytes(dir / keys::kKeysName).size() == 24 + 2 * 32);
  auto set = keys::key_set::load(d);
  REQUIRE(set);
  CHECK(set->which() == keys::kind::content);
  CHECK(set->salt_bytes() == *salt);
  CHECK(set->contains(k1));
  CHECK(set->contains(k2));
  keys::key k3{};
  CHECK_FALSE(set->contains(k3));

  // Rewritten in one step.
  REQUIRE(keys::write_keys(d, *salt, keys::kind::content, {k3}));
  set = keys::key_set::load(d);
  REQUIRE(set);
  CHECK(set->contains(k3));
  CHECK_FALSE(set->contains(k1));

  // A salt that is not the one the keys were made with: not read.
  auto salt_bytes = read_bytes(dir / keys::kSaltName);
  salt_bytes[0] ^= 1;
  write_bytes(dir / keys::kSaltName, salt_bytes);
  CHECK(keys::key_set::load(d).error() == mv::status::corrupt);
  salt_bytes[0] ^= 1;
  write_bytes(dir / keys::kSaltName, salt_bytes);
  REQUIRE(keys::key_set::load(d));

  // Damaged: not read.
  auto file = read_bytes(dir / keys::kKeysName);
  file.pop_back();
  write_bytes(dir / keys::kKeysName, file);
  CHECK(keys::key_set::load(d).error() == mv::status::corrupt);

  // Off: the keys go, the salt stays.
  REQUIRE(keys::remove_keys(d));
  REQUIRE(keys::remove_keys(d));  // none there is fine
  CHECK(keys::key_set::load(d).error() == mv::status::not_found);
  CHECK(keys::load_salt(d));
}

TEST_CASE("sensitive keys: the app's writer follows the pack's set", "[sensitive][sensitive-keys]") {
  mv::addon::reset_sensitive_for_tests();
  scratch_dir dir("skeysapp");
  scratch_dir pics("skeyspics");
  write_bytes(pics / "flagged.jpg", pattern(2000, 4));
  write_bytes(pics / "other.jpg", pattern(2000, 5));
  const std::string d = utf8(dir.root() / "keys");

  fake_pack pack;
  pack.paths = {utf8(pics / "flagged.jpg"), "photos:ABC/L0/001", utf8(pics / "missing.jpg")};
  mv_ai_api api{};
  api.struct_size = sizeof(api);
  api.ctx = &pack;
  api.each_sensitive = &each;
  api.sensitive_generation = &generation;

  // No folder named: the writer does nothing.
  mv::addon::publish_sensitive(mv::addon::ai_sensitive(&api));
  mv::addon::wait_sensitive_keys_idle_for_tests();
  CHECK(keys::key_set::load(d).error() == mv::status::not_found);

  mv::addon::set_sensitive_keys_dir(d);
  // A pack attaching writes them.
  mv::addon::publish_sensitive(mv::addon::ai_sensitive(&api));
  mv::addon::wait_sensitive_keys_idle_for_tests();
  auto set = keys::key_set::load(d);
  REQUIRE(set);
  CHECK(set->which() == keys::kNative);
  auto flagged = keys::key_of_file(set->salt_bytes(), utf8(pics / "flagged.jpg"), keys::kNative);
  auto other = keys::key_of_file(set->salt_bytes(), utf8(pics / "other.jpg"), keys::kNative);
  REQUIRE(flagged);
  REQUIRE(other);
  CHECK(set->contains(*flagged));
  CHECK_FALSE(set->contains(*other));
  // A library item (photos:...) and a missing file are no files: one key in all.
  CHECK(read_bytes(dir.root() / "keys" / keys::kKeysName).size() == 24 + 32);

  // The pack's event: the set moved.
  pack.paths.push_back(utf8(pics / "other.jpg"));
  ++pack.gen;
  mv::addon::note_sensitive_changed();
  mv::addon::wait_sensitive_keys_idle_for_tests();
  set = keys::key_set::load(d);
  REQUIRE(set);
  CHECK(set->contains(*flagged));
  CHECK(set->contains(*other));

  // A shown picture is still flagged: Show is for the app only.
  mv::addon::reveal_sensitive(utf8(pics / "flagged.jpg"));
  mv::addon::note_sensitive_changed();
  mv::addon::wait_sensitive_keys_idle_for_tests();
  set = keys::key_set::load(d);
  REQUIRE(set);
  CHECK(set->contains(*flagged));

  // The pack detaching leaves them (the setting is still on).
  mv::addon::retract_sensitive();
  mv::addon::note_sensitive_changed();
  mv::addon::wait_sensitive_keys_idle_for_tests();
  CHECK(keys::key_set::load(d));

  // The setting turned off: deleted; the salt stays for next time.
  pack.gen = 0;
  mv::addon::publish_sensitive(mv::addon::ai_sensitive(&api));
  mv::addon::note_sensitive_changed();
  mv::addon::wait_sensitive_keys_idle_for_tests();
  CHECK(keys::key_set::load(d).error() == mv::status::not_found);
  CHECK(keys::load_salt(d));

  mv::addon::set_sensitive_keys_dir({});
  mv::addon::reset_sensitive_for_tests();
}
