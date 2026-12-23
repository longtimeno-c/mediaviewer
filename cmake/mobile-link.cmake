# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The phone's link and catalogue sync (docs/plans/mobile.md M3, M4): the C ABI
# in src/mobile/mv_mobile_link.h. Static for src.ios to link; on the Mac it is
# what the link tests run, so nothing here is Apple-only but the APIs named.
set(_M "${MV_SOURCE_ROOT}/src/mobile")
# The link and the pairing code are shared with the desktop's remote folder (cmake/remote.cmake).
include("${CMAKE_CURRENT_LIST_DIR}/remote.cmake")
add_library(mv_mobile_link STATIC
  $<TARGET_OBJECTS:mv_mobile_route>
  ${_M}/link_generation.cpp ${_M}/link_generation.h
  ${_M}/file_map.cpp ${_M}/file_map.h
  ${_M}/link_thumbs.cpp ${_M}/link_thumbs.h
  ${_M}/sync.cpp ${_M}/sync.h
  ${_M}/sample.cpp ${_M}/sample.h
  ${_M}/backup.cpp ${_M}/backup.h
  ${_M}/clearout.cpp ${_M}/clearout.h
  ${_M}/sound_fetch.cpp ${_M}/sound_fetch.h ${_M}/sound_tower.h
  ${_M}/files.cpp ${_M}/files.h
  # File mode searches with the desktop's own fields and match (docs/design/06 "Search text"):
  # pure, nothing of Exiv2.
  ${MV_SOURCE_ROOT}/src/meta/search.cpp ${MV_SOURCE_ROOT}/src/meta/search.h
  ${_M}/link_abi.cpp ${_M}/mv_mobile_link.h)
target_include_directories(mv_mobile_link PUBLIC "${MV_SOURCE_ROOT}/src")
target_compile_features(mv_mobile_link PUBLIC cxx_std_20)
target_link_libraries(mv_mobile_link PUBLIC mv_project_options mv_driftwire_engine mv_ai_engine
                      PRIVATE ${MV_SQLITE_TARGET} ${MV_SODIUM_TARGET})

# The phone's collections, beside the link (cmake/mobile-albums.cmake).
include("${CMAKE_CURRENT_LIST_DIR}/mobile-albums.cmake")
