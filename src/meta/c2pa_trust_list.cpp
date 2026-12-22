// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #605: the bundled C2PA trust list (owner, 2026-12-22): the certificates the
// C2PA publishes for conforming signers. Fixed at build time; never fetched.
#include <cstdint>
#include <span>

#include "meta/c2pa_verify.h"

namespace mv::meta::c2pa {
namespace {

#include "meta/c2pa_trust_list.inc"

}  // namespace

std::span<const std::span<const std::uint8_t>> trust_anchors() noexcept { return kAnchors; }

}  // namespace mv::meta::c2pa
