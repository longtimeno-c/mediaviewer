# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
# The tvOS Simulator on Apple silicon: arm64-tvos against the simulator SDK (docs/plans/apple-tv.md).
# Keep VCPKG_OSX_DEPLOYMENT_TARGET in step with the root CMakeLists.txt's tvOS branch.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

set(VCPKG_CMAKE_SYSTEM_NAME tvOS)
set(VCPKG_OSX_ARCHITECTURES arm64)
set(VCPKG_OSX_SYSROOT appletvsimulator)
set(VCPKG_OSX_DEPLOYMENT_TARGET 18.0)

# Autotools ports (libsodium) would otherwise take this for a native build and
# try to run what they compile.
set(VCPKG_MAKE_BUILD_TRIPLET "--host=aarch64-apple-tvos;--build=aarch64-apple-darwin")
