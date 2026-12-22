// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The library on the TV (docs/plans/apple-tv.md): a grid of a scope (everything, a folder), and
// folders as cards. The focus engine moves between tiles; Select opens one full screen; the
// slideshow button plays the scope. The lists come from the same LibraryStore as the phone's.
import MobileKit
import SwiftUI
import TVKit

#if os(tvOS)  // the TV's own screens; the package also builds for iOS, for TVKit's tests

/// One tile: what is already in memory first, then the phone's catalogue tile, then the sharper
/// thumbnail from the server, as on the phone (§10's ladder).
struct Thumbnail: View {
  let item: MediaItem
  let images: ImageLadder
  /// The sample library: no server makes its thumbnails, so its small photos stand in for them.
  let isSample: Bool
  @State private var image: UIImage?
  /// #833: bumped when a picture is shown or blurred again, so the tile loads again.
  @State private var sensitiveTurn = 0

  private struct LoadKey: Hashable {
    let item: MediaItem
    let turn: Int
  }

  var body: some View {
    // The picture is laid over the tile, not beside it: filling, it is larger than the tile, and
    // would push the clip's length off the edge.
    Color(white: 0.12)
      .overlay {
        if let image { Image(uiImage: image).resizable().scaledToFill() }
      }
      .clipped()
    .overlay(alignment: .bottomTrailing) {
      if item.kind == .clip {
        HStack(spacing: 6) {
          Image(systemName: "play.fill")
          if let duration = item.duration { Text(Self.length(duration)) }
        }
        .font(.caption.weight(.semibold))
        .padding(.horizontal, 10).padding(.vertical, 4)
        .background(.black.opacity(0.55), in: Capsule())
        .padding(10)
      }
    }
    // The whole item: a newer catalogue may give its id to another.
    .task(id: LoadKey(item: item, turn: sensitiveTurn)) { await load() }
    .onReceive(NotificationCenter.default.publisher(for: SensitiveImages.changed)) { _ in sensitiveTurn += 1 }
  }

  /// A tile on a TV is several hundred pixels wide, so the phone's 64 px catalogue tile is only a
  /// first paint. When the thumbnail does not come sharper (the sample library has no server to
  /// make one), the ladder is asked for a tile-sized picture instead.
  private func load() async {
    image = images.cachedImage(for: item.id)
    if image == nil, let quick = await images.placeholder(for: item), !Task.isCancelled { image = quick }
    if let sharp = await images.thumbnail(for: item), !Task.isCancelled, Self.side(sharp) >= Self.sideOfSharp {
      image = sharp
      return
    }
    guard !Task.isCancelled else { return }
    do {
      for try await event in images.ladder(for: item, fittingPixels: CGSize(width: 640, height: 400)) {
        guard case .image(let picture, _) = event, !Task.isCancelled else { continue }
        if Self.side(picture) > Self.side(image) { image = picture }
        if Self.side(picture) >= Self.sideOfSharp { return }
      }
    } catch {}  // the tile already on screen stays
  }

  private static let sideOfSharp: CGFloat = 300
  private static func side(_ image: UIImage?) -> CGFloat {
    guard let image else { return 0 }
    return max(image.size.width, image.size.height) * image.scale
  }

  static func length(_ seconds: TimeInterval) -> String {
    let s = Int(seconds.rounded())
    return s >= 3600 ? String(format: "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60) : String(format: "%d:%02d", s / 60, s % 60)
  }
}

/// What a grid opens full screen.
struct Opened: Identifiable {
  enum Kind { case viewer(start: Int), slideshow(start: Int?) }
  let id = UUID()
  let list: any MediaList
  let kind: Kind
}

/// A scope's pictures and clips, newest first.
struct ScopeGrid: View {
  @Bindable var model: TVModel
  let scope: LibraryScope
  let title: String
  /// A folder's subfolders, shown above its own pictures.
  var subfolders: [Folder] = []

  @State private var list: (any MediaList)?
  @State private var failed = false
  @State private var opened: Opened?

  private let columns = Array(repeating: GridItem(.flexible(), spacing: 40), count: 5)

  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 40) {
        NoticeBar(model: model)
        header
        if !subfolders.isEmpty { FolderRow(model: model, folders: subfolders) }
        if let list {
          LazyVGrid(columns: columns, spacing: 48) {
            ForEach(0..<list.count, id: \.self) { index in
              let item = list.item(at: index)
              Button { opened = Opened(list: list, kind: .viewer(start: index)) } label: {
                // A clear 16:10 box decides the size, so every tile is the same whatever the
                // picture's own shape.
                Color.clear
                  .aspectRatio(16.0 / 10.0, contentMode: .fit)
                  .overlay { Thumbnail(item: item, images: model.services.images, isSample: model.connection.isSample) }
                  .clipped()
              }
              .buttonStyle(.card)
              .accessibilityIdentifier("tv.grid.item.\(index)")
              .accessibilityLabel(item.fileName)
            }
          }
        } else if failed, TVNotice.notice(for: model.connection) != nil {
          EmptyView()  // the notice above says why
        } else if failed {
          Text("This couldn't be listed. Check your server is on, then come back.").foregroundStyle(.secondary)
        } else {
          ProgressView().frame(maxWidth: .infinity)
        }
      }
      .padding(.horizontal, 60)
    }
    .task(id: model.libraryGeneration) { await load() }
    .fullScreenCover(item: $opened) { opened in
      switch opened.kind {
      case .viewer(let start): ViewerScreen(model: model, list: opened.list, start: start)
      case .slideshow(let start): SlideshowScreen(model: model, list: opened.list, start: start)
      }
    }
  }

  private var header: some View {
    HStack(alignment: .firstTextBaseline, spacing: 40) {
      Text(title).font(.title2.weight(.semibold)).lineLimit(1)
      if let list {
        Text(Self.counted(list)).foregroundStyle(.secondary)
        Spacer()
        Button {
          opened = Opened(list: list, kind: .slideshow(start: nil))
        } label: {
          Label("Slideshow", systemImage: "play.rectangle")
        }
        .disabled(list.count == 0)
        .accessibilityIdentifier("tv.grid.slideshow")
      } else {
        Spacer()
      }
    }
    // Up from any tile lands on the slideshow button, not only from the column beneath it.
    .focusSection()
  }

  private func load() async {
    do {
      let loaded = try await model.services.library.list(in: scope)
      guard !Task.isCancelled else { return }
      list = loaded
      failed = false
    } catch {
      guard !Task.isCancelled else { return }
      failed = true
    }
  }

  static func counted(_ list: any MediaList) -> String {
    list.count == 1 ? "1 item" : "\(list.count.formatted()) items"
  }
}

/// Folders as cards: a picture from each, its name and what it holds.
struct FolderRow: View {
  @Bindable var model: TVModel
  let folders: [Folder]

  var body: some View {
    ScrollView(.horizontal) {
      LazyHStack(spacing: 40) {
        ForEach(folders) { folder in
          NavigationLink(value: folder) {
            FolderCard(model: model, folder: folder)
          }
          .buttonStyle(.card)
          .disabled(folder.offline)
          .accessibilityIdentifier("tv.folder.\(folder.name)")
        }
      }
      .padding(.vertical, 30)
    }
    .scrollClipDisabled()  // a focused card grows past the row's edges
  }
}

struct FolderCard: View {
  @Bindable var model: TVModel
  let folder: Folder
  @State private var cover: MediaItem?

  var body: some View {
    VStack(alignment: .leading, spacing: 0) {
      ZStack {
        Color(white: 0.12)
        if let cover {
          Thumbnail(item: cover, images: model.services.images, isSample: model.connection.isSample)
        } else {
          Image(systemName: "folder.fill").font(.system(size: 64)).foregroundStyle(.secondary)
        }
      }
      .frame(width: 400, height: 240)
      .clipped()
      VStack(alignment: .leading, spacing: 4) {
        Text(folder.name).font(.headline).lineLimit(1)
        Text(folder.offline ? "Not connected" : (folder.itemCount == 1 ? "1 item" : "\(folder.itemCount.formatted()) items"))
          .font(.caption).foregroundStyle(.secondary)
      }
      .padding(20)
      .frame(width: 400, alignment: .leading)
    }
    .task(id: folder.id) {
      cover = await model.services.library.preview(of: folder, count: 1).items.first
    }
  }
}

/// The folder tree from the top (`parent` nil), one level per screen.
struct FolderBrowser: View {
  @Bindable var model: TVModel
  let parent: Folder?
  @State private var folders: [Folder]?
  @State private var failed = false

  var body: some View {
    Group {
      if let parent {
        ScopeGrid(model: model, scope: .folder(parent), title: parent.name, subfolders: folders ?? [])
      } else if let folders {
        ScrollView {
          VStack(alignment: .leading, spacing: 20) {
            NoticeBar(model: model)
            Text("Folders").font(.title2.weight(.semibold))
            if folders.isEmpty { Text("This library has no folders.").foregroundStyle(.secondary) }
            LazyVGrid(columns: Array(repeating: GridItem(.fixed(400), spacing: 40), count: 4), spacing: 48) {
              ForEach(folders) { folder in
                NavigationLink(value: folder) { FolderCard(model: model, folder: folder) }
                  .buttonStyle(.card)
                  .disabled(folder.offline)
                  .accessibilityIdentifier("tv.folder.\(folder.name)")
              }
            }
          }
          .padding(.horizontal, 60)
        }
      } else if failed {
        VStack(spacing: 40) {
          NoticeBar(model: model)
          if TVNotice.notice(for: model.connection) == nil {
            Text("The folders couldn't be listed. Check your server is on, then come back.").foregroundStyle(.secondary)
          }
        }
        .padding(.horizontal, 60)
      } else {
        ProgressView()
      }
    }
    .task(id: model.libraryGeneration) { await load() }
  }

  private func load() async {
    do {
      var found = try await model.services.library.folders(under: parent)
      if parent == nil { found += await model.services.library.offlineFolders() }
      guard !Task.isCancelled else { return }
      folders = found
      failed = false
    } catch {
      guard !Task.isCancelled else { return }
      if parent == nil { failed = true } else if folders == nil { folders = [] }
    }
  }
}

struct TVSettingsScreen: View {
  @Bindable var model: TVModel
  @State private var confirmForget = false

  var body: some View {
    Form {
      Section("Slideshow") {
        Button {
          model.slideshowSettings = model.slideshowSettings.withNextInterval()
        } label: {
          LabeledContent("Each picture", value: "\(Int(model.slideshowSettings.interval)) seconds")
        }
        .accessibilityIdentifier("tv.settings.interval")
        Toggle("Shuffle", isOn: $model.slideshowSettings.shuffle)
          .accessibilityIdentifier("tv.settings.shuffle")
      }
      Section("Library") {
        LabeledContent("Library", value: model.connection.isSample ? "Sample library" : model.connection.libraryName)
        LabeledContent("Search", value: "On your iPhone")
        Button("Forget this library", role: .destructive) { confirmForget = true }
      }
    }
    .frame(maxWidth: 1200)
    .confirmationDialog("Forget this library on this Apple TV?", isPresented: $confirmForget) {
      Button("Forget", role: .destructive) { model.forgetLibrary() }
    } message: {
      Text("Nothing on your server changes. You can connect again with a new code.")
    }
  }
}
#endif
