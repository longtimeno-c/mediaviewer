// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 S6 (docs/plans/sensitive-shell-previews.md): the folder the app and its
// Quick Look extension (MediaViewerThumbnails.appex) share for
// `sensitive.keys`: the container of the app group "<team>.<app bundle
// id>.previews", which tools/mac/macpack.py claims for both when it signs with
// the team. Both find it the same way: their own app-group entitlement that
// ends in ".previews". Built into the app and the extension.
#pragma once

#include <string>

namespace mv::shell {

inline constexpr char kPreviewsGroupSuffix[] = ".previews";

// The container's path (made if missing), or empty: signed without the group
// (an ad hoc or developer build), or the system gave no container.
[[nodiscard]] std::string sensitive_previews_dir();

}  // namespace mv::shell
