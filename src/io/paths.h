// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Process-wide cache locations. UTF-8. Windows impl is paths_win.cpp (D9).
#pragma once

#include <string>
#include <string_view>

#include "core/result.h"

namespace mv::io {

// `%LocalAppData%/MediaViewer/thumbs` on Windows. Created if missing.
[[nodiscard]] result<std::string> thumb_cache_dir();

// Tests only. Empty path restores the default.
void set_thumb_cache_dir_override(std::string_view utf8_dir);

// Where add-ons install (docs/design/18 "Location"): %LocalAppData%\MediaViewer\addons
// on Windows, ~/Library/Application Support/MediaViewer/Add-ons on Mac.
// Per-user; created if missing.
[[nodiscard]] result<std::string> addons_dir();
void set_addons_dir_override(std::string_view utf8_dir);  // tests; empty restores

// Where add-ons from other makers install (docs/design/25 "Install, update, remove"):
// %LocalAppData%\MediaViewer\open-addons on Windows, ~/Library/Application
// Support/MediaViewer/Open Add-ons on Mac. Beside the folder above, never in
// it, so neither store lists the other's. NOT created here: with no open
// add-on installed the folder does not exist, and the first install makes it.
[[nodiscard]] result<std::string> open_addons_dir();
void set_open_addons_dir_override(std::string_view utf8_dir);  // tests; empty restores

// What people chose on add-ons' settings pages (docs/design/25 "Settings page"),
// one JSON file per add-on id: %LocalAppData%\MediaViewer\addon-settings,
// ~/Library/Application Support/MediaViewer/Add-on Settings. Beside the
// add-on folders, so removing an add-on can keep them. NOT created here: the
// first value written makes it.
[[nodiscard]] result<std::string> addon_settings_dir();
void set_addon_settings_dir_override(std::string_view utf8_dir);  // tests; empty restores

// Phone access (docs/plans/phone-in-the-app.md): the library's folder, id and
// epoch, a code left on the NAS, and the nearby copy: "MediaViewer\phone-access"
// under %LocalAppData% on Windows, "MediaViewer/Phone Access" under
// ~/Library/Application Support on Mac. NOT created here: the first thing
// written makes it.
[[nodiscard]] result<std::string> phone_dir();
void set_phone_dir_override(std::string_view utf8_dir);  // tests; empty restores

// Albums (docs/plans/albums.md §2): this computer's albums and each paired server's cache:
// "MediaViewer\albums" under %LocalAppData% on Windows, "MediaViewer/Albums" under
// ~/Library/Application Support on Mac. Not a cache: the owner's albums live here. NOT created
// here: the first save makes it.
[[nodiscard]] result<std::string> albums_dir();
void set_albums_dir_override(std::string_view utf8_dir);  // tests; empty restores

// #833 S6: where the app leaves `sensitive.keys` for the thumbnail handlers
// (io/sensitive_keys.h): %LocalAppData%\MediaViewer on Windows, read by the
// Explorer handler too. The Mac has no default: the app and its Quick Look
// extension share an app group container, which only the shell can name
// (shell/sensitive_group_mac.h), so it sets the override; until then
// status::not_found. NOT created here.
[[nodiscard]] result<std::string> sensitive_keys_dir();
void set_sensitive_keys_dir_override(std::string_view utf8_dir);  // the Mac shell, tests; empty restores

// PR 15: where Ctrl+Alt+C / ⌘⌥C writes the flattened copy it puts on the
// clipboard (%LocalAppData%\MediaViewer\clipboard, ~/Library/Caches/
// MediaViewer/Clipboard). Never the browsed folder. Created if missing.
[[nodiscard]] result<std::string> clipboard_dir();
void set_clipboard_dir_override(std::string_view utf8_dir);  // tests; empty restores

// PR 12: where "revert metadata" keeps the prior value of the fields a write
// changed (docs/design/06 "Undo"): %LocalAppData%\MediaViewer\metadata-snapshots on
// Windows, ~/Library/Application Support/MediaViewer/Metadata Snapshots on
// Mac. Per-user, local, never uploaded (rule 6); created if missing. Not a
// cache: nothing may purge it behind the user's back.
[[nodiscard]] result<std::string> metadata_snapshot_dir();
void set_metadata_snapshot_dir_override(std::string_view utf8_dir);  // tests; empty restores

// Import's default destination (docs/design/18 "Painless by default"):
// Pictures\MediaViewer / ~/Pictures/MediaViewer. Not created here; the
// first import creates it.
[[nodiscard]] result<std::string> default_library_dir();

}  // namespace mv::io
