# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The phone's collections (docs/plans/albums.md §7): mv_mobile_albums_* (src/mobile/mv_mobile_albums.h)
# over src/album's model and store. Included with the phone's link (cmake/mobile-link.cmake), so it
# builds for iOS and for the Mac's link tests.
#
# iOS links nothing of the core's io, so there the archive carries the album model and store and the
# two POSIX io ports the store writes through (the read and the atomic replace); BLAKE3 hashing comes
# from mv_wire, which carries io/content_hash on iOS (cmake/wire.cmake). One archive for the app.
if(TARGET mv_mobile_albums)
  return()
endif()
set(_MA "${MV_SOURCE_ROOT}/src/mobile")
if(IOS)
  add_library(mv_mobile_albums STATIC
    ${_MA}/albums_abi.cpp ${_MA}/mv_mobile_albums.h
    ${MV_SOURCE_ROOT}/src/album/album.cpp ${MV_SOURCE_ROOT}/src/album/album.h
    ${MV_SOURCE_ROOT}/src/album/store.cpp ${MV_SOURCE_ROOT}/src/album/store.h
    ${MV_SOURCE_ROOT}/src/io/file_mac.cpp
    ${MV_SOURCE_ROOT}/src/io/replace_mac.cpp)
  target_include_directories(mv_mobile_albums PUBLIC "${MV_SOURCE_ROOT}/src")
  target_link_libraries(mv_mobile_albums PUBLIC mv_project_options mv_wire)
else()
  include("${CMAKE_CURRENT_LIST_DIR}/album.cmake")
  add_library(mv_mobile_albums STATIC ${_MA}/albums_abi.cpp ${_MA}/mv_mobile_albums.h)
  target_link_libraries(mv_mobile_albums PUBLIC mv_project_options mv_album_store)
endif()
target_compile_features(mv_mobile_albums PUBLIC cxx_std_20)
set_target_properties(mv_mobile_albums PROPERTIES POSITION_INDEPENDENT_CODE ON)
