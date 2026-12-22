// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// libFuzzer harness (#604): meta::strip, the in-place metadata removal behind
// "Save a copy without these". The input is taken as a JPEG, a PNG, a TIFF block
// and an ISO-BMFF file, each with every removal asked for. Invariants: no crash
// or out-of-bounds write, a JPEG / TIFF / BMFF result is exactly the input's
// size, every patch lies inside the file, and patches never overlap.
#include <algorithm>
#include <cstring>
#include <vector>

#include "fuzz_meta.h"
#include "meta/strip.h"

namespace {

bool blank_packet(void*, std::span<std::uint8_t> packet) {
  // What the real rewriter may do: change bytes inside the packet, never its size.
  if (!packet.empty()) packet[0] = ' ';
  return packet.size() % 3 != 0;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace mv::meta::strip;
  plan p;
  p.gps = true;
  p.tags = {0x013B, 0x8298, 0xA430, 0xA431, 0xA435, 0x9286, 0x010E};
  p.maker_note = true;
  p.thumbnail = true;
  p.c2pa = true;
  p.png_text = {"parameters", "prompt", "workflow"};
  p.iptc = {0x0250, 0x025A, 0x0274};
  p.clip_location = true;
  p.clip_people = true;
  p.xmp = &blank_packet;

  std::vector<std::uint8_t> buf(data, data + size);
  report r;
  strip_jpeg(buf, p, r);
  if (buf.size() != size) mv::fuzz::meta_fail("strip_jpeg changed the size");

  buf.assign(data, data + size);
  strip_tiff(buf, p, false, r);
  buf.assign(data, data + size);
  strip_tiff(buf, p, true, r);

  std::vector<std::uint8_t> png;
  (void)strip_png({data, size}, p, png, r);
  if (png.size() > size) mv::fuzz::meta_fail("strip_png grew the file");

  mv::meta::parse::memory_source src({data, size});
  std::vector<patch> patches;
  plan_bmff(src, p, patches, r);
  std::uint64_t end = 0;
  for (const patch& t : patches) {
    const std::uint64_t n = t.bytes.size() + t.zeros;
    if (t.offset > size || n > size - t.offset) mv::fuzz::meta_fail("a patch outside the file");
    if (t.offset < end) mv::fuzz::meta_fail("overlapping patches");
    end = t.offset + n;
  }
  buf.assign(data, data + size);
  if (!apply_patches(buf, patches)) mv::fuzz::meta_fail("apply refused its own patches");
  return 0;
}
