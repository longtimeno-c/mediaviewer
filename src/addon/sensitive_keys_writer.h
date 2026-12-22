// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 S6 (docs/plans/sensitive-shell-previews.md, option A): keeps
// `sensitive.keys` (io/sensitive_keys.h) in step with the AI pack's set, for
// the Explorer and Quick Look thumbnail handlers.
//
// Inert until the host names the folder (set_sensitive_keys_dir): Windows
// %LocalAppData%\MediaViewer, the Mac its Quick Look extension's app group
// container. Then each MV_ADDON_EVENT_AI_SENSITIVE (addon/host.cpp) and each
// pack attaching rewrite the file on a thread of its own, coalesced: the set
// with the setting on, the file deleted with it off, left alone while no pack
// is attached. Windows reads both ends of each flagged file once (64 KiB
// each), remembered by size and mtime after that.
//
// Nothing reaches a log: no paths, no counts (rule 6).
//
// Portable (D9).
#pragma once

#include <string>

namespace mv::addon {

// The folder the keys go in; empty: none (the writer does nothing). [any-thread]
void set_sensitive_keys_dir(std::string dir);
// The set may have moved: rewrite the keys soon. [any-thread][no-block]
void note_sensitive_changed() noexcept;
// Tests: waits until no write is queued or running.
void wait_sensitive_keys_idle_for_tests();

}  // namespace mv::addon
