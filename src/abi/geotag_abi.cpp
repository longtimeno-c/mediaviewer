// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #813: mv_geotag_*, GPX geotagging for the Windows chrome (the Mac host calls
// abi/geotag_session.h through its bridge, main_mac.mm mv_chrome_geotag_*).
// Separate TU so it needs nothing of abi.cpp's Win32 includes.
#include <cstring>
#include <string>

#include "abi/geotag_session.h"
#include "abi/guard.h"
#include "mediaviewer/mediaviewer.h"

namespace {

thread_local std::string t_answer;

}  // namespace

extern "C" {

mv_status MV_CALL mv_geotag_run(uint32_t op, const char* request_json_utf8, uint32_t* out_answer_bytes) {
  return static_cast<mv_status>(mv::abi::guard("mv_geotag_run", [&]() -> mv::status {
    MV_REQUIRE(out_answer_bytes != nullptr, "out_answer_bytes must not be null");
    MV_REQUIRE(op <= MV_GEOTAG_UNDO, "op must be an MV_GEOTAG_* value");
    MV_REQUIRE(op == MV_GEOTAG_UNDO || request_json_utf8 != nullptr, "request_json_utf8 must not be null");
    const std::string_view req = request_json_utf8 ? std::string_view(request_json_utf8) : std::string_view();
    switch (op) {
      case MV_GEOTAG_PREVIEW: t_answer = mv::abi::geotag::preview(req); break;
      case MV_GEOTAG_OFFSET_FROM: t_answer = mv::abi::geotag::offset_from(req); break;
      case MV_GEOTAG_WRITE: t_answer = mv::abi::geotag::write(req); break;
      default: t_answer = mv::abi::geotag::undo(); break;
    }
    *out_answer_bytes = static_cast<uint32_t>(t_answer.size());
    return mv::status::ok;
  }));
}

mv_status MV_CALL mv_geotag_answer(char* utf8, uint32_t cap) {
  return static_cast<mv_status>(mv::abi::guard("mv_geotag_answer", [&]() -> mv::status {
    MV_REQUIRE(utf8 != nullptr && cap > t_answer.size(), "cap must exceed the answer's size");
    std::memcpy(utf8, t_answer.c_str(), t_answer.size() + 1);
    return mv::status::ok;
  }));
}

mv_status MV_CALL mv_geotag_cancel(void) {
  return static_cast<mv_status>(mv::abi::guard("mv_geotag_cancel", [&]() -> mv::status {
    mv::abi::geotag::cancel();
    return mv::status::ok;
  }));
}

mv_status MV_CALL mv_geotag_progress(uint32_t* out_done, uint32_t* out_total) {
  return static_cast<mv_status>(mv::abi::guard("mv_geotag_progress", [&]() -> mv::status {
    MV_REQUIRE(out_done != nullptr && out_total != nullptr, "outputs must not be null");
    mv::abi::geotag::progress(*out_done, *out_total);
    return mv::status::ok;
  }));
}

mv_status MV_CALL mv_geotag_can_undo(uint32_t* out_can_undo) {
  return static_cast<mv_status>(mv::abi::guard("mv_geotag_can_undo", [&]() -> mv::status {
    MV_REQUIRE(out_can_undo != nullptr, "out_can_undo must not be null");
    *out_can_undo = mv::abi::geotag::can_undo() ? 1u : 0u;
    return mv::status::ok;
  }));
}

}  // extern "C"
