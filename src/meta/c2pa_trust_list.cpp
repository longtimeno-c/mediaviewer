// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #605: the bundled C2PA trust lists (owner, 2026-12-22): the C2PA's own, and
// the frozen interim list the Content Credentials Verify site still uses.
// Fixed at build time; never fetched.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "meta/c2pa_verify.h"

namespace mv::meta::c2pa {
namespace {

#include "meta/c2pa_interim_list.inc"
#include "meta/c2pa_trust_list.inc"

using cert = std::span<const std::uint8_t>;

constexpr auto all_anchors() {
  std::array<cert, std::size(kAnchors) + std::size(kInterimAnchors)> all{};
  std::size_t at = 0;
  for (const cert c : kAnchors) all[at++] = c;
  for (const cert c : kInterimAnchors) all[at++] = c;
  return all;
}

constexpr auto kAllAnchors = all_anchors();

}  // namespace

std::span<const cert> trust_anchors() noexcept { return kAllAnchors; }
std::span<const cert> trusted_signers() noexcept { return kInterimSigners; }

}  // namespace mv::meta::c2pa
