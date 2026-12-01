// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Photos library as a backup::source (docs/design/26 "Backup"): PhotoKit through
// shell/photos_items_mac.h. macOS only.
#pragma once

#include <functional>
#include <memory>

#include "shell/photos_backup.h"

namespace mv::shell::backup {

[[nodiscard]] std::unique_ptr<source> make_photos_source();

// Automatic runs (owner, 2026-12-01: as the phone's backup runs by itself): `changed` is called
// on the main thread once Photos has changed and then been quiet for `quiet_seconds`. One watch
// at a time; a second call replaces the first. Main thread.
void watch_photos(double quiet_seconds, std::function<void()> changed);
// True when the Mac runs on mains power (a desktop, or a laptop plugged in).
[[nodiscard]] bool on_mains_power();

}  // namespace mv::shell::backup
