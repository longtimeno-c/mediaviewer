// swift-tools-version: 6.0
// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV app's code (docs/plans/apple-tv.md), apart from its shell (../App). It sits on the
// iPhone app's package: the same seams (MobileKit) and the same real services over the C core
// (MobileCore, MobileLink, wired up by ../../App/MediaViewer/LiveServices.swift). Only the screens
// are the TV's own, because the focus engine and a remote are another idiom from touch.
//
//   TVKit   What the screens decide, with no UI: which screen launch opens, the slideshow's order,
//           its timing and its keeping the screen awake. Unit tested (Tests/TVKitTests).
//   TVUI    Every TV screen, in SwiftUI. Knows MobileKit and TVKit only, like MobileUI.
import PackageDescription

let package = Package(
  name: "TVPackage",
  // iOS too, so TVKit's tests also run in an iPhone Simulator (a Mac without the tvOS runtime).
  platforms: [.tvOS(.v18), .iOS(.v18)],
  products: [
    .library(name: "TVKit", targets: ["TVKit"]),
    .library(name: "TVUI", targets: ["TVUI"]),
  ],
  dependencies: [
    .package(name: "MobilePackage", path: "../../MobilePackage"),
  ],
  targets: [
    .target(name: "TVKit", dependencies: [.product(name: "MobileKit", package: "MobilePackage")]),
    .target(name: "TVUI", dependencies: ["TVKit", .product(name: "MobileKit", package: "MobilePackage")]),
    .testTarget(name: "TVKitTests", dependencies: ["TVKit", .product(name: "MobileKit", package: "MobilePackage")]),
  ],
  swiftLanguageModes: [.v5]
)
