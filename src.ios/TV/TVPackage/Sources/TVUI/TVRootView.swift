// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV's screens (docs/plans/apple-tv.md): Welcome and pairing, the first copy, then the
// library in three tabs. The Menu button goes back everywhere, as tvOS expects.
import MobileKit
import SwiftUI
import TVKit

#if os(tvOS)  // the TV's own screens; the package also builds for iOS, for TVKit's tests

public struct TVRootView: View {
  @Bindable var model: TVModel

  public init(model: TVModel) { self.model = model }

  public var body: some View {
    Group {
      switch model.stage {
      case .welcome: WelcomeScreen(model: model)
      case .firstCopy: FirstCopyScreen(model: model)
      case .library: LibraryTabs(model: model)
      }
    }
    .animation(.easeInOut(duration: 0.3), value: model.stage)
  }
}

struct LibraryTabs: View {
  @Bindable var model: TVModel

  var body: some View {
    TabView {
      Tab("Library", systemImage: "photo.on.rectangle") {
        NavigationStack {
          ScopeGrid(model: model, scope: .everything, title: libraryTitle)
        }
      }
      Tab("Folders", systemImage: "folder") {
        NavigationStack {
          FolderBrowser(model: model, parent: nil)
            .navigationDestination(for: Folder.self) { FolderBrowser(model: model, parent: $0) }
        }
      }
      Tab("Settings", systemImage: "gear") {
        TVSettingsScreen(model: model)
      }
    }
    .id(model.libraryGeneration)
  }

  private var libraryTitle: String {
    if model.connection.isSample { return "Sample library" }
    return model.connection.libraryName.isEmpty ? "Library" : model.connection.libraryName
  }
}
#endif
