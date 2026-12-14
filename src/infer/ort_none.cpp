// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// ort.h's platform half where there is no ONNX Runtime at all: the Apple TV
// (docs/plans/apple-tv.md). Microsoft publishes no tvOS build, so nothing is
// linked and every load fails as a missing library would. Search by meaning
// then reports its model as unavailable; the catalogue's listing, folders,
// tiles and details need no runtime and work as on the phone.
#include <cstring>

#include "infer/ort.h"

namespace mv::infer::dylib {

void* open(const std::string&) noexcept { return nullptr; }

void* symbol(void*, const char*) noexcept { return nullptr; }

void close(void*) noexcept {}

std::vector<char> native_path(const std::string& path_utf8) {
  std::vector<char> out(path_utf8.size() + 1, 0);
  std::memcpy(out.data(), path_utf8.data(), path_utf8.size());
  return out;
}

const char* library_name() noexcept { return "libonnxruntime.a"; }

}  // namespace mv::infer::dylib
