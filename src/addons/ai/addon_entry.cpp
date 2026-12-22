// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// mv_ai's one export, mv_addon_get, and the mv.ai.1 table behind it
// (mediaviewer_ai.h). Every thunk is the ABI boundary: no exception crosses
// it (docs/design/14), a short output buffer reports the size it needs, and nothing
// here logs a path, a query or a name (rule 6).
#include <mediaviewer/mediaviewer_ai.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "addons/ai/engine.h"
#include "addons/ai/pack.h"
#include "addons/ai/platform.h"

#ifndef MV_AI_VERSION
#define MV_AI_VERSION "0.0.0-dev"
#endif

namespace {

using mv::ai::engine;
using mv::ai::rgb_frame;

// Host table 2 carries the pixels (mediaviewer_addon.h "Negotiation").
constexpr uint32_t kHostApiMin = 2;
constexpr uint32_t kHostApiMax = 2;

struct addon_state {
  mv_host_api host{};
  std::unique_ptr<mv::ai::host> h;
  std::unique_ptr<engine> eng;
  mv_ai_api api{};
};

template <typename Fn>
mv_status guard(Fn&& fn) noexcept {
  try {
    return fn();
  } catch (const std::bad_alloc&) {
    return MV_ERR_OUT_OF_MEMORY;
  } catch (...) {
    return MV_ERR_INTERNAL;
  }
}

mv_status to_mv(mv::status s) noexcept { return static_cast<mv_status>(s); }

mv_status write_out(const std::string& text, char* out, uint32_t cap, uint32_t* needed) {
  const auto need = static_cast<uint32_t>(text.size() + 1);
  if (needed) *needed = need;
  if (!out || cap < need) return MV_ERR_INVALID_ARG;
  std::memcpy(out, text.data(), text.size());
  out[text.size()] = '\0';
  return MV_OK;
}

engine& eng(void* ctx) { return *static_cast<addon_state*>(ctx)->eng; }

// A JSON answer too large for the caller's buffer is asked for again at once
// with `needed` (the chromes' buffer rule): the second call takes the text
// the first one made rather than computing it again (a large person's review
// is ~0.1 s). One per thread; `key` names the call and its arguments.
mv_status write_out_once(const std::string& key, const std::function<std::string()>& make, char* out,
                         uint32_t cap, uint32_t* needed) {
  thread_local std::string last_key, last_text;
  std::string text;
  if (!last_key.empty() && last_key == key) {
    text = std::move(last_text);
    last_key.clear();
  } else {
    text = make();
  }
  const mv_status s = write_out(text, out, cap, needed);
  if (s == MV_ERR_INVALID_ARG && !text.empty()) {
    last_key = key;
    last_text = std::move(text);
  }
  return s;
}

std::vector<std::int64_t> ids_of(const uint64_t* p, uint32_t n) {
  std::vector<std::int64_t> out;
  out.reserve(n);
  for (uint32_t i = 0; i < n; ++i) out.push_back(static_cast<std::int64_t>(p[i]));
  return out;
}
std::string str(const char* s) { return s ? std::string(s) : std::string(); }

mv_status MV_CALL t_status(void* ctx, mv_ai_status* out) {
  return guard([&] {
    if (!out) return MV_ERR_INVALID_ARG;
    // The caller's struct may be older and shorter (a host or chrome built
    // before a field was appended: assets_unavailable, 2026-09-28): fill only
    // what it declared. 0 means "as this header" (the fields up to today).
    const std::size_t want = out->struct_size == 0 ? sizeof(mv_ai_status)
                                                   : std::min<std::size_t>(out->struct_size, sizeof(mv_ai_status));
    if (want < offsetof(mv_ai_status, assets_total)) return MV_ERR_INVALID_ARG;
    mv_ai_status full{};
    eng(ctx).status(full);
    full.struct_size = static_cast<uint32_t>(want);
    std::memcpy(out, &full, want);
    return MV_OK;
  });
}
mv_status MV_CALL t_settings_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).settings_json(), out, cap, needed); });
}
mv_status MV_CALL t_set_setting(void* ctx, const char* key, const char* value) {
  return guard([&] {
    if (!key || !value) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).set_setting(key, value);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_pause(void* ctx, uint32_t paused) {
  return guard([&] {
    eng(ctx).pause(paused != 0);
    return MV_OK;
  });
}
mv_status MV_CALL t_roots_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).roots_json(), out, cap, needed); });
}
mv_status MV_CALL t_index_folder(void* ctx, const char* dir, uint32_t recursive, uint64_t* out_id) {
  return guard([&] {
    if (!dir) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).index_folder(dir, recursive != 0);
    if (!r) return to_mv(r.error());
    if (out_id) *out_id = static_cast<uint64_t>(*r);
    return MV_OK;
  });
}
mv_status MV_CALL t_root_enabled(void* ctx, uint64_t id, uint32_t enabled) {
  return guard([&] {
    auto r = eng(ctx).root_set_enabled(static_cast<std::int64_t>(id), enabled != 0);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_root_rescan(void* ctx, uint64_t id) {
  return guard([&] {
    auto r = eng(ctx).root_rescan(static_cast<std::int64_t>(id));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_root_remove(void* ctx, uint64_t id) {
  return guard([&] {
    auto r = eng(ctx).root_remove(static_cast<std::int64_t>(id));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_coverage(void* ctx, const char* dir, uint32_t* out) {
  return guard([&] {
    if (!dir || !out) return MV_ERR_INVALID_ARG;
    *out = eng(ctx).folder_coverage(dir);
    return MV_OK;
  });
}
mv_status MV_CALL t_note_folder(void* ctx, const char* dir) {
  return guard([&] {
    if (!dir) return MV_ERR_INVALID_ARG;
    eng(ctx).note_folder_opened(dir);
    return MV_OK;
  });
}
mv_status MV_CALL t_clear(void* ctx) {
  return guard([&] {
    auto r = eng(ctx).clear_index();
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_search_text(void* ctx, const char* query, const char* scope_dir, uint32_t scope,
                                uint32_t kinds, uint64_t* out_id) {
  return guard([&] {
    if (!query || !out_id) return MV_ERR_INVALID_ARG;
    *out_id = eng(ctx).search_text(query, str(scope_dir), scope, kinds);
    return MV_OK;
  });
}
mv_status MV_CALL t_search_similar(void* ctx, const char* path, int64_t pts_ms, const char* scope_dir,
                                   uint32_t scope, uint32_t kinds, uint64_t* out_id) {
  return guard([&] {
    if (!path || !out_id) return MV_ERR_INVALID_ARG;
    *out_id = eng(ctx).search_similar(path, pts_ms, str(scope_dir), scope, kinds);
    return MV_OK;
  });
}
mv_status MV_CALL t_result_count(void* ctx, uint64_t id, uint32_t* out) {
  return guard([&] {
    if (!out) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).result_count(id);
    if (!r) return to_mv(r.error());
    *out = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_result_at(void* ctx, uint64_t id, uint32_t index, mv_ai_result* out) {
  return guard([&] {
    if (!out) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).result_at(id, index);
    if (!r) return to_mv(r.error());
    *out = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_result_path(void* ctx, uint64_t id, uint32_t index, char* out, uint32_t cap) {
  return guard([&] {
    auto r = eng(ctx).result_path(id, index);
    return r ? write_out(*r, out, cap, nullptr) : to_mv(r.error());
  });
}
mv_status MV_CALL t_result_thumb(void* ctx, uint64_t id, uint32_t index, char* out, uint32_t cap) {
  return guard([&] {
    auto r = eng(ctx).result_thumb(id, index);
    return r ? write_out(*r, out, cap, nullptr) : to_mv(r.error());
  });
}
mv_status MV_CALL t_clip_matches(void* ctx, uint64_t id, const char* path, int64_t* out_ms,
                                 float* out_scores, uint32_t cap, uint32_t* out_count) {
  return guard([&] {
    if (!path || !out_count) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).clip_matches(id, path);
    if (!r) return to_mv(r.error());
    *out_count = static_cast<uint32_t>(r->size());
    if (!out_ms) return MV_OK;
    if (cap < r->size()) return MV_ERR_INVALID_ARG;
    for (std::size_t i = 0; i < r->size(); ++i) {
      out_ms[i] = (*r)[i].first;
      if (out_scores) out_scores[i] = (*r)[i].second;
    }
    return MV_OK;
  });
}
mv_status MV_CALL t_search_release(void* ctx, uint64_t id) {
  return guard([&] {
    eng(ctx).search_release(id);
    return MV_OK;
  });
}
mv_status MV_CALL t_faces_enable(void* ctx, uint32_t enable) {
  return guard([&] {
    auto r = eng(ctx).faces_enable(enable != 0);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_people_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).people_json(), out, cap, needed); });
}
mv_status MV_CALL t_clearout_json(void* ctx, const char* request, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    if (!request) return MV_ERR_INVALID_ARG;
    // A short buffer's retry takes the answer made for it: a decision is never made twice.
    return write_out_once(std::string("clearout\x1f") + request, [&] { return eng(ctx).clearout_json(request); }, out,
                          cap, needed);
  });
}
mv_status MV_CALL t_people_in_json(void* ctx, const char* scope_dir, uint32_t scope, char* out, uint32_t cap,
                                   uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).people_json(str(scope_dir), scope), out, cap, needed); });
}
mv_status MV_CALL t_person_faces_json(void* ctx, uint64_t person, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    return write_out(eng(ctx).person_faces_json(static_cast<std::int64_t>(person)), out, cap, needed);
  });
}
mv_status MV_CALL t_assets_of_size_json(void* ctx, uint64_t size, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&]() -> mv_status {
    auto r = eng(ctx).assets_of_size_json(size);
    if (!r) return static_cast<mv_status>(r.error());
    return write_out(*r, out, cap, needed);
  });
}
mv_status MV_CALL t_album_suggestions_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&]() -> mv_status {
    auto r = eng(ctx).album_suggestions_json();
    if (!r) return static_cast<mv_status>(r.error());
    return write_out(*r, out, cap, needed);
  });
}
mv_status MV_CALL t_person_rename(void* ctx, uint64_t person, const char* name) {
  return guard([&] {
    if (!name) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).person_rename(static_cast<std::int64_t>(person), name);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_person_merge(void* ctx, uint64_t into, uint64_t from) {
  return guard([&] {
    auto r = eng(ctx).person_merge(static_cast<std::int64_t>(into), static_cast<std::int64_t>(from));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_face_reject(void* ctx, uint64_t face) {
  return guard([&] {
    auto r = eng(ctx).face_reject(static_cast<std::int64_t>(face));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_face_split(void* ctx, const uint64_t* faces, uint32_t count, uint64_t* out_person) {
  return guard([&] {
    if (!faces || count == 0) return MV_ERR_INVALID_ARG;
    std::vector<std::int64_t> ids(faces, faces + count);
    auto r = eng(ctx).face_split(ids);
    if (!r) return to_mv(r.error());
    if (out_person) *out_person = static_cast<uint64_t>(*r);
    return MV_OK;
  });
}
mv_status MV_CALL t_person_refine(void* ctx, uint64_t person, uint32_t* out_removed) {
  return guard([&] {
    auto r = eng(ctx).person_refine(static_cast<std::int64_t>(person));
    if (!r) return to_mv(r.error());
    if (out_removed) *out_removed = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_people_dedupe(void* ctx, uint32_t* out_merged, uint32_t* out_moved) {
  return guard([&] {
    auto r = eng(ctx).people_dedupe();
    if (!r) return to_mv(r.error());
    if (out_merged) *out_merged = r->merged;
    if (out_moved) *out_moved = r->moved;
    return MV_OK;
  });
}
mv_status MV_CALL t_faces_assign(void* ctx, const uint64_t* faces, uint32_t count, uint64_t person,
                                 uint32_t flags) {
  return guard([&] {
    if (!faces || count == 0) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).faces_assign(ids_of(faces, count), static_cast<std::int64_t>(person),
                                   (flags & MV_AI_ASSIGN_PIN) != 0, (flags & MV_AI_ASSIGN_UNDO) != 0);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_faces_pin(void* ctx, const uint64_t* faces, uint32_t count, uint32_t pinned) {
  return guard([&] {
    if (!faces || count == 0) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).faces_pin(ids_of(faces, count), pinned != 0);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_faces_reject_json(void* ctx, const uint64_t* faces, uint32_t count, char* out, uint32_t cap,
                                      uint32_t* needed) {
  return guard([&] {
    if (!faces || count == 0) return MV_ERR_INVALID_ARG;
    // A write: done once, its answer kept for the retry with a larger buffer.
    std::string key = "reject";
    for (uint32_t i = 0; i < count; ++i) key += ":" + std::to_string(faces[i]);
    mv_status failed = MV_OK;
    const mv_status s = write_out_once(key, [&] {
      auto r = eng(ctx).faces_reject_json(ids_of(faces, count));
      if (!r) {
        failed = to_mv(r.error());
        return std::string();
      }
      return std::move(r.value());
    }, out, cap, needed);
    return failed != MV_OK ? failed : s;
  });
}
mv_status MV_CALL t_person_rename_cover(void* ctx, uint64_t person, const char* name, uint64_t cover) {
  return guard([&] {
    if (!name) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).person_rename(static_cast<std::int64_t>(person), name, static_cast<std::int64_t>(cover));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_person_merge_covers(void* ctx, uint64_t into, uint64_t from, uint64_t cover_into,
                                        uint64_t cover_from, uint64_t* out_undo) {
  return guard([&] {
    auto r = eng(ctx).person_merge(static_cast<std::int64_t>(into), static_cast<std::int64_t>(from),
                                   static_cast<std::int64_t>(cover_into), static_cast<std::int64_t>(cover_from));
    if (!r) return to_mv(r.error());
    if (out_undo) *out_undo = static_cast<uint64_t>(*r);
    return MV_OK;
  });
}
mv_status MV_CALL t_person_merge_undo(void* ctx, uint64_t token) {
  return guard([&] {
    auto r = eng(ctx).person_merge_undo(static_cast<std::int64_t>(token));
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_person_review_json(void* ctx, uint64_t person, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    return write_out_once("review:" + std::to_string(person),
                          [&] { return eng(ctx).person_review_json(static_cast<std::int64_t>(person)); }, out, cap,
                          needed);
  });
}
mv_status MV_CALL t_unknown_faces_json(void* ctx, uint32_t offset, uint32_t limit, char* out, uint32_t cap,
                                       uint32_t* needed) {
  return guard([&] {
    return write_out_once("unknown:" + std::to_string(offset) + ":" + std::to_string(limit),
                          [&] { return eng(ctx).unknown_faces_json(offset, limit); }, out, cap, needed);
  });
}
mv_status MV_CALL t_person_suggest_json(void* ctx, uint64_t person, uint32_t limit, char* out, uint32_t cap,
                                        uint32_t* needed) {
  return guard([&] {
    return write_out_once("suggest:" + std::to_string(person) + ":" + std::to_string(limit),
                          [&] { return eng(ctx).person_suggest_json(static_cast<std::int64_t>(person), limit); },
                          out, cap, needed);
  });
}
mv_status MV_CALL t_person_refine_json(void* ctx, uint64_t person, uint32_t flags, char* out, uint32_t cap,
                                       uint32_t* needed) {
  return guard([&] {
    const bool dry = (flags & MV_AI_DRY_RUN) != 0;
    mv_status failed = MV_OK;
    const mv_status s = write_out_once(
        std::string(dry ? "refine-look:" : "refine:") + std::to_string(person),
        [&] {
          auto r = eng(ctx).person_refine_json(static_cast<std::int64_t>(person), dry);
          if (!r) {
            failed = to_mv(r.error());
            return std::string();
          }
          return std::move(r.value());
        },
        out, cap, needed);
    return failed != MV_OK ? failed : s;
  });
}
mv_status MV_CALL t_people_dedupe_json(void* ctx, uint32_t flags, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    const bool dry = (flags & MV_AI_DRY_RUN) != 0;
    mv_status failed = MV_OK;
    const mv_status s = write_out_once(
        dry ? "dedupe-look" : "dedupe",
        [&] {
          auto r = eng(ctx).people_dedupe_json(dry);
          if (!r) {
            failed = to_mv(r.error());
            return std::string();
          }
          return std::move(r.value());
        },
        out, cap, needed);
    return failed != MV_OK ? failed : s;
  });
}
mv_status MV_CALL t_people_reanalyse(void* ctx) {
  return guard([&] {
    auto r = eng(ctx).people_reanalyse();
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_each_sensitive(void* ctx, mv_addon_path_fn visit, void* user, uint64_t* out_generation) {
  return guard([&] {
    if (!visit) return MV_ERR_INVALID_ARG;
    std::uint64_t gen = 0;
    const std::vector<std::string> paths = eng(ctx).sensitive_paths(&gen);
    if (out_generation) *out_generation = gen;
    for (const std::string& p : paths) {
      if (visit(user, p.c_str()) == 0) return MV_ERR_CANCELLED;
    }
    return MV_OK;
  });
}
uint64_t MV_CALL t_sensitive_generation(void* ctx) { return eng(ctx).sensitive_generation(); }
mv_status MV_CALL t_each_location(void* ctx, mv_addon_location_fn visit, void* user) {
  return guard([&] {
    if (!visit) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).each_location([&](const mv::ai::index_db::located& l) {
      mv_addon_location_entry e{};
      e.path_utf8 = l.path.c_str();
      e.location.has = MV_ADDON_LOCATION_HAS;
      e.location.lat = l.lat;
      e.location.lon = l.lon;
      if (visit(user, &e) == 0) return false;
      // #606: a clip's route, point by point under the same path, after its
      // own row (mediaviewer_addon.h MV_ADDON_LOCATION_ROUTE_POINT).
      for (const mv::ai::track_point& p : l.track) {
        e.location.has = MV_ADDON_LOCATION_HAS | MV_ADDON_LOCATION_ROUTE_POINT;
        e.location.lat = p.lat;
        e.location.lon = p.lon;
        if (visit(user, &e) == 0) return false;
      }
      return true;
    });
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_search_person(void* ctx, uint64_t person, const char* scope_dir, uint32_t scope,
                                  uint64_t* out_id) {
  return guard([&] {
    if (!out_id) return MV_ERR_INVALID_ARG;
    *out_id = eng(ctx).search_person(static_cast<std::int64_t>(person), str(scope_dir), scope);
    return MV_OK;
  });
}
mv_status MV_CALL t_search_this_person(void* ctx, const char* path, int64_t pts_ms, uint64_t* out_id) {
  return guard([&] {
    if (!path || !out_id) return MV_ERR_INVALID_ARG;
    *out_id = eng(ctx).search_this_person(path, pts_ms);
    return MV_OK;
  });
}

mv_status MV_CALL t_face_thumb(void* ctx, uint64_t face, char* out, uint32_t cap) {
  return guard([&] {
    auto r = eng(ctx).face_thumb(static_cast<std::int64_t>(face));
    return r ? write_out(*r, out, cap, nullptr) : to_mv(r.error());
  });
}

mv_status MV_CALL t_root_media(void* ctx, uint64_t root, uint32_t media) {
  return guard([&] {
    auto r = eng(ctx).root_set_media(static_cast<std::int64_t>(root), media);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_eyes_json(void* ctx, const char* path, const char* candidates, char* out, uint32_t cap,
                              uint32_t* needed) {
  return guard([&] {
    if (!path) return MV_ERR_INVALID_ARG;
    std::vector<std::string> list;
    std::string cur;
    for (const char* p = candidates ? candidates : ""; *p; ++p) {
      if (*p == '\n') {
        if (!cur.empty()) list.push_back(std::move(cur));
        cur.clear();
      } else {
        cur.push_back(*p);
      }
    }
    if (!cur.empty()) list.push_back(std::move(cur));
    auto r = eng(ctx).eyes_json(path, list);
    if (!r) return to_mv(r.error());
    return write_out(*r, out, cap, needed);
  });
}
// docs/plans/edit-refresh.md S10: Restore faces' landmarks and its identity guard.
mv_status MV_CALL t_faces_json(void* ctx, const uint8_t* rgb, uint32_t width, uint32_t height, uint32_t stride,
                               const uint8_t* other, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    if (!rgb || width == 0 || height == 0 || width > 16384 || height > 16384 ||
        std::uint64_t{width} * height > 100'000'000ull || stride < width * 3) {
      return MV_ERR_INVALID_ARG;
    }
    auto frame_of = [&](const uint8_t* src) {
      rgb_frame f;
      f.width = width;
      f.height = height;
      f.rgb.resize(std::size_t{width} * height * 3);
      for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(f.rgb.data() + std::size_t{y} * width * 3, src + std::size_t{y} * stride, std::size_t{width} * 3);
      }
      return f;
    };
    const rgb_frame img = frame_of(rgb);
    rgb_frame changed;
    if (other) changed = frame_of(other);
    auto r = eng(ctx).faces_json(img, other ? &changed : nullptr);
    if (!r) return to_mv(r.error());
    return write_out(*r, out, cap, needed);
  });
}
mv_status MV_CALL t_root_documents(void* ctx, uint64_t root, uint32_t docs) {
  return guard([&] {
    auto r = eng(ctx).root_set_documents(static_cast<std::int64_t>(root), docs);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_result_snippet(void* ctx, uint64_t id, uint32_t index, char* out, uint32_t cap) {
  return guard([&] {
    auto r = eng(ctx).result_snippet(id, index);
    return r ? write_out(*r, out, cap, nullptr) : to_mv(r.error());
  });
}
mv_status MV_CALL t_result_duration(void* ctx, uint64_t id, uint32_t index, int64_t* out) {
  return guard([&] {
    if (!out) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).result_duration(id, index);
    if (!r) return to_mv(r.error());
    *out = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_suggest_json(void* ctx, const char* query, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    if (!query) return MV_ERR_INVALID_ARG;
    return write_out(eng(ctx).suggest_json(query), out, cap, needed);
  });
}

static_assert(static_cast<uint32_t>(mv::ai::photos_access::unsupported) == MV_AI_PHOTOS_UNSUPPORTED);
static_assert(static_cast<uint32_t>(mv::ai::photos_access::not_determined) == MV_AI_PHOTOS_NOT_DETERMINED);
static_assert(static_cast<uint32_t>(mv::ai::photos_access::denied) == MV_AI_PHOTOS_DENIED);
static_assert(static_cast<uint32_t>(mv::ai::photos_access::restricted) == MV_AI_PHOTOS_RESTRICTED);
static_assert(static_cast<uint32_t>(mv::ai::photos_access::limited) == MV_AI_PHOTOS_LIMITED);
static_assert(static_cast<uint32_t>(mv::ai::photos_access::full) == MV_AI_PHOTOS_FULL);

mv_status MV_CALL t_index_photos(void* ctx, uint64_t* out_root) {
  return guard([&] {
    if (!out_root) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).index_photos_library();
    if (!r) return to_mv(r.error());
    *out_root = static_cast<uint64_t>(*r);
    return MV_OK;
  });
}
mv_status MV_CALL t_photos_access(void* ctx, uint32_t* out) {
  return guard([&] {
    if (!out) return MV_ERR_INVALID_ARG;
    *out = static_cast<uint32_t>(eng(ctx).photos_library_access());
    return MV_OK;
  });
}
mv_status MV_CALL t_phone_publish(void* ctx, const char* destination) {
  return guard([&] {
    if (!destination) return MV_ERR_INVALID_ARG;
    const auto r = eng(ctx).phone_publish(destination);
    return r ? MV_OK : to_mv(r.error());
  });
}
mv_status MV_CALL t_phone_cancel(void* ctx) {
  return guard([&] {
    eng(ctx).phone_cancel();
    return MV_OK;
  });
}
mv_status MV_CALL t_phone_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).phone_json(), out, cap, needed); });
}
mv_status MV_CALL t_export_index(void* ctx, const char* dest, const uint64_t* roots, uint32_t count,
                                 uint32_t flags, uint64_t* out_job) {
  return guard([&] {
    if (!dest || (count > 0 && !roots)) return MV_ERR_INVALID_ARG;
    std::vector<std::int64_t> ids;
    for (uint32_t i = 0; i < count; ++i) ids.push_back(static_cast<std::int64_t>(roots[i]));
    auto r = eng(ctx).export_index(dest, std::move(ids), flags);
    if (!r) return to_mv(r.error());
    if (out_job) *out_job = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_inspect_export(void* ctx, const char* file, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    if (!file) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).inspect_export(file);
    return r ? write_out(*r, out, cap, needed) : to_mv(r.error());
  });
}
mv_status MV_CALL t_import_index(void* ctx, const char* file, const char* map_json, uint32_t flags,
                                 uint64_t* out_job) {
  return guard([&] {
    if (!file || !map_json) return MV_ERR_INVALID_ARG;
    auto r = eng(ctx).import_index(file, map_json, flags);
    if (!r) return to_mv(r.error());
    if (out_job) *out_job = *r;
    return MV_OK;
  });
}
mv_status MV_CALL t_transfer_json(void* ctx, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] { return write_out(eng(ctx).transfer_json(), out, cap, needed); });
}
mv_status MV_CALL t_transfer_cancel(void* ctx) {
  return guard([&] {
    eng(ctx).transfer_cancel();
    return MV_OK;
  });
}

void MV_CALL shutdown(void* addon) {
  try {
    std::unique_ptr<addon_state> state(static_cast<addon_state*>(addon));
    if (state && state->eng) state->eng->stop();
  } catch (...) {
  }
}

// ---- timeline, on this day, trips (#814, #815) ---------------------------------------
// The answer is computed once: a buffer retry takes the text the first call made.
mv_status json_answer(const std::string& key, const std::function<mv::result<std::string>()>& make, char* out,
                      uint32_t cap, uint32_t* needed) {
  mv_status bad = MV_OK;
  const mv_status s = write_out_once(key, [&] {
    auto r = make();
    if (!r) {
      bad = to_mv(r.error());
      return std::string();
    }
    return std::move(*r);
  }, out, cap, needed);
  return bad != MV_OK ? bad : s;
}
mv_status MV_CALL t_timeline_json(void* ctx, const char* scope_dir, uint32_t scope, uint32_t kinds, char* out,
                                  uint32_t cap, uint32_t* needed) {
  return guard([&] {
    const std::string key = "timeline:" + std::to_string(scope) + ":" + std::to_string(kinds) + ":" + str(scope_dir);
    return json_answer(key, [&] { return eng(ctx).timeline_json(str(scope_dir), scope, kinds); }, out, cap, needed);
  });
}
mv_status MV_CALL t_timeline_items_json(void* ctx, const char* ranges, const char* scope_dir, uint32_t scope,
                                        uint32_t kinds, char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    if (!ranges) return MV_ERR_INVALID_ARG;
    const std::string key = "timeline_items:" + std::string(ranges) + ":" + std::to_string(scope) + ":" +
                            std::to_string(kinds) + ":" + str(scope_dir);
    return json_answer(key, [&] { return eng(ctx).timeline_items_json(ranges, str(scope_dir), scope, kinds); }, out,
                       cap, needed);
  });
}
mv_status MV_CALL t_moments_json(void* ctx, int32_t today, const char* scope_dir, uint32_t scope, uint32_t kinds,
                                 char* out, uint32_t cap, uint32_t* needed) {
  return guard([&] {
    const std::string key = "moments:" + std::to_string(today) + ":" + std::to_string(scope) + ":" +
                            std::to_string(kinds) + ":" + str(scope_dir);
    return json_answer(key, [&] { return eng(ctx).moments_json(today, str(scope_dir), scope, kinds); }, out, cap,
                       needed);
  });
}
mv_status MV_CALL t_asset_thumb(void* ctx, int64_t asset, char* out, uint32_t cap) {
  return guard([&] {
    auto r = eng(ctx).asset_thumb(asset);
    return r ? write_out(*r, out, cap, nullptr) : to_mv(r.error());
  });
}

const void* MV_CALL query(void* addon, const char* interface_id) {
  if (!addon || !interface_id) return nullptr;
  if (std::strcmp(interface_id, MV_AI_INTERFACE) != 0) return nullptr;
  return &static_cast<addon_state*>(addon)->api;
}

mv_status make(uint32_t host_api, const mv_host_api* host, mv_addon_api* out, bool read_only) {
  return guard([&] {
    if (!host || !out) return MV_ERR_INVALID_ARG;
    // Outside the range: the host says "Local search needs an update".
    if (host_api < kHostApiMin || host_api > kHostApiMax || host->host_api < kHostApiMin) {
      return MV_ERR_UNSUPPORTED_FORMAT;
    }
    // Every row up to read_cues is required; a row appended after it (#398's
    // locations_of_index, which the pack serves rather than calls) may be
    // missing from an older host's table and stays NULL in the copy.
    constexpr std::size_t kNeeded = offsetof(mv_host_api, read_cues) + sizeof(host->read_cues);
    if (host->struct_size < kNeeded) return MV_ERR_UNSUPPORTED_FORMAT;
    auto state = std::make_unique<addon_state>();
    std::memcpy(&state->host, host, std::min<std::size_t>(host->struct_size, sizeof(mv_host_api)));
    state->host.struct_size = static_cast<uint32_t>(std::min<std::size_t>(host->struct_size, sizeof(mv_host_api)));
    state->h = std::make_unique<mv::ai::host>(&state->host);
    auto data = state->h->data_dir();
    if (!data) return to_mv(data.error());
    bool defer_models = false;
    const std::size_t held = offsetof(mv_host_api, ai_models_held) + sizeof(host->ai_models_held);
    if (!read_only && host->struct_size >= held && host->ai_models_held) {
      defer_models = host->ai_models_held(host->host) != 0;
    }
    state->eng = std::make_unique<engine>(
        &state->host, mv::ai::pack_deps(*state->h, mv::ai::platform::self_dir(), *data),
        // Issue #299: an index left unfinished waits for Resume (both hosts' launch
        // notice and the folder rows' Resume ask for it). defer_models: Settings
        // without opening the towers (issue #292, 2026-11-14).
        mv::ai::engine_options{
            .read_only = read_only, .hold_unfinished = true, .defer_models = defer_models});
    if (auto started = state->eng->start(); !started) return to_mv(started.error());

    mv_ai_api& a = state->api;
    a.struct_size = sizeof(mv_ai_api);
    a.ctx = state.get();
    a.status = &t_status;
    a.settings_json = &t_settings_json;
    a.set_setting = &t_set_setting;
    a.pause = &t_pause;
    a.roots_json = &t_roots_json;
    a.index_folder = &t_index_folder;
    a.root_set_enabled = &t_root_enabled;
    a.root_rescan = &t_root_rescan;
    a.root_remove = &t_root_remove;
    a.folder_coverage = &t_coverage;
    a.note_folder_opened = &t_note_folder;
    a.clear_index = &t_clear;
    a.search_text = &t_search_text;
    a.search_similar = &t_search_similar;
    a.result_count = &t_result_count;
    a.result_at = &t_result_at;
    a.result_path = &t_result_path;
    a.result_thumb = &t_result_thumb;
    a.clip_matches = &t_clip_matches;
    a.search_release = &t_search_release;
    a.faces_enable = &t_faces_enable;
    a.people_json = &t_people_json;
    a.person_faces_json = &t_person_faces_json;
    a.person_rename = &t_person_rename;
    a.person_merge = &t_person_merge;
    a.face_reject = &t_face_reject;
    a.face_split = &t_face_split;
    a.search_person = &t_search_person;
    a.search_this_person = &t_search_this_person;
    a.face_thumb = &t_face_thumb;
    a.root_set_media = &t_root_media;
    a.result_snippet = &t_result_snippet;
    a.suggest_json = &t_suggest_json;
    a.person_refine = &t_person_refine;
    a.result_duration = &t_result_duration;
    a.export_index = &t_export_index;
    a.phone_publish = &t_phone_publish;
    a.phone_cancel = &t_phone_cancel;
    a.phone_json = &t_phone_json;
    // phone_link / phone_link_json stay null: setting a phone up is the app's
    // since 2026-11-12 (docs/plans/phone-in-the-app.md).
    a.inspect_export = &t_inspect_export;
    a.import_index = &t_import_index;
    a.transfer_json = &t_transfer_json;
    a.transfer_cancel = &t_transfer_cancel;
    a.index_photos_library = &t_index_photos;
    a.photos_access = &t_photos_access;
    a.people_in_json = &t_people_in_json;
    a.people_dedupe = &t_people_dedupe;
    a.assets_of_size_json = &t_assets_of_size_json;  // albums
    a.album_suggestions_json = &t_album_suggestions_json;  // suggested albums

    a.people_reanalyse = &t_people_reanalyse;
    a.each_location = &t_each_location;
    a.root_set_documents = &t_root_documents;  // #354
    a.eyes_json = &t_eyes_json;                // edit-adjust slice 6
    a.faces_assign = &t_faces_assign;          // 2026-11-02, correcting people
    a.faces_pin = &t_faces_pin;
    a.faces_reject_json = &t_faces_reject_json;
    a.person_rename_cover = &t_person_rename_cover;
    a.person_merge_covers = &t_person_merge_covers;
    a.person_merge_undo = &t_person_merge_undo;
    a.person_review_json = &t_person_review_json;
    a.unknown_faces_json = &t_unknown_faces_json;
    a.person_suggest_json = &t_person_suggest_json;
    a.person_refine_json = &t_person_refine_json;  // 2026-11-02, in detail
    a.people_dedupe_json = &t_people_dedupe_json;
    a.faces_json = &t_faces_json;              // edit-refresh S10
    a.timeline_json = &t_timeline_json;          // #814
    a.timeline_items_json = &t_timeline_items_json;
    a.moments_json = &t_moments_json;            // #815
    a.asset_thumb = &t_asset_thumb;
    a.each_sensitive = &t_each_sensitive;      // #833
    a.sensitive_generation = &t_sensitive_generation;
    a.clearout_json = &t_clearout_json;        // #832 Clear-out

    *out = mv_addon_api{};
    out->struct_size = sizeof(mv_addon_api);
    out->id = "ai";
    out->version = MV_AI_VERSION;
    out->addon = state.release();
    out->shutdown = &shutdown;
    out->query = &query;
    return MV_OK;
  });
}

}  // namespace

extern "C" MV_ADDON_EXPORT mv_status MV_CALL mv_addon_get(uint32_t host_api, const mv_host_api* host,
                                                          mv_addon_api* out) {
  return make(host_api, host, out, false);
}

// The search agent's door (docs/design/23): the same engine, read-only. A pack
// without this export predates the reader, and the agent says "Local search
// needs an update" rather than loading it through mv_addon_get, which would
// start a second indexer on the app's files.
extern "C" MV_ADDON_EXPORT mv_status MV_CALL mv_ai_reader_get(uint32_t host_api, const mv_host_api* host,
                                                              mv_addon_api* out) {
  return make(host_api, host, out, true);
}
