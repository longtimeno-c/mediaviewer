# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Darwin / Apple Silicon host (PR 16–20). Included from the root
# CMakeLists.txt and then returns, so none of the Windows targets are defined.
# MediaViewer.app, the Quick Look extension, and Sparkle are in darwin-app.cmake.
#
# docs/design/15: AppKit + CAMetalLayer + CAMetalDisplayLink. No SwiftUI, no
# VideoToolbox, no FFmpeg on this slice.

enable_language(OBJCXX)

# Apple Silicon and Intel (D9 amended 2026-09-24). The release ships one
# universal app: each arch is built natively, then tools/mac/lipo_merge.py
# joins the two .app trees before signing.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
  set(MV_MAC_VCPKG_ARCH "arm64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set(MV_MAC_VCPKG_ARCH "x64")
else()
  message(FATAL_ERROR
    "MediaViewer on macOS needs arm64 or x86_64 (docs/design/15, D9). "
    "CMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}")
endif()
set(MV_MAC_TRIPLET "${MV_MAC_VCPKG_ARCH}-osx")
set(MV_MAC_DYNAMIC_TRIPLET "${MV_MAC_VCPKG_ARCH}-osx-dynamic")

# vcpkg builds the dependencies for the same target: tools/vcpkg/triplets/*-osx.cmake
# and tools/mac/triplets/openmp-dynamic.cmake. Change all three together.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0")
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)

add_library(mv_project_options INTERFACE)
target_compile_options(mv_project_options INTERFACE
  $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Werror -fno-rtti>
  $<$<COMPILE_LANGUAGE:OBJCXX>:-Wall -Wextra -Werror -fno-rtti -fobjc-arc>
)
target_compile_definitions(mv_project_options INTERFACE MV_DARWIN=1)

add_library(mv_core STATIC
  src/core/job_system.cpp
  src/core/job_system_posix.cpp
  src/core/trace_posix.cpp
  src/core/boot_timeline.cpp
  src/core/boot_timeline.h
  src/core/crash_context.cpp
  src/core/crash_context.h
  src/core/job_system.h
  src/core/job_system_platform.h
  src/core/result.h
  src/core/spsc_ring.h
  src/core/status.h
  src/core/trace.h
)
target_include_directories(mv_core PUBLIC src)
target_link_libraries(mv_core PUBLIC mv_project_options)
# job_system.cpp wraps each job body and completion in an autorelease pool (a
# job may call Metal/AppKit APIs that autorelease temporaries) through
# objc_autoreleasePoolPush/Pop (core/job_system_platform.h): the ObjC runtime.
target_link_libraries(mv_core PRIVATE objc)
add_library(mv::core ALIAS mv_core)

add_library(mv_gfx STATIC
  src/gfx/adjust_kernel.h
  src/gfx/adjust_kernel_tokens.h
  src/gfx/colour_desc.cpp
  src/gfx/colour_desc.h
  src/gfx/metal_pacer.cpp
  src/gfx/presentation_pacer.cpp
  src/gfx/device_mac.mm
  src/gfx/metal_layer.mm
  src/gfx/blit_metal.mm
  src/gfx/video_blit_metal.mm
  src/gfx/video_blit_metal.h
  src/gfx/metal_pacer.h
  src/gfx/presentation_pacer.h
  src/gfx/frame_histogram.h
  src/gfx/present_policy.h
  src/gfx/pace_json.h
  src/gfx/device_mac.h
  src/gfx/metal_layer.h
  src/gfx/blit_metal.h
)
target_link_libraries(mv_gfx PUBLIC mv_core)
target_link_libraries(mv_gfx PRIVATE
  "-framework Foundation"
  "-framework AppKit"
  "-framework Metal"
  "-framework QuartzCore")
add_library(mv::gfx ALIAS mv_gfx)

# ---------------------------------------------------------------------------
# mv_codec — the D5 still set, same TUs as the Windows target (docs/design/12
# 2026-09-17 folded the PR 7 camera-dump formats into PR 17): JPEG, PNG, BMP,
# GIF, WebP, TIFF, ICO, HEIC/HEIF, AVIF, RAW, APNG. Only the OS-codec hook
# differs (os_decode_mac.cpp).
#
# Linkage (CLAUDE.md "Licensing", docs/design/11): libheif, libde265 and LibRaw are
# dynamic-link only, so they come from vcpkg's arm64-osx-dynamic triplet;
# giflib, libwebp, libtiff and libavif+dav1d are permissive and stay static
# in the default arm64-osx triplet, installed from the root manifest.
# Install tools/mac/dependencies/vcpkg.json separately with arm64-osx-dynamic
# for the LGPL codecs (including FFmpeg); see RELEASING.md for the commands.
# libheif's default features are OFF for the same reason as on Windows: the
# port's `hevc` feature is x265 encode, which is forbidden.
# ---------------------------------------------------------------------------
if(DEFINED _VCPKG_INSTALLED_DIR)
  set(MV_DYNAMIC_PREFIX_DEFAULT "${_VCPKG_INSTALLED_DIR}/${MV_MAC_DYNAMIC_TRIPLET}")
else()
  set(MV_DYNAMIC_PREFIX_DEFAULT "")
endif()
set(MV_VCPKG_DYNAMIC_PREFIX "${MV_DYNAMIC_PREFIX_DEFAULT}" CACHE PATH
  "vcpkg ${MV_MAC_DYNAMIC_TRIPLET} install prefix (libheif, libde265, LibRaw, FFmpeg)")
if(NOT MV_VCPKG_DYNAMIC_PREFIX OR NOT IS_DIRECTORY "${MV_VCPKG_DYNAMIC_PREFIX}")
  message(FATAL_ERROR
    "${MV_MAC_DYNAMIC_TRIPLET} prefix not found (${MV_VCPKG_DYNAMIC_PREFIX}); install "
    "tools/mac/dependencies/vcpkg.json with triplet ${MV_MAC_DYNAMIC_TRIPLET} into a separate "
    "install root, then set MV_VCPKG_DYNAMIC_PREFIX to its ${MV_MAC_DYNAMIC_TRIPLET} directory. "
    "See RELEASING.md (macOS dependencies).")
endif()
list(APPEND CMAKE_PREFIX_PATH "${MV_VCPKG_DYNAMIC_PREFIX}")

find_package(JPEG REQUIRED)
find_package(spng CONFIG REQUIRED)
if(TARGET spng::spng)
  set(MV_SPNG_TARGET spng::spng)
elseif(TARGET spng::spng_static)
  set(MV_SPNG_TARGET spng::spng_static)
else()
  message(FATAL_ERROR "libspng imported target not found")
endif()
find_package(GIF REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(TIFF REQUIRED)
# DOCX text (codec/text.cpp): FreeType (FTL) draws, HarfBuzz (MIT) shapes.
find_package(Freetype REQUIRED)
find_package(harfbuzz CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(libheif CONFIG REQUIRED)
if(TARGET libheif::heif)
  set(MV_HEIF_TARGET libheif::heif)
elseif(TARGET heif)
  set(MV_HEIF_TARGET heif)
else()
  message(FATAL_ERROR "libheif imported target not found")
endif()
find_package(libavif CONFIG REQUIRED)
if(TARGET avif)
  set(MV_AVIF_TARGET avif)
elseif(TARGET libavif::avif)
  set(MV_AVIF_TARGET libavif::avif)
else()
  message(FATAL_ERROR "libavif imported target not found")
endif()
# LibRaw's thread-safe raw_r target: decode runs on the job pool.
include(${CMAKE_CURRENT_LIST_DIR}/raw-openmp.cmake)
find_package(libraw CONFIG REQUIRED)

add_library(mv_codec STATIC
  src/codec/probe.cpp
  src/codec/decode.cpp
  src/codec/jpeg.cpp
  src/codec/png.cpp
  src/codec/bmp.cpp
  src/codec/dib.cpp
  src/codec/dib.h
  src/codec/anim.cpp
  src/codec/anim.h
  src/codec/apng.cpp
  src/codec/apng.h
  src/codec/gif.cpp
  src/codec/webp.cpp
  src/codec/tiff.cpp
  src/codec/ico.cpp
  src/codec/card.cpp
  src/codec/heif.cpp
  src/codec/avif.cpp
  src/codec/raw.cpp
  src/codec/raw_internal.h
  src/codec/exif.cpp
  src/codec/exif.h
  src/codec/orient.cpp
  src/codec/orient.h
  src/codec/orientation.h
  src/codec/os_decode_mac.cpp
  src/codec/pdf_mac.cpp
  src/codec/zip.cpp
  src/codec/zip.h
  src/codec/xml.cpp
  src/codec/xml.h
  src/codec/text.cpp
  src/codec/text.h
  src/codec/doclayout.cpp
  src/codec/doclayout.h
  src/codec/fonts.h
  src/codec/docx.cpp
  src/codec/pptx.cpp
  src/codec/fonts_mac.cpp
  src/codec/os_decode.h
  src/codec/crash_test_hook.cpp
  src/codec/crash_test_hook.h
  src/codec/format.h
  src/codec/raster.h
  src/codec/decode.h
)
target_link_libraries(mv_codec
  PUBLIC mv_core
  PRIVATE JPEG::JPEG ${MV_SPNG_TARGET} GIF::GIF WebP::webp WebP::webpdemux
          TIFF::TIFF ${MV_HEIF_TARGET} ${MV_AVIF_TARGET} libraw::raw_r
          # PDF (codec/pdf_mac.cpp): the system renderer.
          "-framework CoreGraphics" "-framework CoreFoundation"
          # DOCX (codec/docx.cpp, text.cpp, zip.cpp). fonts_mac.cpp finds the file
          # through CoreText; image/pipeline.cpp reads the bytes.
          Freetype::Freetype harfbuzz::harfbuzz ZLIB::ZLIB "-framework CoreText")
add_library(mv::codec ALIAS mv_codec)
target_link_libraries(mv_codec PRIVATE mv_raw_openmp)

# ---------------------------------------------------------------------------
# mv_io — portable io/dir.h + io/file.h (PR 18, folded-in PR 4 — docs/design/12
# 2026-09-17). dir_mac.cpp uses FSEvents for the watch; dir_win.cpp/file.cpp
# stay Windows-only.
# ---------------------------------------------------------------------------
add_library(mv_io STATIC
  src/io/dir_mac.cpp
  src/io/dir_tree.cpp
  # docs/plans/index-watcher.md: Local search's roots, through watch_tree.
  src/io/tree_watch.h
  src/io/tree_watch_mac.cpp
  src/io/file_mac.cpp
  src/io/replace_mac.cpp
  src/io/replace.h
  # #605: one signature, checked by the OS's crypto.
  src/io/signature_check.h
  src/io/signature_check_mac.cpp
  src/io/paths_mac.cpp
  # #612: Settings -> Storage, what MediaViewer keeps on disk.
  src/io/storage.cpp
  src/io/storage.h
  src/io/dir.h
  src/io/media_extensions.h
  src/io/file.h
  src/io/paths.h
  # Milestone G (docs/design/18): verified copy (also F8 across volumes) and the file
  # and volume ports Import reaches through the add-on host table.
  src/io/content_hash.cpp
  src/io/content_hash.h
  src/io/file_port.cpp
  src/io/rename_stop.cpp
  src/io/rename_stop.h
  src/io/file_port.h
  src/io/file_port_mac.cpp
  src/io/child_process.h
  src/io/child_process_posix.cpp
  src/io/verified_copy.cpp
  src/io/verified_copy.h
  src/io/volume.h
  src/io/volume_mac.cpp
  # docs/design/06 "Place": the place database is read in place.
  src/io/mapped_file.h
  src/io/mapped_file_posix.cpp
)
find_package(blake3 CONFIG REQUIRED)
target_link_libraries(mv_io PUBLIC mv_core PRIVATE "-framework CoreServices" "-framework Security"
  "-framework CoreFoundation" "-framework DiskArbitration" BLAKE3::blake3)
add_library(mv::io ALIAS mv_io)
include("${CMAKE_CURRENT_LIST_DIR}/geo.cmake")

# ---------------------------------------------------------------------------
# mv_image — colour (LCMS) + PR 17's decode entrypoint + Metal upload +
# PR 18's JPEG-512 thumbnail cache (folded-in PR 4). upload.cpp/gpu_image.h
# stay Windows-only (D3D11); the Mac uses the _mac twins (docs/design/12
# 2026-09-17). The thumbnail cache is shared by both hosts: thumb_store.cpp
# (the SQLite index, issue #168), thumb_pixels.cpp (decode + box-fit) and
# thumb.cpp (the JPEG encode), issue #170.
# ---------------------------------------------------------------------------
find_package(lcms2 CONFIG REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

add_library(mv_image STATIC
  src/image/colour.cpp
  src/image/linear.cpp
  src/image/linear.h
  src/image/half.h
  src/image/pipeline.cpp
  src/image/pipeline_mac.cpp
  src/image/histogram64.cpp
  src/image/histogram64.h
  src/image/upload_mac.mm
  src/image/thumb.cpp
  src/image/sensitive_blur.cpp
  src/image/thumb_pixels.cpp
  src/image/thumb_store.cpp
  src/image/page_thumbs.cpp
  src/image/page_thumbs.h
  src/image/colour.h
  src/image/pipeline.h
  src/image/pipeline_mac.h
  src/image/upload_mac.h
  src/image/gpu_image_mac.h
  src/image/thumb.h
)
target_link_libraries(mv_image PUBLIC mv_codec mv_gfx mv_io
  PRIVATE lcms2::lcms2 unofficial::sqlite3::sqlite3)
add_library(mv::image ALIAS mv_image)

# ---------------------------------------------------------------------------
# mv_player -- demux, decode, A/V clock, transport (PR 19, docs/design/05 + docs/design/15).
# The same portable TUs as the Windows target; the D9 host files are the Metal /
# VideoToolbox / Core Audio twins: hwdecode_mac.mm, frame_ring_mac.mm,
# audio_mac.cpp. FFmpeg is LGPL and dynamic-link only (CLAUDE.md), so it comes
# from the arm64-osx-dynamic triplet:
#   vcpkg install --triplet arm64-osx-dynamic \
#     "ffmpeg[core,avcodec,avformat,avfilter,swresample,swscale,dav1d,webp]"
# (add the `ffmpeg` feature if you want the CLI for tools/testmedia clips).
# ---------------------------------------------------------------------------
list(APPEND CMAKE_MODULE_PATH "${MV_VCPKG_DYNAMIC_PREFIX}/share/ffmpeg")
set(ENV{PKG_CONFIG_PATH}
    "${MV_VCPKG_DYNAMIC_PREFIX}/lib/pkgconfig:${MV_VCPKG_DYNAMIC_PREFIX}/debug/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
find_package(FFMPEG REQUIRED)

add_library(mv_player STATIC
  src/player/demux.cpp
  src/player/video_decode.cpp
  src/player/frame_ring.cpp
  src/player/frame_ring_mac.mm
  src/player/video_source.cpp
  src/player/media_source.cpp
  src/player/hwdecode_mac.mm       # D9: the only player/ file that names CoreVideo/Metal decode
  src/player/audio_decode.cpp
  src/player/av_clock.cpp
  src/player/audio_mac.cpp         # D9: the only player/ file that names Core Audio
  src/player/transport.cpp
  src/player/resume_store.cpp
  src/player/presenter.cpp
  src/player/container_probe.cpp
  src/player/poster.cpp
  src/player/media_source.h
  src/player/playback_hold.h
  src/player/video_source.h
  src/player/audio_sink.h
  src/player/audio_block.h
  src/player/av_clock.h
  src/player/presenter.h
  src/player/transport.h
  src/player/resume_store.h
  src/player/container_probe.h
  src/player/poster.h
  src/player/video_internal.h
)
# SYSTEM so FFmpeg's own headers do not trip -Werror; ours stay fully checked.
target_include_directories(mv_player SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(mv_player PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(mv_player
  PUBLIC mv_core mv_gfx
  PRIVATE mv_codec mv_io ${FFMPEG_LIBRARIES}
          "-framework Foundation" "-framework Metal" "-framework CoreVideo"
          "-framework CoreMedia" "-framework VideoToolbox" "-framework AudioToolbox"
          "-framework CoreAudio" "-framework CoreFoundation")
add_library(mv::player ALIAS mv_player)

# ---------------------------------------------------------------------------
# mv_meta_parse -- #290 (docs/design/06 "Beyond Exiv2"): the portable, bounds-checked
# readers for C2PA / JUMBF, PNG text chunks, raw XMP, ICC and container items, and the
# generator table. Bytes in, rows out: no Exiv2, no FFmpeg, no platform header (D9),
# so the libFuzzer harnesses (tools/fuzz/fuzz_meta_*.cpp) link it alone.
# ---------------------------------------------------------------------------
add_library(mv_meta_parse STATIC
  src/meta/parse_common.cpp
  src/meta/c2pa.cpp
  src/meta/c2pa_parse.h
  src/meta/c2pa_verify.cpp
  src/meta/c2pa_verify.h
  src/meta/c2pa_trust_list.cpp
  src/meta/c2pa_trust_list.inc
  src/meta/c2pa_interim_list.inc
  src/meta/containers.cpp
  src/meta/xmp_raw.cpp
  src/meta/generators.cpp
  src/meta/probe.cpp
  src/meta/gpmf.cpp
  src/meta/strip.cpp
  src/meta/strip.h
  src/meta/telemetry.h
  src/meta/probe.h
  src/meta/parse.h
  src/meta/parse_util.h
  src/meta/generators.h
)
target_link_libraries(mv_meta_parse
  PUBLIC mv_core
  PRIVATE mv_codec ZLIB::ZLIB)

# ---------------------------------------------------------------------------
# mv_meta -- PR 9 metadata read model (docs/design/06): Exiv2 for EXIF / IPTC / XMP and
# maker notes, libavformat for container and per-stream facts. Exiv2 is GPL-2.0
# and dynamic-link only (CLAUDE.md "Licensing"), so it comes from the
# arm64-osx-dynamic triplet with FFmpeg. meta sits beside player/image in the
# module graph: it depends on codec + io + core and on neither of them.
# ---------------------------------------------------------------------------
find_package(exiv2 CONFIG REQUIRED)

add_library(mv_meta STATIC
  src/meta/read.cpp
  src/meta/probe_file.cpp
  src/meta/location.cpp
  src/meta/location.h
  src/meta/still.cpp
  src/meta/carried.cpp
  src/meta/clip.cpp
  src/meta/af.cpp
  src/meta/format.cpp
  src/meta/location_edit.cpp
  src/meta/tables.cpp
  src/meta/fields.cpp
  src/meta/sidecar.cpp
  src/meta/write.cpp
  src/meta/search.cpp
  src/meta/meta_cache.cpp
  src/meta/tag_index.cpp
  src/meta/privacy.cpp
  src/meta/privacy.h
  src/meta/write.h
  src/meta/search.h
  src/meta/meta_cache.h
  src/meta/tag_index.h
  src/meta/tables.h
  src/meta/meta.h
  src/meta/af.h
  src/meta/internal.h
)
target_include_directories(mv_meta SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(mv_meta PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(mv_meta
  PUBLIC mv_core
  PRIVATE mv_meta_parse mv_codec mv_io Exiv2::exiv2lib unofficial::sqlite3::sqlite3 ${FFMPEG_LIBRARIES})
add_library(mv::meta ALIAS mv_meta)

# ---------------------------------------------------------------------------
# mv_edit -- PR 10 (docs/design/07): the EditStack and its geometry ops, the
# full-resolution CPU evaluation for export, lossless JPEG rotate / flip /
# MCU-aligned crop on libjpeg's coefficient API, and the JPEG / PNG export
# encoders. Pure C++ over codec + io + core: no GPU, no platform header (D9);
# the preview is the blit's output -> source map (gfx/blit*.h).
# PR 11: colour adjusts, the one-source kernel both blits paste in
# (gfx/adjust_kernel.h), the
# full-resolution bake over the FP16 working image, the histogram.
# ---------------------------------------------------------------------------
add_library(mv_edit STATIC
  src/edit/adjust.cpp
  src/edit/clip_look.cpp
  src/edit/clip_look.h
  src/edit/clip_auto_light.cpp
  src/edit/clip_auto_light.h
  src/edit/adjust.h
  src/edit/auto_adjust.cpp
  src/edit/adjust_size.h
  src/edit/auto_tone.cpp
  src/edit/auto_tone.h
  src/edit/bake.cpp
  src/edit/detail.cpp
  src/edit/eyes.cpp
  src/edit/eye_state.cpp
  src/edit/prompt.cpp
  src/edit/bake.h
  src/edit/histogram.cpp
  src/edit/histogram.h
  src/edit/edit_stack.cpp
  src/edit/edit_stack.h
  src/edit/geometry.cpp
  src/edit/geometry.h
  src/edit/lossless_jpeg.cpp
  src/edit/lossless_jpeg.h
  src/edit/encode.cpp
  src/edit/encode.h
  src/edit/export.cpp
  src/edit/export.h
  src/edit/metadata_policy.h
)
target_link_libraries(mv_edit
  PUBLIC mv_core mv_codec mv_image
  PRIVATE JPEG::JPEG ${MV_SPNG_TARGET})
add_library(mv::edit ALIAS mv_edit)

# ---------------------------------------------------------------------------
# mv_clip -- PR 13 / 14 (docs/design/08): two-path trim, extract & remux, the clip
# job queue. The same sources as Windows; the encode port's Mac half lists
# VideoToolbox (hwencode_mac.cpp). FFmpeg dynamic and LGPL, as for mv_player.
# ---------------------------------------------------------------------------
add_library(mv_clip STATIC
  src/edit/clip.h
  src/edit/clip_internal.h
  src/edit/clip_common.cpp
  src/edit/clip_copy.cpp
  src/edit/clip_encode.cpp
  src/edit/clip_pixels.h
  src/edit/clip_sample.cpp
  src/edit/clip_sound_write.cpp
  src/edit/clip_audio_enc.cpp
  src/edit/clip_convert.cpp
  src/edit/clip_convert.h
  src/edit/clip_picture_io.cpp
  src/edit/clip_look_run.cpp
  src/edit/clip_sample.h
  src/edit/clip_run.cpp
  src/edit/clip_jobs.cpp
  src/edit/clip_jobs.h
  src/edit/clip_wire.cpp
  src/edit/clip_wire.h
  src/edit/clip_helper.cpp
  src/edit/clip_helper.h
  src/edit/hwencode.h
  src/edit/hwencode_mac.cpp
)
target_include_directories(mv_clip SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(mv_clip PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(mv_clip
  PUBLIC mv_core mv_io
  PRIVATE mv_edit ${FFMPEG_LIBRARIES})
add_library(mv::clip ALIAS mv_clip)

# MediaViewerClipJob -- encode and decode jobs out of process (docs/design/12
# 2026-09-25). Beside mediaviewer_lab; macpack.py puts it in Contents/Helpers.
add_executable(MediaViewerClipJob tools/clipjob/main.cpp)
target_link_libraries(MediaViewerClipJob PRIVATE mv_clip mv_image)
# Issue #835: the server's small JPEGs (--thumb), through the viewer's own still pipeline.
target_compile_definitions(MediaViewerClipJob PRIVATE MV_CLIPJOB_THUMBS=1)
target_include_directories(MediaViewerClipJob PRIVATE src)

# ---------------------------------------------------------------------------
# Milestone G: the add-on host (in the app) and the Import add-on
# (libmv_import.dylib, packed and signed separately; never in the app bundle).
# ---------------------------------------------------------------------------
find_package(unofficial-sodium CONFIG REQUIRED)
set(MV_SQLITE_TARGET unofficial::sqlite3::sqlite3)
set(MV_SODIUM_TARGET unofficial-sodium::sodium)
include("${CMAKE_CURRENT_LIST_DIR}/import.cmake")
# docs/design/25 §9 A (PR 57): Lua and the script runtime.
include("${CMAKE_CURRENT_LIST_DIR}/script.cmake")
# The Places add-on (docs/design/27): libmv_places.dylib in build/addons/places,
# packed and signed separately; never in the app bundle.
include("${CMAKE_CURRENT_LIST_DIR}/places.cmake")
# The Driftwire add-on (docs/design/28): libmv_driftwire.dylib in
# build/addons/driftwire, packed and signed separately; never in the app bundle.
include("${CMAKE_CURRENT_LIST_DIR}/driftwire.cmake")
# The Phone access add-on (docs/plans/phone-access-addon.md): libmv_phone_access.dylib
# in build/addons/phone-access, packed and signed separately; never in the app bundle.
include("${CMAKE_CURRENT_LIST_DIR}/phone.cmake")
# Another desktop opens the host's drives (docs/plans/desktop-client.md): part of the app.
include("${CMAKE_CURRENT_LIST_DIR}/remote.cmake")
# Albums (docs/plans/albums.md): part of the app.
include("${CMAKE_CURRENT_LIST_DIR}/album.cmake")

# Milestone H: host table v2's pixels (src/abi/addon_media.h) over the still
# pipeline, the clip sampler and the JPEG-512 cache. In the app; knows no
# add-on. The AI pack itself is cmake/ai.cmake.
add_library(mv_addon_media STATIC src/abi/addon_media.cpp src/abi/addon_media.h src/addon/media.h)
target_include_directories(mv_addon_media PUBLIC src src/abi/include)
target_link_libraries(mv_addon_media PUBLIC mv_core mv_io PRIVATE mv_addon mv_image mv_clip mv_edit mv_meta)  # mv_addon: #833 blurred moment tiles

# Milestone H: the AI pack (libmv_ai.dylib, arm64, packed and signed
# separately; never in the app bundle). cmake/ai.cmake.
# ORT ships no x86_64 macOS build: an Intel build defines no AI targets at
# all (the Intel leg of the universal release links x64 dependencies only).
if(MV_MAC_VCPKG_ARCH STREQUAL "arm64")
  include("${CMAKE_CURRENT_LIST_DIR}/ai.cmake")
  include("${CMAKE_CURRENT_LIST_DIR}/mobile.cmake")
  # The desktop half of the phone's parity test (tools/ios/run-parity.sh).
  add_executable(mv_mobile_parity_desktop "${CMAKE_SOURCE_DIR}/tools/ios/mobile_parity_desktop.mm")
  target_link_libraries(mv_mobile_parity_desktop PRIVATE mv_ai_engine mv_infer mv_addon mv_addon_media mv_meta mv_io mv_places_engine mv_geo_open mv_geo ${MV_SODIUM_TARGET}
    unofficial::sqlite3::sqlite3 "-framework Foundation" "-framework CoreGraphics" "-framework ImageIO"
    "-framework UniformTypeIdentifiers" "-framework AVFoundation" "-framework CoreMedia")
  target_include_directories(mv_mobile_parity_desktop SYSTEM PRIVATE "${MV_ORT_INCLUDE}")
  set_target_properties(mv_mobile_parity_desktop PROPERTIES OSX_ARCHITECTURES "arm64")
  # Enhance (#297): its own add-on over the AI pack's model downloader.
  include("${CMAKE_CURRENT_LIST_DIR}/enhance.cmake")
endif()

# playprobe -- headless pipeline check (tools/playprobe): decoder actually used,
# presenter counters, drift slope. Not shipped.
add_executable(playprobe tools/playprobe/main_mac.mm)
target_link_libraries(playprobe PRIVATE mv_player mv_core "-framework Foundation" "-framework Metal")
target_include_directories(playprobe PRIVATE src)

# ---------------------------------------------------------------------------
# mv_canvas — pan/zoom camera + springs (docs/design/03: omega=18, zeta=1). Zero
# platform dependency; identical to the Windows target's source.
# ---------------------------------------------------------------------------
add_library(mv_canvas STATIC
  src/canvas/camera.cpp
  src/canvas/document_scroll.cpp
  src/canvas/camera.h
  src/canvas/spring.h
)
target_link_libraries(mv_canvas PUBLIC mv_core)
add_library(mv::canvas ALIAS mv_canvas)

# ---------------------------------------------------------------------------
# mv_shell — browse_index, the wrapping next/prev/first/last/skip arithmetic
# behind PR 18's folded-in PR 4/6 navigation (docs/design/16-commands.md's Browse
# table). Zero platform dependency on purpose, so it is unit-testable without
# the AppKit glue that drives it (main_mac.mm).
# ---------------------------------------------------------------------------
add_library(mv_shell STATIC
  src/shell/browse_index.cpp
  src/shell/browse_index.h
  src/shell/browse_path.h
  # docs/design/16 "Folder navigation" / "Drag and drop into folders": Back /
  # Forward, what a drop becomes, and the copy / move worker (shared with Windows).
  src/shell/browse_history.h
  src/shell/file_drop.h
  src/shell/file_transfer.cpp
  src/shell/file_transfer.h
  # The one key router and command table, shared with Windows (docs/design/16): the
  # Mac host translates NSEvents to `key` at the edge, exactly as main.cpp
  # translates virtual keys. Pure C++, no platform header.
  src/shell/command_table.cpp
  src/shell/commands.h
  src/shell/keymap.cpp
  src/shell/keymap.h
  src/shell/key_router.cpp
  src/shell/key_router.h
  # PR 9: date-taken sort and the metadata cache (both portable).
  src/io/sort_order.cpp
  src/io/sort_order.h
  src/shell/meta_store.cpp
  src/shell/meta_store.h
  # PR 12: the write queue behind the rating keys and the comment field.
  src/shell/meta_writer.cpp
  src/shell/meta_trust.cpp
  src/shell/meta_trust.h
  src/shell/meta_writer.h
  # Issue #72: files the viewer shows but must never change (a Photos library).
  src/shell/write_guard.cpp
  src/shell/write_guard.h
  # docs/design/26: the Photos library backup engine (portable; PhotoKit is the host's).
  src/shell/photos_backup.cpp
  src/shell/photos_backup.h
  # A copy gets the place and date the library knows and it lacks (meta/write.h).
  src/shell/photos_backup_complete.cpp
  src/shell/photos_backup_complete.h
  # Check library: the backup's index is the Import add-on's, through mv.import.1.
  src/shell/photos_backup_library.cpp
  src/shell/photos_backup_library.h
  src/shell/photos_backup_server.cpp
  src/shell/photos_backup_server.h
  # PR 10: per-item edit stacks, crop mode, the lossless-write / export jobs.
  src/shell/edit_session.cpp
  src/shell/edit_session.h
  # Issue #614: ⌘P's paper layout (fit / fill, the contact sheet).
  src/shell/print_layout.cpp
  src/shell/print_layout.h
  # Text in images (Vision is the host's, shell/text_recognition_mac.mm).
  src/shell/text_in_image.cpp
  src/shell/text_in_image.h
  src/shell/text_select.cpp
  src/shell/text_select.h
  src/shell/edit_workspace.cpp
  src/shell/edit_workspace.h
  src/shell/compare_source.h
  src/shell/video_timeline.cpp
  src/shell/video_timeline.h
  src/shell/edit_view.h
  # PR 11: the adjust pane's state (readiness, tokens, histogram), shared.
  src/shell/adjust_pane.cpp
  src/shell/adjust_pane.h
  # Slice 7: the Remove brush's strokes and mask, shared.
  src/shell/remove_brush.cpp
  src/shell/remove_brush.h
  # docs/plans/edit-refresh.md S4a: the brush's committed strokes as a tint texture.
  src/shell/brush_mask.cpp
  src/shell/brush_mask.h
  # docs/plans/edit-refresh.md S8: the Faces tool's cards and boxes.
  src/shell/faces_tool.cpp
  src/shell/faces_tool.h
  # PR 13 / 14: trim mode and the clip tools (shared with Windows), and the
  # clip job queue + keyframe index behind the Windows ABI, reused as is.
  src/shell/trim_state.cpp
  src/shell/trim_state.h
  src/abi/clip_session.cpp
  src/abi/clip_session.h
  # PR 15: recent folders (Dock menu), copy-path text, shared with Windows.
  src/shell/os_integration.cpp
  src/shell/os_integration.h
)
target_include_directories(mv_shell PUBLIC src/abi/include)
target_link_libraries(mv_shell PUBLIC mv_core mv_io mv_meta mv_edit mv_addon mv_script mv_addon_media mv_clip
  PRIVATE ${MV_SQLITE_TARGET})
add_library(mv::shell ALIAS mv_shell)

find_package(imgui CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# MediaViewerChrome — PR 18's SwiftUI command bar, hosted in the AppKit
# window (docs/design/10, docs/design/15: "the canvas is not ported to SwiftUI"; command
# bar and window chrome only). Its own SwiftPM package
# (src.swift/MediaViewerChrome), built via `swift build` rather than folded
# into this file's C++ target graph — CMake only invokes it and links the
# result. `-emit-objc-header-path` produces MediaViewerChrome-Swift.h, which
# src/shell/main_mac.mm imports for `MVChromeHost`. The bridge runs the
# other direction too: mv_chrome_fit()/mv_chrome_one_to_one() (the C
# symbols CommandBarView.swift calls) are defined in main_mac.mm itself and
# resolved at mediaviewer_lab's own final link — MediaViewerChrome does not
# link against mediaviewer_lab, only the reverse.
#
# Confirmed on a real toolchain (2026-09-17, Swift 6.3.3/arm64-apple-macosx):
# `swift build -c release` on this Swift version uses the Xcode-style "Swift
# Build" backend, not classic SwiftPM — it ignores an absolute
# `-emit-objc-header-path` and instead writes the umbrella ObjC header to
# `<build-path>/out/Intermediates.noindex/GeneratedModuleMaps/*-Swift.h` and
# the static lib to `<build-path>/out/Products/Release/*.a`. That layout is
# this toolchain's, not a stable contract — the wrapper script below finds
# the real output and copies it to the flat path the rest of this file (and
# main_mac.mm's `#import`) expects, so a different Swift toolchain's layout
# doesn't silently break the import path again.
set(MV_SWIFT_CHROME_DIR "${CMAKE_SOURCE_DIR}/src.swift/MediaViewerChrome")
set(MV_SWIFT_CHROME_BUILD_DIR "${CMAKE_BINARY_DIR}/swift-chrome")
set(MV_SWIFT_CHROME_HEADER "${MV_SWIFT_CHROME_BUILD_DIR}/MediaViewerChrome-Swift.h")
set(MV_SWIFT_CHROME_LIB "${MV_SWIFT_CHROME_BUILD_DIR}/release/libMediaViewerChrome.a")
set(MV_SWIFT_CHROME_COLLECT "${CMAKE_SOURCE_DIR}/cmake/collect-swift-chrome.sh")
file(GLOB MV_SWIFT_CHROME_SOURCES CONFIGURE_DEPENDS
  "${MV_SWIFT_CHROME_DIR}/Sources/MediaViewerChrome/*.swift"
  "${MV_SWIFT_CHROME_DIR}/Sources/MVChromeBridge/include/*.h")

add_custom_command(
  OUTPUT "${MV_SWIFT_CHROME_LIB}" "${MV_SWIFT_CHROME_HEADER}"
  COMMAND swift build -c release
          --package-path "${MV_SWIFT_CHROME_DIR}"
          --build-path "${MV_SWIFT_CHROME_BUILD_DIR}"
          -Xswiftc -emit-objc-header-path -Xswiftc "${MV_SWIFT_CHROME_HEADER}"
  COMMAND /bin/sh "${MV_SWIFT_CHROME_COLLECT}"
          "${MV_SWIFT_CHROME_BUILD_DIR}" "${MV_SWIFT_CHROME_HEADER}" "${MV_SWIFT_CHROME_LIB}"
  DEPENDS
    "${MV_SWIFT_CHROME_DIR}/Package.swift"
    ${MV_SWIFT_CHROME_SOURCES}
    "${MV_SWIFT_CHROME_COLLECT}"
  COMMENT "swift build: MediaViewerChrome (PR 18 command bar)"
  VERBATIM)
add_custom_target(mv_swift_chrome_build
  DEPENDS "${MV_SWIFT_CHROME_LIB}" "${MV_SWIFT_CHROME_HEADER}")

# The AppKit host, built twice from the same sources: mediaviewer_lab (the
# PR 16 instrument frametime drives, a bare binary) and MediaViewer (PR 20,
# the executable inside MediaViewer.app, with MV_APP_BUNDLE and, given a key,
# Sparkle).
# PR 11 (docs/design/10: Mac crash reporting, owed since old PR 17): Crashpad, out of
# process, with the Windows host's privacy scrub. Crashpad is Apache-2.0 and
# static, from the root manifest's arm64-osx install like the permissive codecs.
find_package(crashpad CONFIG REQUIRED)

set(MV_MAC_HOST_SOURCES
  src/shell/main_mac.mm
  src/shell/crash_reporter_mac.mm
  src/shell/crash_reporter_mac.h
  src/shell/minidump_scrub.cpp
  src/shell/minidump_scrub.h
  src/shell/present_lab_mac.mm
  src/shell/present_lab_mac.h
  src/shell/install_from_dmg_mac.mm
  src/shell/install_from_dmg_mac.h
  src/shell/media_kind.h
  src/shell/input_state.h
  src/shell/folder_model_mac.cpp
  src/shell/folder_model_mac.h
  src/shell/photos_items_mac.mm
  src/shell/photos_items_mac.h
  src/shell/photos_backup_mac.mm
  src/shell/photos_backup_mac.h
  # Milestone G: add-ons (Settings > Add-ons, the Import chrome's host side).
  src/shell/addons_mac.mm
  src/shell/addons_mac.h
  # docs/design/25 PRs 58-59: screens and slots, the registry behind the bridge.
  src/shell/slots_mac.mm
  # docs/plans/self-hosted.md "Tray": the host's rows in the menu-bar item.
  src/abi/host_tray_glue.cpp
  src/abi/host_tray_glue.h
  # docs/design/23: Final Cut Pro on / off (the agent and extension in the bundle).
  src/shell/fcp_mac.mm
  src/shell/present_busy.h
  # Text in images: the Vision half of shell/text_in_image.h's port.
  src/shell/text_recognition_mac.mm
  src/shell/text_recognition_mac.h
  # docs/plans/desktop-client.md §6a: a paired server's SMB shares in the Finder (NetFS).
  src/shell/lan_share_mac.mm
  src/shell/lan_share_mac.h
  # Albums (docs/plans/albums.md): mv_albums_*, portable, the same file as Windows' core.
  src/abi/album_abi.cpp
)
set_source_files_properties(
  src/shell/main_mac.mm
  src/shell/crash_reporter_mac.mm
  src/shell/present_lab_mac.mm
  src/shell/addons_mac.mm
  src/shell/slots_mac.mm
  src/shell/fcp_mac.mm
  src/shell/install_from_dmg_mac.mm
  src/shell/text_recognition_mac.mm
  src/shell/lan_share_mac.mm
  PROPERTIES COMPILE_FLAGS "-fobjc-arc")

function(mv_mac_host target)
  add_executable(${target} ${MV_MAC_HOST_SOURCES})
  add_dependencies(${target} mv_swift_chrome_build)
  target_link_libraries(${target} PRIVATE
    mv_gfx
    mv_image
    mv_canvas
    mv_shell
    # Only the server menu's objects (host_tray, self_host): the rest of
    # Phone access is the add-on's.
    mv_phone
    mv_remote
    mv_album_store
    mv_io
    mv_player
    imgui::imgui
    crashpad::crashpad
    "${MV_SWIFT_CHROME_LIB}"
    "-framework Foundation"
    "-framework AppKit"
    "-framework Metal"
    "-framework QuartzCore"
    "-framework CoreServices"
    "-framework DiskArbitration"
    "-framework NetFS"  # §6a: the server's shares in the Finder (shell/lan_share_mac.mm)
    "-framework UniformTypeIdentifiers"
    "-framework MediaPlayer"  # PR 15: Now Playing / MPRemoteCommandCenter
    # docs/design/26: the Photos library as a folder and its backup (shell/photos_items_mac.mm).
    "-framework Photos"
    "-framework AVFoundation"
    "-framework ImageIO"
    "-framework SwiftUI"
    "-framework Combine"
    # PR 11: Crashpad's macOS client (audit tokens, IOKit registry reads) and
    # the computer name for the scrub's identity list.
    "-framework SystemConfiguration"
    "-framework IOKit"
    "-framework Security"
    "-framework ServiceManagement"  # docs/design/23: the FCP search agent (SMAppService)
    "-framework Vision"  # text in images (shell/text_recognition_mac.mm), on device
    "-framework UserNotifications"  # #452: add-on notices (AddonNotices.swift, shell/addons_mac.mm)
    bsm)
  target_include_directories(${target} PRIVATE src "${MV_SWIFT_CHROME_BUILD_DIR}"
    "${MV_SWIFT_CHROME_DIR}/Sources/MVChromeBridge/include")
  # Same string Windows reads from VERSIONINFO (CMakeLists.txt project(VERSION)).
  target_compile_definitions(${target} PRIVATE MV_APP_VERSION="${PROJECT_VERSION}")
endfunction()

mv_mac_host(mediaviewer_lab)
add_dependencies(mediaviewer_lab MediaViewerClipJob)

# ---------------------------------------------------------------------------
# Milestone G: Import.bundle, the Import add-on's SwiftUI chrome. Built beside
# libmv_import.dylib in build/addons/import and packed (signed, notarized) by
# tools/package/addon-pack.py -- never copied into MediaViewer.app.
# ---------------------------------------------------------------------------
set(MV_IMPORT_CHROME_DIR "${CMAKE_SOURCE_DIR}/src.swift/ImportChrome")
set(MV_IMPORT_CHROME_BUILD "${CMAKE_BINARY_DIR}/swift-import-chrome")
set(MV_IMPORT_BUNDLE "${CMAKE_BINARY_DIR}/addons/import/Import.bundle")
file(GLOB MV_IMPORT_CHROME_SOURCES CONFIGURE_DEPENDS
  "${MV_IMPORT_CHROME_DIR}/Sources/ImportChrome/*.swift"
  "${MV_IMPORT_CHROME_DIR}/Sources/CImportApi/include/*.h")
add_custom_command(
  OUTPUT "${MV_IMPORT_BUNDLE}/Contents/MacOS/Import"
  COMMAND swift build -c release
          --package-path "${MV_IMPORT_CHROME_DIR}"
          --build-path "${MV_IMPORT_CHROME_BUILD}"
  COMMAND /bin/sh "${CMAKE_SOURCE_DIR}/cmake/make-import-bundle.sh"
          "${MV_IMPORT_CHROME_BUILD}" "${MV_IMPORT_BUNDLE}" "${MV_IMPORT_VERSION}"
  DEPENDS
    "${MV_IMPORT_CHROME_DIR}/Package.swift"
    ${MV_IMPORT_CHROME_SOURCES}
    "${CMAKE_SOURCE_DIR}/src/abi/include/mediaviewer/mediaviewer_import.h"
    "${CMAKE_SOURCE_DIR}/cmake/make-import-bundle.sh"
  COMMENT "swift build: Import.bundle (Milestone G add-on chrome)"
  VERBATIM)
add_custom_target(mv_import_chrome ALL DEPENDS "${MV_IMPORT_BUNDLE}/Contents/MacOS/Import" mv_import)

# ---------------------------------------------------------------------------
# Milestone H: AI.bundle, the AI pack's SwiftUI chrome (docs/design/17): the search
# panel and the Settings -> Local search management view, principal class
# MVAIChrome. Built beside libmv_ai.dylib in build/addons/ai (cmake/ai.cmake)
# and packed with it by tools/package/addon-pack.py -- never copied into
# MediaViewer.app. The pack is arm64 only; the chrome itself builds anywhere
# (CI's mac-chrome job compiles it), and joins `all` only where mv_ai exists.
# ---------------------------------------------------------------------------
set(MV_AI_CHROME_DIR "${CMAKE_SOURCE_DIR}/src.swift/AIChrome")
set(MV_AI_CHROME_BUILD "${CMAKE_BINARY_DIR}/swift-ai-chrome")
set(MV_AI_BUNDLE "${CMAKE_BINARY_DIR}/addons/ai/AI.bundle")
if(DEFINED MV_AI_VERSION)
  set(MV_AI_CHROME_VERSION "${MV_AI_VERSION}")
else()
  set(MV_AI_CHROME_VERSION "1.0.0")
endif()
file(GLOB MV_AI_CHROME_SOURCES CONFIGURE_DEPENDS
  "${MV_AI_CHROME_DIR}/Sources/AIChrome/*.swift"
  "${MV_AI_CHROME_DIR}/Sources/CAiApi/include/*.h")
add_custom_command(
  OUTPUT "${MV_AI_BUNDLE}/Contents/MacOS/AI"
  COMMAND swift build -c release
          --package-path "${MV_AI_CHROME_DIR}"
          --build-path "${MV_AI_CHROME_BUILD}"
  COMMAND /bin/sh "${CMAKE_SOURCE_DIR}/cmake/make-import-bundle.sh"
          "${MV_AI_CHROME_BUILD}" "${MV_AI_BUNDLE}" "${MV_AI_CHROME_VERSION}"
          AIChrome AI org.mediaviewer.addon.ai MVAIChrome
  DEPENDS
    "${MV_AI_CHROME_DIR}/Package.swift"
    ${MV_AI_CHROME_SOURCES}
    "${CMAKE_SOURCE_DIR}/src/abi/include/mediaviewer/mediaviewer_ai.h"
    "${CMAKE_SOURCE_DIR}/src/abi/include/mediaviewer/mediaviewer_addon.h"
    "${CMAKE_SOURCE_DIR}/cmake/make-import-bundle.sh"
  COMMENT "swift build: AI.bundle (Milestone H add-on chrome)"
  VERBATIM)
if(TARGET mv_ai)
  add_custom_target(mv_ai_chrome ALL DEPENDS "${MV_AI_BUNDLE}/Contents/MacOS/AI" mv_ai)
else()
  add_custom_target(mv_ai_chrome DEPENDS "${MV_AI_BUNDLE}/Contents/MacOS/AI")
endif()

add_custom_command(TARGET mediaviewer_lab POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/assets/fonts/CozetteVector.ttf"
          "$<TARGET_FILE_DIR:mediaviewer_lab>/CozetteVector.ttf"
  COMMENT "Copy CozetteVector.ttf beside mediaviewer_lab")

# PR 11: crashpad_handler runs out of process. Beside mediaviewer_lab for the
# lab; macpack.py puts it in MediaViewer.app/Contents/Helpers.
set(MV_CRASHPAD_HANDLER "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/tools/crashpad/crashpad_handler")
if(EXISTS "${MV_CRASHPAD_HANDLER}")
  add_custom_command(TARGET mediaviewer_lab POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MV_CRASHPAD_HANDLER}" "$<TARGET_FILE_DIR:mediaviewer_lab>/crashpad_handler"
    # vcpkg installs the handler without +x; crash_reporter_mac.mm requires X_OK.
    COMMAND chmod 755 "$<TARGET_FILE_DIR:mediaviewer_lab>/crashpad_handler"
    COMMENT "Copy crashpad_handler beside mediaviewer_lab")
else()
  message(WARNING "crashpad_handler not found at ${MV_CRASHPAD_HANDLER}; "
                  "the lab and MediaViewer.app will run without native crash reporting")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/darwin-app.cmake")

add_executable(mv_frametime
  tools/frametime/main_mac.cpp
)
target_link_libraries(mv_frametime PRIVATE mv_core)
target_include_directories(mv_frametime PRIVATE src tools)
set_target_properties(mv_frametime PROPERTIES OUTPUT_NAME "frametime")
add_dependencies(mv_frametime mediaviewer_lab)

if(MV_BUILD_TESTS)
  enable_testing()
  find_package(Catch2 3 CONFIG REQUIRED)
  # The README chart suite (tools/perf): charts reproduce from the committed
  # reports and the suite plans every harness. Standard-library Python only.
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(NAME perf_tools
             COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tools/perf/test_perf_tools.py")
  endif()
  add_executable(mv_tests
    tests/test_result.cpp
    tests/test_gallery_groups.cpp  # #814: the gallery's date groups, capture_day
    # docs/plans/albums.md: the album model, its merge and conflict rule, the store.
    tests/test_album.cpp
    tests/test_album_abi.cpp
    src/abi/album_abi.cpp
    tests/test_spsc_ring.cpp
    tests/test_job_system.cpp
    tests/test_boot_timeline.cpp
    tests/test_input_state.cpp
    tests/test_camera.cpp
    tests/test_document_scroll.cpp
    tests/test_present_policy.cpp
    tests/test_metal_pacer.cpp
    tests/test_presentation_pacer.cpp
    tests/test_frametime_report.cpp
    tests/test_dino_game.cpp
    tests/test_browse_index.cpp
    tests/test_browse_path.cpp
    tests/test_browse_history.cpp
    tests/test_abi_text.cpp
    tests/test_file_drop.cpp
    tests/test_file_transfer.cpp
    tests/test_dir_tree.cpp
    # Issue #167: the folder listing reads size + mtime in bulk; links stat'ed.
    tests/test_dir_mac.cpp
    # docs/plans/index-watcher.md: Local search's tree watch.
    tests/test_tree_watch.cpp
    tests/test_key_router.cpp
    # Issue #239: every command id is handled or explicitly excluded, per host.
    tests/test_command_coverage.cpp
    tests/test_key_router_review.cpp
    tests/test_command_contract.cpp
    # Issue #444: the one share command's file set and wire argument.
    tests/test_share_menu.cpp
    tests/test_keymap.cpp
    tests/test_kind_filter.cpp
    tests/test_rename_stop.cpp
    tests/test_write_guard.cpp
    tests/test_photos_backup.cpp
    # docs/design/26: virtual items in a result list (the Photos library as a folder).
    tests/test_folder_virtual_mac.cpp
    src/shell/folder_model_mac.cpp
    # docs/plans/desktop-client.md: another desktop opens the host's drives (loopback).
    tests/test_desktop_client.cpp
    # §6a: a paired server's LAN share in the Finder: when and what to mount.
    tests/test_lan_share.cpp
    # self-host-users-smb.md §12: each paired computer's own share account.
    tests/test_device_shares.cpp
    # The D5 still set (PR 17, folded-in PR 7): in-code fixtures, plus the
    # optional corpora which SKIP when absent (docs/design/09: no RAW in git).
    tests/test_probe.cpp
    tests/test_decode.cpp
    tests/test_tiff_ico.cpp
    tests/test_decode_variants.cpp
    tests/test_gif_webp.cpp
    tests/test_heif_avif.cpp
    tests/test_raw.cpp
    tests/test_perf_bench.cpp
    tests/test_anim.cpp
    tests/test_colour.cpp
    # PR 19: the portable player logic (clock, drift, presenter, transport, probe,
    # the audio-sink contract). test_video_ring / test_video_colour build D3D11
    # textures and test_video_transport goes through the Windows ABI header, so
    # they stay Windows-only; playprobe covers the Metal ring for real.
    tests/test_av_clock.cpp
    tests/test_audio_sink.cpp
    tests/test_presenter.cpp
    tests/test_transport.cpp
    tests/test_container_probe.cpp
    tests/test_audio_files.cpp
    tests/test_pages.cpp
    tests/test_pdf.cpp
    tests/test_page_thumbs.cpp
    tests/test_docx.cpp
    tests/test_pptx.cpp
    # Issue #43: Space at natural EOF restarts, on the real Metal player.
    tests/test_video_eof_mac.mm
    tests/test_audio_only_mac.mm
    tests/test_pdf_mac.mm
    # PR 9: the metadata read model. Fixtures are built in the test.
    tests/test_meta.cpp
    tests/test_meta_provenance.cpp
    # #604: What this file reveals (findings, Remove, the shareable copy).
    tests/test_meta_privacy.cpp
  # #605: Content Credentials checked against the file (meta/c2pa_verify.h).
  tests/test_c2pa_verify.cpp
    tests/test_meta_bench.cpp
    tests/test_meta_location.cpp
    # #606: GoPro GPMF and DJI subtitle telemetry, a clip's route.
    tests/test_meta_telemetry.cpp
    tests/test_meta_store.cpp
    # #345: the canvas's AI badge (setting, evidence text, the store's probe).
    tests/test_ai_badge.cpp
    tests/test_meta_search.cpp
    # #406: a clip's chapter titles and text subtitle cues for Local search.
    tests/test_meta_cues.cpp
    # PR 12: the metadata writer, and the host-shared write queue.
    tests/test_meta_write.cpp
    tests/test_meta_location_edit.cpp
    tests/test_meta_writer_queue.cpp
    # PR 10: edit stack, lossless JPEG, export, the edit session.
    tests/test_edit.cpp
    # #288: Adjust Size (maths, stack resolution, JFIF / pHYs / EXIF).
    tests/test_adjust_size.cpp
    tests/test_adjust_size_export.cpp
    tests/test_edit_session.cpp
    tests/test_crop_drag.cpp
    tests/test_enhance_run.cpp
    # Issue #614: ⌘P's paper layout.
    tests/test_print_layout.cpp
    tests/test_edit_workspace.cpp
    tests/test_compare_source.cpp
    tests/test_culling.cpp
    tests/test_pane_width.cpp
    tests/test_video_timeline.cpp
    tests/test_export_carried.cpp
    tests/test_text_in_image.cpp
    tests/test_text_select.cpp
    # PR 11: colour adjusts, the FP16 working space, bake, histogram, pane state.
    tests/test_adjust.cpp
    tests/test_canvas_tool.cpp
    tests/test_remove_brush.cpp
    tests/test_faces_tool.cpp
    # #289: auto tone from the histogram (edit/auto_tone.h).
    tests/test_auto_tone.cpp
    tests/test_prompt.cpp
    tests/test_eyes.cpp
    tests/test_eye_state.cpp
    # PR 11 (macOS crash reporting): the scrub, now with POSIX paths.
    tests/test_minidump_scrub.cpp
    src/shell/minidump_scrub.cpp
    # PR 13 / 14: the clip core on synthetic clips, the clip session, trim mode.
    tests/test_clip.cpp
    # #297: Enhance's sound in and out (edit/sound_writer.h).
    tests/test_sound_writer.cpp
    tests/test_picture_io.cpp
    tests/test_poster.cpp
    tests/test_clip_helper.cpp
    tests/test_clip_session.cpp
    tests/test_trim_state.cpp
    # PR 15: recent folders, copy path.
    tests/test_os_integration.cpp
    tests/test_thumb_pixels.cpp
    tests/test_thumb_store.cpp
    tests/test_sensitive_blur.cpp
    # #612: Settings -> Storage.
    tests/test_storage.cpp
    # PR 15: the Explorer handler's portable half (the COM DLL is Windows-only).
    tests/test_thumb_request.cpp
    src/shellext/thumb_request.cpp
    # Issue #610: clip posters for Finder and Explorer through a seekable reader.
    tests/test_thumb_poster.cpp
    src/shellext/thumb_poster.cpp
    # PR 15: the Spotlight importer's field mapping.
    tests/test_spotlight_fields.cpp
    src/shell/spotlight_fields.cpp
    # Issue #38: the transport's idle state, both hosts.
    tests/test_transport_autohide.cpp
    # Issue #44: no clip plays under the gallery, both hosts.
    tests/test_playback_hold.cpp
    # Issue #231: the Windows host's selection stamp (the logic is portable).
    tests/test_listing_stamp.cpp
    # Issue #236: a stale pending clip is retired, both hosts.
    tests/test_video_session.cpp
    # Issue #344: the offline reverse geocoder (docs/design/06 "Place").
    tests/test_geo.cpp
    # Issue #344 slice 3: the Places add-on's map, Place section and search.
    tests/test_places.cpp
  )
  target_link_libraries(mv_tests PRIVATE mv_album_store mv_serve_albums
    mv_remote
    mv_wire
    mv_core
    mv_io
    mv_gfx
    mv_canvas
    mv_shell
    mv_edit
    mv_codec
    mv_image
    mv_player
    mv_meta
    mv_clip
    mv_geo_open
    mv_places_engine
    JPEG::JPEG
    ${MV_SPNG_TARGET}
    GIF::GIF
    WebP::webp
    WebP::webpdemux
    WebP::libwebpmux  # tests only: WebPAnimEncoder builds animated fixtures
    TIFF::TIFF        # tests only: in-memory TIFF fixtures (tests/fixtures_tiff_ico.h)
    ${MV_HEIF_TARGET}
    ${MV_AVIF_TARGET}
    libraw::raw_r
    lcms2::lcms2
    Catch2::Catch2WithMain
    "-framework Metal")
  target_include_directories(mv_tests PRIVATE src tools tests src/abi/include)
  target_compile_definitions(mv_tests PRIVATE MV_GEO_FULL_BLOB="${MV_GEO_BLOB}"
    MV_GEO_TEST_BLOB="${CMAKE_SOURCE_DIR}/tests/data/geo/places-test.mvgeo")
  # The clip helper with its test hooks (a crash, a hang, a software encoder).
  add_executable(mv_clipjob_test tools/clipjob/main.cpp)
  target_link_libraries(mv_clipjob_test PRIVATE mv_clip)
  target_include_directories(mv_clipjob_test PRIVATE src)
  # The hooks reach clip::detail through clip_internal.h, which includes FFmpeg;
  # mv_clip keeps those headers PRIVATE.
  target_include_directories(mv_clipjob_test SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_compile_definitions(mv_clipjob_test PRIVATE MV_CLIPJOB_TEST_HOOKS=1)
  target_compile_definitions(mv_tests PRIVATE MV_CLIPJOB_PATH="$<TARGET_FILE:mv_clipjob_test>")
  add_dependencies(mv_tests mv_clipjob_test)
  # test_meta.cpp writes fixtures with Exiv2 and libavformat's muxer.
  target_include_directories(mv_tests SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_link_directories(mv_tests PRIVATE ${FFMPEG_LIBRARY_DIRS})
  target_link_libraries(mv_tests PRIVATE Exiv2::exiv2lib ${FFMPEG_LIBRARIES} mv_meta_parse ZLIB::ZLIB)
  include(Catch)
  # The same properties as Windows (CMakeLists.txt): Catch2's SKIPPED marker so a
  # corpus-gated or Mac-gated case is reported as Skipped, not Passed, even where
  # the exit code alone would not say so; and a per-test timeout, so a wedged test
  # is named by ctest instead of running until the CI job dies.
  set(MV_TEST_TIMEOUT 300)
  catch_discover_tests(mv_tests
    PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT ${MV_TEST_TIMEOUT})

  # Milestone G: the same Import suite as Windows and Linux CI.
  add_executable(mv_import_tests
    tests/test_content_hash.cpp
    tests/test_verified_copy.cpp
    tests/test_addon_manifest.cpp
    tests/test_sensitive_set.cpp  # #833: mv_addon's set (as on Windows, where mv_tests has no mv_addon)
    tests/test_open_addons.cpp
    tests/test_addon_contributions.cpp
    tests/test_addon_screens.cpp
    tests/test_addon_slots.cpp
    tests/test_ai_resume.cpp
    tests/test_import_naming.cpp
    tests/test_import_engine.cpp
    # Check library (docs/plans/check-library.md).
    tests/test_check_library.cpp
    src/shell/photos_backup.cpp
    src/shell/photos_backup_library.cpp
    tests/test_json.cpp
  )
  target_link_libraries(mv_import_tests PRIVATE mv_io mv_addon mv_import_engine
    unofficial-sodium::sodium ${MV_SQLITE_TARGET} Catch2::Catch2WithMain)
  target_include_directories(mv_import_tests PRIVATE src tests)
  target_compile_definitions(mv_import_tests PRIVATE
    MV_IMPORT_MODULE_PATH="$<TARGET_FILE:mv_import>"
    MV_SLOTS_TEST_MODULE_PATH="$<TARGET_FILE:mv_slots_test_addon>")
  if(MV_ADDON_DEV_PUBLIC_KEY)
    # A developer build pins its own key (cmake/import.cmake); CI never sets it.
    target_compile_definitions(mv_import_tests PRIVATE MV_TEST_DEV_ADDON_KEY=1)
  endif()
  add_dependencies(mv_import_tests mv_import mv_slots_test_addon)
  mv_places_addon_tests(mv_import_tests)
  mv_driftwire_tests(mv_import_tests)
  if(TARGET mv_enhance)
    mv_enhance_tests(mv_import_tests)
    mv_enhance_addon_tests(mv_import_tests)
  endif()
  catch_discover_tests(mv_import_tests TEST_PREFIX "import_" PROPERTIES ENVIRONMENT "TZ=UTC"
    SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT ${MV_TEST_TIMEOUT})

  # docs/design/25 §9 A (PR 57): the script sandbox, its limits, and script
  # add-ons as packages. The same sources run on Linux CI and the Mac.
  add_executable(mv_script_tests
    tests/test_script_runtime.cpp
    tests/test_script_addons.cpp
  )
  target_link_libraries(mv_script_tests PRIVATE mv_script mv_lua mv_addon mv_io
    unofficial-sodium::sodium Catch2::Catch2WithMain)
  target_include_directories(mv_script_tests PRIVATE src tests)
  catch_discover_tests(mv_script_tests TEST_PREFIX "script_"
    PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT ${MV_TEST_TIMEOUT})

  # docs/design/25: the add-on SDK (tools/addon-sdk) packs, and the app's own reader
  # says what it makes of each package, so the two cannot drift.
  add_executable(mv_addon_verify tools/addon-verify/main.cpp)
  target_link_libraries(mv_addon_verify PRIVATE mv_addon mv_io mv_project_options)
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    add_test(NAME addon_sdk COMMAND Python3::Interpreter
             "${CMAKE_SOURCE_DIR}/tools/addon-sdk/test_mvaddon.py" -v)
    set_tests_properties(addon_sdk PROPERTIES
      ENVIRONMENT "MV_ADDON_VERIFY=$<TARGET_FILE:mv_addon_verify>")
  endif()

  # Milestone H (docs/design/17): the same AI suite as Windows. The pack-dependent
  # cases skip unless MV_AI_PACK_DIR (MV_AI_AUDIO_DIR, MV_AI_SPEECH_CLIP,
  # MV_AI_EVAL_DIR) point at staged files. arm64 only, like the pack.
  if(TARGET mv_ai)
    include("${CMAKE_CURRENT_LIST_DIR}/mobile-link.cmake")
    add_executable(mv_mobile_link_tests tests/test_mobile_link.cpp tests/test_mobile_backup.cpp tests/test_mobile_albums.cpp
      tests/test_mobile_clearout.cpp
      src/addons/driftwire/bt_none.cpp
      # The Mac's Photos backup and the iPhone's into one server folder at once (portable engine).
      tests/test_backup_together.cpp src/shell/photos_backup.cpp)
    target_link_libraries(mv_mobile_link_tests PRIVATE mv_mobile_link mv_mobile_albums mv_driftwire_engine mv_ai_engine mv_io mv_infer
                          Catch2::Catch2WithMain ${MV_SODIUM_TARGET} ${MV_SQLITE_TARGET})
    target_include_directories(mv_mobile_link_tests PRIVATE src tests)
    set_target_properties(mv_mobile_link_tests PROPERTIES OSX_ARCHITECTURES "arm64")
    catch_discover_tests(mv_mobile_link_tests TEST_PREFIX "mobile_link_" DISCOVERY_MODE PRE_TEST)

    # A real catalogue for proving the phone end to end (docs/plans/mobile.md M3/M4); not shipped.
    add_executable(mv_publish_test_library tools/ios/publish_test_library.cpp src/addons/driftwire/bt_none.cpp)
    target_link_libraries(mv_publish_test_library PRIVATE mv_ai_engine mv_driftwire_engine mv_infer mv_io ${MV_SODIUM_TARGET} ${MV_SQLITE_TARGET})
    target_include_directories(mv_publish_test_library PRIVATE src)
    set_target_properties(mv_publish_test_library PROPERTIES OSX_ARCHITECTURES "arm64")

    add_executable(mv_ai_tests
      tests/test_ai_engine.cpp
      tests/test_ai_clearout.cpp
      tests/test_phone_chain.cpp
      tests/test_catalogue_packed.cpp
      tests/test_ai_face_refine.cpp
      tests/test_ai_suggest.cpp  # suggested albums (docs/plans/albums.md §8)
      tests/test_ai_infer.cpp
      tests/test_ai_audio.cpp
      tests/test_ai_query.cpp
      tests/test_ai_timeline.cpp  # #814, #815: date buckets, on this day, trips
      tests/test_ai_sensitive.cpp
      tests/test_ai_documents.cpp
      tests/test_ai_docs.cpp
      tests/test_ai_tiers.cpp
      tests/test_ai_provider_verdict.cpp  # #155: provider.txt, no runtime
      tests/test_ai_contract.cpp
      tests/test_ai_fetch.cpp
      # #403: the OS text reader over a labelled set (hidden: [.ocr-fixture]).
      tests/test_ai_ocr.cpp
      tests/test_nle.cpp
      tests/test_mobile_search.cpp  # docs/plans/mobile.md M5
    )
    target_link_libraries(mv_ai_tests PRIVATE mv_phone mv_ai_engine mv_infer mv_nle mv_addon mv_addon_media mv_io
      mv_mobile_search mv_mobile_test_fixture Catch2::Catch2WithMain)
    target_include_directories(mv_ai_tests PRIVATE src tests)
    target_compile_definitions(mv_ai_tests PRIVATE MV_AI_TEST_DECODE MV_AI_PDFIUM_LIB="${MV_PDFIUM_LIB}"
      MV_AI_TEST_DATA="${CMAKE_SOURCE_DIR}/tests/data/ai")
    set_target_properties(mv_ai_tests PROPERTIES OSX_ARCHITECTURES "arm64")
    mv_enhance_media_tests(mv_ai_tests)  # #297 slice 4
    catch_discover_tests(mv_ai_tests TEST_PREFIX "ai_"
      PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED:")
  endif()
endif()

# copybench: the copy engine headless, base vs new (docs/design/12 2026-10-01).
add_executable(copybench tools/copybench/main.cpp)
target_link_libraries(copybench PRIVATE mv_io mv_core mv_project_options)
target_include_directories(copybench PRIVATE src)

# ai-bench: the AI pack headless, for docs/design/17's timings (tools/ai-bench).
if(TARGET mv_ai)
  add_executable(ai-bench tools/ai-bench/main.cpp tools/ai-bench/photos_ask_mac.mm)
  target_link_libraries(ai-bench PRIVATE "-framework Photos")
  target_link_libraries(ai-bench PRIVATE mv_addon mv_addon_media mv_io mv_core mv_project_options)
  target_include_directories(ai-bench PRIVATE src src/abi/include)
endif()

message(STATUS "MediaViewer ${PROJECT_VERSION} — Darwin host (PR 16–20), GPL-3.0-or-later")
