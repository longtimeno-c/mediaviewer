// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604: the Metadata pane's second pass over the item on screen, shared by both
// hosts. The full read (meta_store) fills the pane; this pass then runs once on
// the pool, only while the pane is open, and adds what needs the file's bytes
// again: the "What this file reveals" findings, including the hidden-thumbnail
// check. The pane's open time is the full read's alone (docs/design/06).
//
// Pure apart from run_meta_trust (worker only). UI-thread state lives in each
// host; nothing here logs a path or a value (rule 6).
#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "core/result.h"
#include "meta/meta.h"
#include "meta/privacy.h"
#include "meta/write.h"

namespace mv::shell {

struct meta_trust {
  std::string path;
  std::vector<meta::privacy_finding> privacy;
  // #605: the record again with its Content Credentials checked (summary
  // `credentials`, All tags' Validation row); null when there was nothing to add.
  std::shared_ptr<const meta::metadata> checked;
};

// Worker only.
[[nodiscard]] meta_trust run_meta_trust(const std::string& path, const meta::metadata& m) noexcept;

// The pane's Remove: `kind` is a privacy_kind number, or -1 for every finding
// that is removable. Empty fields when there is nothing to remove.
[[nodiscard]] meta::write_fields privacy_remove_fields(const meta::metadata& m,
                                                       std::span<const meta::privacy_finding> findings, int kind);

// The command bar's line for a copy that failed.
[[nodiscard]] std::string private_copy_error(status s);

}  // namespace mv::shell
