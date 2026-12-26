// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A build of Enhance without OpenCV (the portable Linux core): the merge
// tools answer that they are not here. Their group detection and maths are
// built everywhere (merge_groups.cpp, merge_math.cpp).
#include "addons/enhance/merge.h"

namespace mv::enhance::merge {
namespace {
merged absent() {
  merged m;
  m.error = "This build of Enhance has no merge tools.";
  return m;
}
}  // namespace

merged merge_hdr(std::vector<frame>&, const hdr_options&, const progress_fn&, int) { return absent(); }
merged stitch(std::vector<frame>&, const pano_options&, const progress_fn&, int) { return absent(); }
merged stack_focus(std::vector<frame>&, const progress_fn&, int) { return absent(); }
bool available() noexcept { return false; }
bool built(kind) noexcept { return false; }
pair_overlap measure_overlap(frame&, frame&) { return {}; }

}  // namespace mv::enhance::merge
