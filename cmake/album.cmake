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

# The server's albums (docs/plans/albums.md §3, src/addons/driftwire/serve_albums.*): `driftwire serve` and
# the self-hosted host give it to the service through options::albums, so mv_wire itself does not
# link the album code (the phone links mv_wire too).
if(TARGET mv_album_store AND TARGET mv_wire)
  add_library(mv_serve_albums STATIC "${MV_SOURCE_ROOT}/src/addons/driftwire/serve_albums.cpp" "${MV_SOURCE_ROOT}/src/addons/driftwire/serve_albums.h")
  target_link_libraries(mv_serve_albums PUBLIC mv_album_store mv_wire)
  set_target_properties(mv_serve_albums PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()
if(TARGET mv_serve_albums AND TARGET mv_driftwire_cli_core)
  target_link_libraries(mv_driftwire_cli_core PUBLIC mv_serve_albums)
  target_compile_definitions(mv_driftwire_cli_core PRIVATE MV_SERVE_ALBUMS=1)
endif()
