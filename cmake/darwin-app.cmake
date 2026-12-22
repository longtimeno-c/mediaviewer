# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# PR 20: MediaViewer.app, its Quick Look thumbnail extension, and Sparkle 2
# (docs/design/23 adds the Final Cut Pro agent and extension: cmake/darwin-fcp.cmake).
# Included from cmake/darwin.cmake after the host sources are defined.
#
#   cmake --build build --target mediaviewer_app   ->  build/MediaViewer.app
#
# The bundle is assembled by tools/mac/macpack.py (copy, bundle the LGPL
# dylibs into Contents/Frameworks, rewrite install names, ad-hoc sign), not by
# CMake's MACOSX_BUNDLE: the .appex inside it is a second bundle CMake's
# Makefile/Ninja generators cannot express, and one script doing both keeps the
# layout in one place. Developer ID signing, the disk image, notarization, and
# the update archive are `macpack.py release` (README "Ship a Mac build").
# docs/design/13 "macOS first install", docs/design/15 PR 20.

include("${CMAKE_CURRENT_LIST_DIR}/download.cmake")  # mv_download, whoever includes this file

set(MV_MAC_BUNDLE_ID "io.github.longtimeno-c.mediaviewer" CACHE STRING
  "CFBundleIdentifier of MediaViewer.app; the Quick Look extension appends .thumbnails")
set(MV_MAC_BUILD_NUMBER "${PROJECT_VERSION}" CACHE STRING
  "CFBundleVersion. Sparkle compares it, so every shipped build must raise it")

# Sparkle is off unless the build is given the EdDSA public key that matches
# the owner's private signing key (Sparkle's generate_keys; the private half
# never enters the repo). A build with a feed URL and no key would download
# updates it cannot verify, so there is no half-configured state.
set(MV_SPARKLE_PUBLIC_ED_KEY "" CACHE STRING
  "Sparkle SUPublicEDKey (base64). Empty = MediaViewer.app is built without an updater")
set(MV_SPARKLE_FEED_URL
  "https://github.com/longtimeno-c/mediaviewer/releases/latest/download/appcast.xml"
  CACHE STRING "Sparkle SUFeedURL (HTTPS)")

# Pinned, hash-checked (CLAUDE.md: reproducible builds beat fresh deps). MIT.
set(MV_SPARKLE_VERSION "2.9.6")
set(MV_SPARKLE_SHA256 "52bf9e88cdd972fc0c81501377a880e90d47031bd8ca5462488f843e2609e192")

if(MV_SPARKLE_PUBLIC_ED_KEY)
  if(NOT MV_SPARKLE_FEED_URL MATCHES "^https://")
    message(FATAL_ERROR "MV_SPARKLE_FEED_URL must be https:// (docs/design/13 Signing)")
  endif()
  set(MV_SPARKLE_DIR "${CMAKE_BINARY_DIR}/_deps/sparkle-${MV_SPARKLE_VERSION}")
  set(MV_SPARKLE_ARCHIVE "${CMAKE_BINARY_DIR}/_deps/Sparkle-${MV_SPARKLE_VERSION}.tar.xz")
  if(NOT EXISTS "${MV_SPARKLE_DIR}/Sparkle.framework")
    mv_download(
      "https://github.com/sparkle-project/Sparkle/releases/download/${MV_SPARKLE_VERSION}/Sparkle-${MV_SPARKLE_VERSION}.tar.xz"
      "${MV_SPARKLE_ARCHIVE}" "${MV_SPARKLE_SHA256}")
    file(ARCHIVE_EXTRACT INPUT "${MV_SPARKLE_ARCHIVE}" DESTINATION "${MV_SPARKLE_DIR}")
  endif()
  # Info.plist keys, spliced into packaging/macos/Info.plist.in. docs/design/13:
  #  - check on launch and every 6 h, download and stage in the background;
  #  - SUEnableAutomaticChecks: no Sparkle permission prompt stacked on first
  #    run; the app menu turns checking off and it stays off;
  #  - SURequireSignedFeed + SUVerifyUpdateBeforeExtraction: the appcast and
  #    the archive must both verify against the pinned key, or nothing happens;
  #  - no system profile is ever sent (rule 6).
  set(MV_SPARKLE_PLIST_KEYS "
  <key>SUFeedURL</key>
  <string>${MV_SPARKLE_FEED_URL}</string>
  <key>SUPublicEDKey</key>
  <string>${MV_SPARKLE_PUBLIC_ED_KEY}</string>
  <key>SURequireSignedFeed</key>
  <true/>
  <key>SUVerifyUpdateBeforeExtraction</key>
  <true/>
  <key>SUEnableAutomaticChecks</key>
  <true/>
  <key>SUAllowsAutomaticUpdates</key>
  <true/>
  <key>SUAutomaticallyUpdate</key>
  <true/>
  <key>SUScheduledCheckInterval</key>
  <integer>21600</integer>
  <key>SUEnableSystemProfiling</key>
  <false/>")
else()
  set(MV_SPARKLE_PLIST_KEYS "")
  message(STATUS "MediaViewer.app: no MV_SPARKLE_PUBLIC_ED_KEY, building without the updater")
endif()

configure_file("${CMAKE_SOURCE_DIR}/packaging/macos/Info.plist.in"
               "${CMAKE_BINARY_DIR}/packaging/MediaViewer-Info.plist" @ONLY)
configure_file("${CMAKE_SOURCE_DIR}/packaging/macos/QuickLook-Info.plist.in"
               "${CMAKE_BINARY_DIR}/packaging/MediaViewerThumbnails-Info.plist" @ONLY)
configure_file("${CMAKE_SOURCE_DIR}/packaging/macos/Spotlight-Info.plist.in"
               "${CMAKE_BINARY_DIR}/packaging/MediaViewerSpotlight-Info.plist" @ONLY)

# --- MediaViewer: the executable inside MediaViewer.app -----------------------
mv_mac_host(MediaViewer)
target_compile_definitions(MediaViewer PRIVATE MV_APP_BUNDLE=1)
if(MV_SPARKLE_PUBLIC_ED_KEY)
  target_compile_definitions(MediaViewer PRIVATE MV_WITH_SPARKLE=1)
  target_compile_options(MediaViewer PRIVATE "-F${MV_SPARKLE_DIR}")
  target_link_options(MediaViewer PRIVATE "-F${MV_SPARKLE_DIR}")
  target_link_libraries(MediaViewer PRIVATE "-framework Sparkle")
endif()

# --- docs/design/23: the Final Cut Pro search agent and workflow extension ----------
# In the bundle, dormant until turned on in Settings > Local search.
include("${CMAKE_CURRENT_LIST_DIR}/darwin-fcp.cmake")
# The Tunnel's slice 5: Driftwire VPN's system extension (off by default).
include("${CMAKE_CURRENT_LIST_DIR}/darwin-tunnel.cmake")

# --- MediaViewerThumbnails: the Quick Look thumbnail extension -----------------
# An app extension's entry point is NSExtensionMain; the principal class is
# MVThumbnailProvider (packaging/macos/QuickLook-Info.plist.in).
# Issue #610: the clip containers macOS cannot thumbnail take the Explorer
# handler's portable poster path (shellext/thumb_poster: player/poster.cpp,
# software decode, the shared deadline); macpack.py bundles the FFmpeg dylibs
# it pulls in, as for the app.
add_executable(MediaViewerThumbnails
  src/shell/quicklook_mac.mm
  # #833 S6: the app group it shares with the app, where sensitive.keys is.
  src/shell/sensitive_group_mac.mm
  src/shellext/thumb_request.cpp
  src/shellext/thumb_poster.cpp)
set_source_files_properties(src/shell/quicklook_mac.mm
  PROPERTIES COMPILE_FLAGS "-fobjc-arc -fapplication-extension")
target_include_directories(MediaViewerThumbnails PRIVATE src)
target_link_options(MediaViewerThumbnails PRIVATE "-e" "_NSExtensionMain" "-fapplication-extension")
target_link_libraries(MediaViewerThumbnails PRIVATE
  mv_image
  mv_player
  "-framework Foundation"
  "-framework AppKit"
  "-framework CoreGraphics"
  "-framework ImageIO"
  "-framework QuickLookThumbnailing"
  "-framework Security")

# --- MediaViewerSpotlight: the Spotlight importer (PR 15) ---------------------
# A CFPlugIn bundle mdworker loads for the clip containers macOS does not index
# (packaging/macos/Spotlight-Info.plist.in); the Mac twin of the Explorer
# property handler (docs/design/12 2026-09-25). No lib prefix, no suffix: the bundle's
# CFBundleExecutable names the file.
add_library(MediaViewerSpotlight MODULE
  src/shell/spotlight_importer_mac.mm
  src/shell/spotlight_fields.cpp
  src/shell/spotlight_fields.h)
target_include_directories(MediaViewerSpotlight PRIVATE src)
target_link_libraries(MediaViewerSpotlight PRIVATE
  mv_meta
  "-framework CoreFoundation"
  "-framework CoreServices")
set_target_properties(MediaViewerSpotlight PROPERTIES PREFIX "" SUFFIX "")

# --- MediaViewer.app ----------------------------------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(MV_APP_BUNDLE "${CMAKE_BINARY_DIR}/MediaViewer.app")
set(MV_ASSEMBLE_ARGS
  assemble
  --app "${MV_APP_BUNDLE}"
  --exe "$<TARGET_FILE:MediaViewer>"
  --appex-exe "$<TARGET_FILE:MediaViewerThumbnails>"
  --info-plist "${CMAKE_BINARY_DIR}/packaging/MediaViewer-Info.plist"
  --appex-plist "${CMAKE_BINARY_DIR}/packaging/MediaViewerThumbnails-Info.plist"
  --appex-entitlements "${CMAKE_SOURCE_DIR}/packaging/macos/QuickLook.entitlements"
  --icon-png "${CMAKE_SOURCE_DIR}/assets/mediaviewer-icon.png"
  --font "${CMAKE_SOURCE_DIR}/assets/fonts/CozetteVector.ttf"
  --dylib-dir "${MV_VCPKG_DYNAMIC_PREFIX}/lib")
if(MV_SPARKLE_PUBLIC_ED_KEY)
  list(APPEND MV_ASSEMBLE_ARGS --sparkle "${MV_SPARKLE_DIR}/Sparkle.framework")
endif()
# PR 11: Crashpad's out-of-process handler, to Contents/Helpers.
if(EXISTS "${MV_CRASHPAD_HANDLER}")
  list(APPEND MV_ASSEMBLE_ARGS --crashpad-handler "${MV_CRASHPAD_HANDLER}")
endif()
# PR 13 / 14: encode and decode jobs out of process, to Contents/Helpers.
list(APPEND MV_ASSEMBLE_ARGS --clipjob "$<TARGET_FILE:MediaViewerClipJob>")
# PR 15: the Spotlight importer, to Contents/Library/Spotlight.
list(APPEND MV_ASSEMBLE_ARGS
  --mdimporter-exe "$<TARGET_FILE:MediaViewerSpotlight>"
  --mdimporter-plist "${CMAKE_BINARY_DIR}/packaging/MediaViewerSpotlight-Info.plist")
# docs/design/23: the FCP agent and extension (arm64 builds; cmake/darwin-fcp.cmake).
list(APPEND MV_ASSEMBLE_ARGS ${MV_FCP_ASSEMBLE_ARGS})
list(APPEND MV_ASSEMBLE_ARGS ${MV_TUNNEL_ASSEMBLE_ARGS})
add_custom_target(mediaviewer_app
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/mac/macpack.py" ${MV_ASSEMBLE_ARGS}
  DEPENDS MediaViewer MediaViewerThumbnails MediaViewerClipJob MediaViewerSpotlight ${MV_FCP_ASSEMBLE_DEPENDS} ${MV_TUNNEL_ASSEMBLE_DEPENDS}
  COMMENT "Assemble MediaViewer.app (PR 20)"
  VERBATIM)
