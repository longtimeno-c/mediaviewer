// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#include "mobile/clearout.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "addons/ai/clearout.h"
#include "core/json.h"

namespace mv::mobile::clearout {

namespace co = mv::ai::clearout;

namespace {

std::string error(std::string_view what) {
  json::writer w;
  w.begin_object().key("error").string(what).end_object();
  return w.take();
}

std::uint32_t pile_bits(const json::value* list) {
  std::uint32_t bits = 0;
  if (!list || list->k != json::kind::array) return 0;
  for (const json::value& v : list->a) {
    if (v.k != json::kind::string) continue;
    if (auto p = co::pile_from_id(v.s)) bits |= co::bit(*p);
  }
  return bits;
}

struct judged {
  std::string key;
  co::verdict v;
};

}  // namespace

std::string judge_json(std::string_view request) {
  const auto req = json::parse(request, 6);
  if (!req || req->k != json::kind::object) return error("request");
  const json::value* items = req->find("items");
  if (!items || items->k != json::kind::array) return error("items");
  co::policy pol;
  pol.now = req->integer("now").value_or(0);
  if (pol.now <= 0) return error("now");
  if (auto d = req->integer("min_age_days")) pol.min_age_days = std::max<std::int64_t>(0, *d);
  const std::uint32_t kept_piles = pile_bits(req->find("kept_piles"));
  // "assume_read": the first pass, to learn which stills are worth reading
  // for words (S7: the phone reads only the candidates).
  const bool assume_read = req->boolean("assume_read").value_or(false);

  std::vector<judged> out;
  std::uint64_t protected_count = 0, judged_count = 0;
  for (const json::value& it : items->a) {
    if (it.k != json::kind::object) continue;
    const std::string* key = it.str("key");
    if (!key || key->empty()) continue;
    ++judged_count;
    const std::string empty;
    const std::string* name = it.str("name");
    const std::string* kind = it.str("kind");
    const std::string* text = it.str("text");
    co::facts f;
    f.kind = kind && *kind == "clip" ? mv::ai::asset_kind::video : mv::ai::asset_kind::photo;
    f.name = name ? std::string_view(*name) : std::string_view(empty);
    f.bytes = std::max<std::int64_t>(0, it.integer("bytes").value_or(0));
    f.width = static_cast<std::uint32_t>(std::clamp<std::int64_t>(it.integer("w").value_or(0), 0, 1 << 20));
    f.height = static_cast<std::uint32_t>(std::clamp<std::int64_t>(it.integer("h").value_or(0), 0, 1 << 20));
    f.duration_ms = std::max<std::int64_t>(0, it.integer("ms").value_or(0));
    f.live = it.boolean("live").value_or(false);
    if (auto c = it.boolean("camera")) f.camera = *c;
    if (auto t = it.integer("taken"); t && *t > 0) f.taken_at = *t;
    f.mtime = it.integer("mtime").value_or(f.taken_at.value_or(0));
    f.rating = static_cast<int>(std::clamp<std::int64_t>(it.integer("rating").value_or(0), -1, 5));
    if (auto fl = it.integer("flags"); fl && *fl >= 0) f.photos_flags = static_cast<std::uint32_t>(*fl);
    if (auto a = it.integer("audio")) f.audio = static_cast<int>(std::clamp<std::int64_t>(*a, -1, 1));
    f.text = text ? std::string_view(*text) : std::string_view(empty);
    if (const std::string* d = it.str("decided")) {
      if (*d == "keep") f.decided |= co::kKept;
      if (*d == "keep_like") f.decided |= co::kLikeKept;
    }
    f.kept_piles = kept_piles;
    // A still nobody read for words cannot be cleared of being an identity
    // document (the desktop's rule, which has the picture tower too): not
    // suggested until its words were read.
    const bool read = it.boolean("read").value_or(false) || text;
    if (f.kind == mv::ai::asset_kind::photo && !read && !assume_read) f.decided |= co::kNotRead;
    co::verdict v = co::judge(f, pol);
    if (v.protects != 0) {
      ++protected_count;
      continue;
    }
    if (v.piles != 0) out.push_back({*key, v});
  }
  std::stable_sort(out.begin(), out.end(), [](const judged& a, const judged& b) { return a.v.score > b.v.score; });

  json::writer w;
  w.begin_object().key("items").begin_array();
  for (const judged& j : out) {
    w.begin_object().key("key").string(j.key).key("score").number(j.v.score).key("screen").string(j.v.screen);
    w.key("piles").begin_array();
    for (std::size_t p = 0; p < co::kPiles; ++p) {
      if (j.v.piles & (1u << p)) w.string(co::pile_id(static_cast<co::pile>(p)));
    }
    w.end_array().key("reasons").begin_array();
    for (unsigned b = 0; b < 64; ++b) {
      if (j.v.reasons & (1ull << b)) w.string(co::reason_id(1ull << b));
    }
    w.end_array().end_object();
  }
  w.end_array();
  w.key("protected").integer(static_cast<std::int64_t>(protected_count));
  w.key("judged").integer(static_cast<std::int64_t>(judged_count));
  w.end_object();
  return w.take();
}

}  // namespace mv::mobile::clearout
