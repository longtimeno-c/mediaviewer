// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Enhance's jobs over the host function table (#297 slice 4): runner.h's
// run_port from the table's sound rows (sound_open ... sound_write_close),
// ONNX Runtime from the add-on's own folder, and the OS's free memory.
#pragma once

#include <mediaviewer/mediaviewer_addon.h>

#include <string>

#include "addons/enhance/runner.h"

namespace mv::enhance {

// The sound rows are appended after busy_post: an older host's table stops
// before them, and Enhance then installs models but runs none.
[[nodiscard]] bool has_sound_rows(const mv_host_api* h);

// The photo rows (slice 3), appended after the picture rows.
[[nodiscard]] bool has_still_rows(const mv_host_api* h);

// Restore faces' row (docs/plans/edit-refresh.md S10), appended after still_mask.
[[nodiscard]] bool has_faces_row(const mv_host_api* h);

// Merge's rows (docs/design/29 "Merge"), appended after note_deleted_photos.
[[nodiscard]] bool has_merge_rows(const mv_host_api* h);

// The picture rows (slice 5), appended after the sound rows.
[[nodiscard]] bool has_picture_rows(const mv_host_api* h);

// The Video Editor's cut (frames_keep, sound_keep: ABI 0.35), appended after
// watch_tree (Local search's watch). Without them an edit from the editor is refused.
[[nodiscard]] bool has_keep_rows(const mv_host_api* h);

// `self_dir` holds ONNX Runtime (beside the add-on's library). The table
// outlives the port.
[[nodiscard]] run_port run_port_of(const mv_host_api* h, const std::string& self_dir);

}  // namespace mv::enhance
