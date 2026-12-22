// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// #832 S7: Clear-out on the phone. The desktop's rules (addons/ai/clearout.h),
// judged here from what the phone knows of an item: PhotoKit's facts for the
// phone's own library, the catalogue's for a server folder. No model, no pixel
// pass: the piles a name, a size, a flag or a length can find.
#include <string>
#include <string_view>

namespace mv::mobile::clearout {

// Request: {"now":unix,"items":[{"key","name","kind":"photo|clip","w","h","bytes",
//   "ms","flags":photos_flag bits (absent: not a Photos item),"live":bool,
//   "taken":unix,"mtime":unix,"camera":bool (absent: unknown),"rating":n,
//   "decided":"keep|keep_like" (absent: none)}],"kept_piles":["pile id",...]}
// Answer: {"items":[{"key","piles":[..],"reasons":[..],"score","screen"}],
//   "protected":n,"judged":n}: only the items in a pile, most obviously junk first.
// {"error":"..."} for a request that is not one.
[[nodiscard]] std::string judge_json(std::string_view request);

}  // namespace mv::mobile::clearout
