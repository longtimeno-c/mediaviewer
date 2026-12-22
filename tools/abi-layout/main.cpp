// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// abi-layout: the native layout of the structs the C# chrome mirrors by hand,
// as this compiler lays them out. The ABI smoke test
// (src.managed/MediaViewer.AbiSmokeTest) reads this and compares every field's
// offset and size with the C# struct, both ways, so a mirror that drifts from
// mediaviewer_ai.h fails CI instead of the app.
//
//   mv_abi_layout            one line per struct ("mv_ai_status 1640") and per
//                            field ("mv_ai_status.struct_size 0 4")
//
// Exits 1 when a struct's listed fields do not reach its sizeof: a field
// appended to the header but not listed here.

#include <cstddef>
#include <cstdio>

#include "mediaviewer/mediaviewer_ai.h"

namespace {

int g_failures = 0;
std::size_t g_end = 0;  // end of the furthest field listed for the current struct

void begin(const char* s, std::size_t size) {
  std::printf("%s %zu\n", s, size);
  g_end = 0;
}

void field(const char* s, const char* f, std::size_t offset, std::size_t size) {
  std::printf("%s.%s %zu %zu\n", s, f, offset, size);
  if (offset + size > g_end) g_end = offset + size;
}

void end(const char* s, std::size_t size, std::size_t align) {
  const std::size_t padded = (g_end + align - 1) / align * align;
  if (padded != size) {
    std::fprintf(stderr, "%s: listed fields end at %zu, sizeof is %zu: list the new field\n", s, g_end, size);
    ++g_failures;
  }
}

}  // namespace

#define MV_BEGIN(S) begin(#S, sizeof(S))
#define MV_FIELD(S, F) field(#S, #F, offsetof(S, F), sizeof(static_cast<S*>(nullptr)->F))
#define MV_END(S) end(#S, sizeof(S), alignof(S))

int main() {
  MV_BEGIN(mv_ai_status);
  MV_FIELD(mv_ai_status, struct_size);
  MV_FIELD(mv_ai_status, state);
  MV_FIELD(mv_ai_status, yield_reason);
  MV_FIELD(mv_ai_status, backend);
  MV_FIELD(mv_ai_status, provider_fault);
  MV_FIELD(mv_ai_status, quality);
  MV_FIELD(mv_ai_status, assets_total);
  MV_FIELD(mv_ai_status, assets_done);
  MV_FIELD(mv_ai_status, assets_failed);
  MV_FIELD(mv_ai_status, frames_indexed);
  MV_FIELD(mv_ai_status, assets_per_second);
  MV_FIELD(mv_ai_status, frames_per_second);
  MV_FIELD(mv_ai_status, eta_low_seconds);
  MV_FIELD(mv_ai_status, eta_high_seconds);
  MV_FIELD(mv_ai_status, index_bytes);
  MV_FIELD(mv_ai_status, migrate_total);
  MV_FIELD(mv_ai_status, migrate_done);
  MV_FIELD(mv_ai_status, faces_total);
  MV_FIELD(mv_ai_status, people);
  MV_FIELD(mv_ai_status, flags);
  MV_FIELD(mv_ai_status, active_root_utf8);
  MV_FIELD(mv_ai_status, model_utf8);
  MV_FIELD(mv_ai_status, sound_total);
  MV_FIELD(mv_ai_status, sound_done);
  MV_FIELD(mv_ai_status, speech_total);
  MV_FIELD(mv_ai_status, speech_done);
  MV_FIELD(mv_ai_status, assets_unavailable);
  MV_FIELD(mv_ai_status, people_scan_total);
  MV_FIELD(mv_ai_status, people_scan_done);
  MV_FIELD(mv_ai_status, people_model_utf8);
  MV_FIELD(mv_ai_status, icloud_videos_left);
  MV_FIELD(mv_ai_status, icloud_videos_fetched);
  MV_FIELD(mv_ai_status, icloud_fetch);
  MV_FIELD(mv_ai_status, icloud_fetch_progress);
  MV_FIELD(mv_ai_status, provider_detail_utf8);
  MV_FIELD(mv_ai_status, cloud_files_left);
  MV_FIELD(mv_ai_status, cloud_files_fetched);
  MV_FIELD(mv_ai_status, cloud_fetch);
  MV_FIELD(mv_ai_status, cloud_fetch_progress);
  MV_FIELD(mv_ai_status, cues_total);
  MV_FIELD(mv_ai_status, cues_done);
  MV_FIELD(mv_ai_status, text_total);
  MV_FIELD(mv_ai_status, text_done);
  MV_FIELD(mv_ai_status, docs_total);
  MV_FIELD(mv_ai_status, docs_done);
  MV_FIELD(mv_ai_status, docs_locked);
  MV_FIELD(mv_ai_status, docs_failed);
  MV_FIELD(mv_ai_status, pages_total);
  MV_FIELD(mv_ai_status, pages_done);
  MV_FIELD(mv_ai_status, meaning_total);
  MV_FIELD(mv_ai_status, meaning_done);
  MV_FIELD(mv_ai_status, scans_total);
  MV_FIELD(mv_ai_status, scans_done);
  MV_FIELD(mv_ai_status, tier_utf8);
  MV_FIELD(mv_ai_status, fetch_state);
  MV_FIELD(mv_ai_status, fetch_files_done);
  MV_FIELD(mv_ai_status, fetch_files_total);
  MV_FIELD(mv_ai_status, fetch_retry_seconds);
  MV_FIELD(mv_ai_status, fetch_done_bytes);
  MV_FIELD(mv_ai_status, fetch_total_bytes);
  MV_END(mv_ai_status);

  MV_BEGIN(mv_ai_result);
  MV_FIELD(mv_ai_result, asset_id);
  MV_FIELD(mv_ai_result, pts_ms);
  MV_FIELD(mv_ai_result, score);
  MV_FIELD(mv_ai_result, kind);
  MV_FIELD(mv_ai_result, more_in_clip);
  MV_FIELD(mv_ai_result, match);
  MV_END(mv_ai_result);

  // The function table: one C# entry missing or out of order calls the wrong
  // function for every entry after it.
  MV_BEGIN(mv_ai_api);
  MV_FIELD(mv_ai_api, struct_size);
  MV_FIELD(mv_ai_api, reserved);
  MV_FIELD(mv_ai_api, ctx);
  MV_FIELD(mv_ai_api, status);
  MV_FIELD(mv_ai_api, settings_json);
  MV_FIELD(mv_ai_api, set_setting);
  MV_FIELD(mv_ai_api, pause);
  MV_FIELD(mv_ai_api, roots_json);
  MV_FIELD(mv_ai_api, index_folder);
  MV_FIELD(mv_ai_api, root_set_enabled);
  MV_FIELD(mv_ai_api, root_rescan);
  MV_FIELD(mv_ai_api, root_remove);
  MV_FIELD(mv_ai_api, folder_coverage);
  MV_FIELD(mv_ai_api, note_folder_opened);
  MV_FIELD(mv_ai_api, clear_index);
  MV_FIELD(mv_ai_api, search_text);
  MV_FIELD(mv_ai_api, search_similar);
  MV_FIELD(mv_ai_api, result_count);
  MV_FIELD(mv_ai_api, result_at);
  MV_FIELD(mv_ai_api, result_path);
  MV_FIELD(mv_ai_api, result_thumb);
  MV_FIELD(mv_ai_api, clip_matches);
  MV_FIELD(mv_ai_api, search_release);
  MV_FIELD(mv_ai_api, faces_enable);
  MV_FIELD(mv_ai_api, people_json);
  MV_FIELD(mv_ai_api, person_faces_json);
  MV_FIELD(mv_ai_api, person_rename);
  MV_FIELD(mv_ai_api, person_merge);
  MV_FIELD(mv_ai_api, face_reject);
  MV_FIELD(mv_ai_api, face_split);
  MV_FIELD(mv_ai_api, search_person);
  MV_FIELD(mv_ai_api, search_this_person);
  MV_FIELD(mv_ai_api, face_thumb);
  MV_FIELD(mv_ai_api, root_set_media);
  MV_FIELD(mv_ai_api, result_snippet);
  MV_FIELD(mv_ai_api, suggest_json);
  MV_FIELD(mv_ai_api, person_refine);
  MV_FIELD(mv_ai_api, result_duration);
  MV_FIELD(mv_ai_api, export_index);
  MV_FIELD(mv_ai_api, inspect_export);
  MV_FIELD(mv_ai_api, import_index);
  MV_FIELD(mv_ai_api, transfer_json);
  MV_FIELD(mv_ai_api, transfer_cancel);
  MV_FIELD(mv_ai_api, index_photos_library);
  MV_FIELD(mv_ai_api, photos_access);
  MV_FIELD(mv_ai_api, people_in_json);
  MV_FIELD(mv_ai_api, people_dedupe);
  MV_FIELD(mv_ai_api, people_reanalyse);
  MV_FIELD(mv_ai_api, each_location);
  MV_FIELD(mv_ai_api, root_set_documents);
  MV_FIELD(mv_ai_api, eyes_json);
  MV_FIELD(mv_ai_api, faces_assign);
  MV_FIELD(mv_ai_api, faces_pin);
  MV_FIELD(mv_ai_api, faces_reject_json);
  MV_FIELD(mv_ai_api, person_rename_cover);
  MV_FIELD(mv_ai_api, person_merge_covers);
  MV_FIELD(mv_ai_api, person_merge_undo);
  MV_FIELD(mv_ai_api, person_review_json);
  MV_FIELD(mv_ai_api, unknown_faces_json);
  MV_FIELD(mv_ai_api, person_suggest_json);
  MV_FIELD(mv_ai_api, person_refine_json);
  MV_FIELD(mv_ai_api, people_dedupe_json);
  MV_FIELD(mv_ai_api, faces_json);
  MV_FIELD(mv_ai_api, phone_publish);
  MV_FIELD(mv_ai_api, phone_cancel);
  MV_FIELD(mv_ai_api, phone_json);
  MV_FIELD(mv_ai_api, phone_link);
  MV_FIELD(mv_ai_api, phone_link_json);
  MV_FIELD(mv_ai_api, timeline_json);
  MV_FIELD(mv_ai_api, timeline_items_json);
  MV_FIELD(mv_ai_api, moments_json);
  MV_FIELD(mv_ai_api, asset_thumb);
  MV_FIELD(mv_ai_api, assets_of_size_json);
  MV_FIELD(mv_ai_api, album_suggestions_json);
  MV_FIELD(mv_ai_api, each_sensitive);
  MV_FIELD(mv_ai_api, sensitive_generation);
  MV_FIELD(mv_ai_api, clearout_json);
  MV_END(mv_ai_api);

  return g_failures == 0 ? 0 : 1;
}
