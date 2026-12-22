# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Milestone G (docs/design/18-import.md): the add-on host (src/addon) and the Import
# add-on (src/addons/import). Included by the Windows root, cmake/darwin.cmake
# and the headless cmake/portable build, so the three cannot drift.
#
# Expects, already defined by the includer:
#   mv_project_options   warnings and language settings
#   mv_io                with io/content_hash, file_port, verified_copy, volume
#   MV_SQLITE_TARGET     SQLite (import.db)
#   MV_SODIUM_TARGET     libsodium (Ed25519 manifest signatures, SHA-256)
#
# mv_addon is the host side and lives in the base app: manifest checks,
# install / remove, the loader and the host function table. It knows no
# add-on by name.
#
# mv_import is the add-on: ONE shared library whose only export is
# mv_addon_get. It links SQLite and nothing of the core -- the core's io,
# metadata, pairing and volume ports reach it only through the host function
# table (docs/design/18 "does not link the core statically"). It includes a few of
# the core's header-only pieces (result.h, status.h, json.h). It is NOT
# installed with the app: tools/package/addon-pack.py packs it separately,
# signed, and the base install tree is byte-identical without it (PR 16 verify).

set(MV_IMPORT_VERSION "1.0.0" CACHE STRING "Import add-on version (its manifest's)")
if(NOT DEFINED MV_SOURCE_ROOT)
  set(MV_SOURCE_ROOT "${CMAKE_SOURCE_DIR}")
endif()
set(R "${MV_SOURCE_ROOT}")

if(WIN32)
  set(MV_ADDON_LOADER ${R}/src/addon/loader_win.cpp)
else()
  set(MV_ADDON_LOADER ${R}/src/addon/loader_mac.cpp)
endif()

add_library(mv_addon STATIC
  ${R}/src/addon/manifest.cpp
  ${R}/src/addon/manifest.h
  ${R}/src/addon/store.cpp
  ${R}/src/addon/store.h
  # Open add-ons (docs/design/25): packages from other makers, signed by their
  # publisher. Data only; none of this loads code.
  ${R}/src/addon/package.cpp
  ${R}/src/addon/package.h
  ${R}/src/addon/open_manifest.cpp
  ${R}/src/addon/open_manifest.h
  ${R}/src/addon/open_store.cpp
  ${R}/src/addon/open_store.h
  ${R}/src/addon/open_json.cpp
  ${R}/src/addon/open_json.h
  ${R}/src/addon/theme.cpp
  ${R}/src/addon/theme.h
  # Declarative contributions (docs/design/25 PR 56, contribution API 2).
  ${R}/src/addon/settings_schema.cpp
  ${R}/src/addon/settings_schema.h
  ${R}/src/addon/settings_values.cpp
  ${R}/src/addon/settings_values.h
  ${R}/src/addon/keymap.cpp
  ${R}/src/addon/keymap.h
  ${R}/src/addon/host.cpp
  # The phone catalogue's provider for the host table's catalogue_* rows (Phone access).
  ${R}/src/addon/catalogue_port.cpp
  ${R}/src/addon/catalogue_port.h
  ${R}/src/addon/host.h
  # Screens and slots (docs/design/25 PRs 58-59): the view-tree vocabulary, the
  # contribution tables and the registry both chromes read.
  ${R}/src/addon/contrib.h
  ${R}/src/addon/screen.cpp
  ${R}/src/addon/screen.h
  ${R}/src/addon/slots.cpp
  ${R}/src/addon/slots.h
  # Issue #299: the AI pack's resume.json, read by the host at launch.
  ${R}/src/addon/ai_resume.cpp
  ${R}/src/addon/ai_resume.h
  # #398: the Local search index's coordinates, served to other add-ons.
  ${R}/src/addon/index_locations.cpp
  ${R}/src/addon/index_locations.h
  # #833: which pictures the app blurs, from the AI pack.
  ${R}/src/addon/sensitive_set.cpp
  ${R}/src/addon/sensitive_set.h
  # #833 S6: the Explorer / Quick Look handlers' keys (io/sensitive_keys).
  ${R}/src/addon/sensitive_keys_writer.cpp
  ${R}/src/addon/sensitive_keys_writer.h
  ${MV_ADDON_LOADER}
  ${R}/src/abi/include/mediaviewer/mediaviewer_addon.h
)
target_include_directories(mv_addon PUBLIC "${R}/src" "${R}/src/abi/include")
target_link_libraries(mv_addon PUBLIC mv_io PRIVATE ${MV_SODIUM_TARGET})
# Milestone H validation: a developer build may trust a development add-on key
# (64 lowercase hex, the public half of a key tools/package/addon-pack.py signs
# with) so a locally built pack can be sideloaded. Empty in every release build.
set(MV_ADDON_DEV_PUBLIC_KEY "" CACHE STRING "Developer builds only: trust this add-on public key instead of the release key")
if(MV_ADDON_DEV_PUBLIC_KEY)
  if(NOT MV_ADDON_DEV_PUBLIC_KEY MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "MV_ADDON_DEV_PUBLIC_KEY must be 64 lowercase hex digits")
  endif()
  if(DEFINED ENV{GITHUB_ACTIONS})
    message(FATAL_ERROR "MV_ADDON_DEV_PUBLIC_KEY is for local validation; CI and releases trust the release key only")
  endif()
  message(WARNING "Developer build: add-ons are verified against MV_ADDON_DEV_PUBLIC_KEY, NOT the release key. Never ship this build.")
  target_compile_definitions(mv_addon PRIVATE MV_ADDON_DEV_PUBLIC_KEY_HEX="${MV_ADDON_DEV_PUBLIC_KEY}")
  # ...and honours MV_DEV_ADDONS_DIR / MV_DEV_THUMBS_DIR (io/paths_win.cpp).
  if(TARGET mv_io)
    target_compile_definitions(mv_io PRIVATE MV_DEV_OVERRIDES=1)
  endif()
endif()
if(NOT WIN32)
  target_link_libraries(mv_addon PRIVATE ${CMAKE_DL_LIBS})
endif()
add_library(mv::addon ALIAS mv_addon)

# The engine as a static library, so tests drive it without dlopen; the
# add-on module is this plus addon_entry.cpp.
add_library(mv_import_engine STATIC
  ${R}/src/addons/import/model.cpp
  ${R}/src/addons/import/model.h
  ${R}/src/addons/import/naming.cpp
  ${R}/src/addons/import/naming.h
  ${R}/src/addons/import/host.cpp
  ${R}/src/addons/import/host.h
  ${R}/src/addons/import/library_check.cpp
  ${R}/src/addons/import/library_index.cpp
  ${R}/src/addons/import/library_index.h
  ${R}/src/addons/import/scanner.cpp
  ${R}/src/addons/import/scanner.h
  ${R}/src/addons/import/planner.cpp
  ${R}/src/addons/import/planner.h
  ${R}/src/addons/import/engine.cpp
  ${R}/src/addons/import/engine.h
  ${R}/src/addons/import/paths.h
  ${R}/src/abi/include/mediaviewer/mediaviewer_import.h
)
target_include_directories(mv_import_engine PUBLIC "${R}/src" "${R}/src/abi/include")
target_link_libraries(mv_import_engine PUBLIC mv_project_options PRIVATE ${MV_SQLITE_TARGET})
find_package(Threads REQUIRED)
target_link_libraries(mv_import_engine PUBLIC Threads::Threads)
set_target_properties(mv_import_engine PROPERTIES POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

add_library(mv_import MODULE "${R}/src/addons/import/addon_entry.cpp")
target_link_libraries(mv_import PRIVATE mv_import_engine)
target_compile_definitions(mv_import PRIVATE MV_IMPORT_VERSION="${MV_IMPORT_VERSION}")
set_target_properties(mv_import PROPERTIES
  OUTPUT_NAME "mv_import"
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  # Built beside the app for tests and packing, never installed with it.
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addons/import"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addons/import")
if(APPLE)
  # docs/design/18: libmv_import.dylib, loaded under library validation.
  set_target_properties(mv_import PROPERTIES PREFIX "lib" SUFFIX ".dylib")
elseif(WIN32)
  set_target_properties(mv_import PROPERTIES PREFIX "")
endif()

# docs/design/25 PRs 58-59: a test add-on that fills every screen and slot point
# through the v3 host table, loaded by mv_import_tests through the real loader on
# all three builds. Never packed, never installed.
add_library(mv_slots_test_addon MODULE "${R}/tests/addons/slots_test/slots_test_addon.cpp")
target_include_directories(mv_slots_test_addon PRIVATE "${R}/src" "${R}/src/abi/include")
target_link_libraries(mv_slots_test_addon PRIVATE mv_project_options Threads::Threads)
set_target_properties(mv_slots_test_addon PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addons/slots-test"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addons/slots-test")
if(APPLE)
  set_target_properties(mv_slots_test_addon PROPERTIES PREFIX "lib" SUFFIX ".dylib")
elseif(WIN32)
  set_target_properties(mv_slots_test_addon PROPERTIES PREFIX "")
endif()
