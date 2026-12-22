// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV app's shell (docs/plans/apple-tv.md): the TV's screens (TVUI) over the iPhone app's
// own services, built by the very same LiveServices.swift (compiled into this target from
// ../../App/MediaViewer), so the TV lists, shows and plays exactly as the phone does.
import MobileKit
import MobileLink
import SwiftUI
import TVUI

@main
struct MediaViewerTVApp: App {
  @State private var model = TVModel(services: LiveServices.services())

  var body: some Scene {
    WindowGroup {
      TVRootView(model: model)
        .preferredColorScheme(.dark)
    }
  }
}
