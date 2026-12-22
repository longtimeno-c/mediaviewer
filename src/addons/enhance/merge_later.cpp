// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The merge kinds this stage of Enhance does not build yet (docs/design/29
// "Merge"): they answer that they are not here, and are not offered.
#include "addons/enhance/merge.h"

namespace mv::enhance::merge {
namespace {
merged later() {
  merged m;
  m.error = "This version of Enhance cannot merge photos this way yet.";
  return m;
}
}  // namespace

merged stitch(std::vector<frame>&, const pano_options&, const progress_fn&, int) { return later(); }
pair_overlap measure_overlap(frame&, frame&) { return {}; }
merged stack_focus(std::vector<frame>&, const progress_fn&, int) { return later(); }
bool built(kind k) noexcept { return k == kind::hdr; }

}  // namespace mv::enhance::merge
