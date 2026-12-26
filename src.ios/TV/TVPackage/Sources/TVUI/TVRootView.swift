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
  @Environment(\.scenePhase) private var phase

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
    // The owner's lock: a window above everything, the viewer and the slideshow included.
    .background(TVLockCover(model: model))
    .onChange(of: phase, initial: true) { _, new in
      switch new {
      case .background:
        // #833: a picture shown stays shown only until the app leaves the screen, as on the phone.
        model.services.sensitive?.blurAgain()
        model.lock.leftScreen()
      case .inactive:
        model.lock.becameInactive()  // the app switcher's picture shows nothing
      case .active:
        model.lock.cameBack()
      @unknown default:
        break
      }
    }
  }
}

struct LibraryTabs: View {
  @Bindable var model: TVModel

  var body: some View {
    TabView {
      // A library with no catalogue yet is its folders only: there is no list of everything.
      if !model.connection.fileMode {
        Tab("Library", systemImage: "photo.on.rectangle") {
          NavigationStack {
            ScopeGrid(model: model, scope: .everything, title: libraryTitle)
          }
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
    // Another library, or the same one seen another way, starts again at the top; a newer
    // catalogue does not. Nor does anything stay on screen of a library whose copy has been
    // deleted (an access that ended).
    .id("\(model.connection.libraryID)|\(model.connection.fileMode)|\(model.connection.catalogue == nil)")
  }

  private var libraryTitle: String {
    if model.connection.isSample { return "Sample library" }
    return model.connection.libraryName.isEmpty ? "Library" : model.connection.libraryName
  }
}

/// What the server has to say (TVNotice), above the library.
struct NoticeBar: View {
  @Bindable var model: TVModel
  @State private var shown: TVNotice?
  @State private var retrying = false

  var body: some View {
    let notice = TVNotice.notice(for: model.connection)
    // A stack, not a Group: the task below must run while there is nothing to show yet.
    VStack(spacing: 0) {
      if let shown, shown == notice {
        HStack(spacing: 32) {
          Image(systemName: "exclamationmark.circle").foregroundStyle(.secondary)
          Text(shown.message).frame(maxWidth: .infinity, alignment: .leading)
          if shown.canRetry {
            Button("Try again") {
              Task {
                retrying = true
                await model.retryConnection()
                retrying = false
              }
            }
            .disabled(retrying)
          }
        }
        .font(.callout)
        .padding(28)
        .background(Color(white: 0.16), in: RoundedRectangle(cornerRadius: 20))
        .focusSection()
        .accessibilityIdentifier("tv.notice")
      }
    }
    .task(id: notice) {
      if notice?.waits == true, shown != notice {
        try? await Task.sleep(for: .seconds(6))
        guard !Task.isCancelled else { return }
      }
      shown = notice
    }
  }
}
#endif
