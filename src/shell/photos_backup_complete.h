// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Photos backup's options::complete (docs/design/26 "Backup"): a copy gets
// what the library knows and the file lacks, its place and its date taken,
// through the metadata writer (meta/write.h), into a plain JPEG in place only:
// never a sidecar beside it. A value the file has is never replaced.
// Portable; kept out of the engine so the engine needs no Exiv2.
#pragma once

#include <string>

#include "core/result.h"
#include "shell/photos_backup.h"

namespace mv::shell::backup {

[[nodiscard]] result<completed> complete_from_library(const std::string& path_utf8, const asset_file& file);

}  // namespace mv::shell::backup
