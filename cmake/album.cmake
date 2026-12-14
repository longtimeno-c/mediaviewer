# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# src/album (docs/plans/albums.md): albums as references to items.
#
#   mv_album        the model, its merge and its file format (album.*). Pure C++ over core's
#                   header-only JSON: the desktop, the server and the phone all link it.
#   mv_album_store  the file side: fingerprints (BLAKE3 through mv_io) and the album file.
#
# Portable (D9). Expects: mv_project_options; mv_io for the store.

if(TARGET mv_album)
  return()
endif()
if(NOT DEFINED MV_SOURCE_ROOT)
  set(MV_SOURCE_ROOT "${CMAKE_SOURCE_DIR}")
endif()
set(_A "${MV_SOURCE_ROOT}/src/album")

add_library(mv_album STATIC ${_A}/album.cpp ${_A}/album.h)
target_include_directories(mv_album PUBLIC "${MV_SOURCE_ROOT}/src")
target_link_libraries(mv_album PUBLIC mv_project_options)
set_target_properties(mv_album PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(TARGET mv_io)
  add_library(mv_album_store STATIC ${_A}/store.cpp ${_A}/store.h)
  target_link_libraries(mv_album_store PUBLIC mv_album mv_io)
  set_target_properties(mv_album_store PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
