// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Collections (docs/plans/albums.md §0, §7): the owner's albums and kept collections, pinned first
// and then in the owner's order; suggestions beside them with Keep and Dismiss; Recently deleted.
// An album opens as a grid in the normal viewer. Its items are references: one the phone cannot
// find now is listed as missing, never dropped, until the owner removes it. No layout has been
// decided by the owner yet: plain lists and the library's own grid.
import MobileKit
import SwiftUI

enum CollectionCopy {
  static let title = "Collections"
  static let newAlbum = "New Album"
  static let empty = "No albums yet. Make one here, or add a photo to an album from the viewer."
  static let readOnly = "These albums can't be changed. The file that keeps them on this iPhone could not be read, so it is left as it is."
  /// Posted after a sheet outside the Collections screens changes an album, so the open screens reload.
  static let changed = Notification.Name("MediaViewer.collectionsChanged")
  static let sampleDemo = "These albums are a demo. In the sample library, albums and their changes stay on this iPhone."
  static let deletedFooter = "Deleted albums are kept for 30 days, then removed for good."
  static let albumEmpty = "This album has no items yet. Add photos with Add, or from a photo's Add to Album."

  static func count(_ n: Int) -> String { n == 1 ? "1 item" : "\(n) items" }

  static func missing(_ n: Int) -> String {
    n == 1 ? "1 item is missing. It is no longer where it was on the server; it stays in the album until you remove it."
      : "\(n) items are missing. They are no longer where they were on the server; they stay in the album until you remove them."
  }

  static func unreachable(_ n: Int) -> String {
    n == 1 ? "1 item can't be shown: the server can't be reached. It shows again once it can."
      : "\(n) items can't be shown: the server can't be reached. They show again once it can."
  }

  static func failure(_ error: Error) -> String {
    switch error as? CollectionFailure {
    case .readOnly: return readOnly
    case .itemNotNamed: return "That item couldn't be added. Its folder isn't one the server shares now."
    case .refused: return "That didn't work. The album may have changed; try again."
    case .unavailable: return "Albums aren't available for this library."
    default: return "The change couldn't be saved. Try again."
    }
  }

  static func kindName(_ kind: CollectionSummary.Kind) -> String? {
    switch kind {
    case .album: return nil
    case .trip: return "Trip"
    case .onThisDay: return "On this day"
    case .person: return "People"
    case .place: return "Place"
    case .event: return "Event"
    case .highlights: return "Highlights"
    }
  }
}

/// The Collections tab.
struct CollectionsScreen: View {
  @Environment(AppModel.self) private var model
  @State private var list = CollectionsList.empty
  @State private var pending: [CollectionSuggestion] = []
  @State private var loaded = false
  @State private var failure: String?
  @State private var naming = false
  @State private var newName = ""
  @State private var renaming: CollectionSummary?
  @State private var renameText = ""
  @State private var path: [CollectionRoute] = []
  /// The latest reload: an earlier one still reading when it started does not replace its answer.
  @State private var reloads = 0

  private var collections: CollectionsService { model.services.collections }

  var body: some View {
    NavigationStack(path: $path) {
      content
        .background(Theme.ground)
        .navigationTitle(CollectionCopy.title)
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
          if !list.live.isEmpty && !list.readOnly {
            ToolbarItem(placement: .topBarLeading) { EditButton() }
          }
          ToolbarItem(placement: .topBarTrailing) {
            Button {
              newName = ""
              naming = true
            } label: { Label(CollectionCopy.newAlbum, systemImage: "plus") }
              .disabled(list.readOnly)
              .accessibilityIdentifier("collections-new")
          }
        }
        .navigationDestination(for: CollectionRoute.self) { route in
          CollectionScreen(id: route.id, title: route.name) { await reload() }
        }
        .alert(CollectionCopy.newAlbum, isPresented: $naming) {
          TextField("Name", text: $newName).onSubmit { create() }
          Button("Create") { create() }
            .disabled(newName.trimmingCharacters(in: .whitespaces).isEmpty)
          Button("Cancel", role: .cancel) {}
        }
        .alert(renaming.map { "Rename “\($0.name)”" } ?? "Rename", isPresented: Binding(
          get: { renaming != nil }, set: { if !$0 { renaming = nil } })) {
          TextField("Name", text: $renameText)
          Button("Rename") {
            guard let target = renaming else { return }
            let name = renameText
            act { try await collections.rename(target.id, to: name) }
          }
          Button("Cancel", role: .cancel) {}
        }
        .alert(failure ?? "", isPresented: Binding(get: { failure != nil }, set: { if !$0 { failure = nil } })) {
          Button("OK", role: .cancel) {}
        }
    }
    .task(id: model.connection.libraryID) { await reload() }
    .onChange(of: model.connection.catalogue) { Task { await reload() } }
    .onChange(of: model.tab) { _, tab in if tab == .collections { Task { await reload() } } }
    .onReceive(NotificationCenter.default.publisher(for: CollectionCopy.changed)) { _ in Task { await reload() } }
    // #833: a picture shown can be a cover again, and one blurred again cannot.
    .onReceive(NotificationCenter.default.publisher(for: SensitiveImages.changed)) { _ in Task { await reload() } }
  }

  @ViewBuilder
  private var content: some View {
    if !loaded {
      Color.clear
    } else {
      List {
        if model.connection.isSample {
          Section { Text(CollectionCopy.sampleDemo).font(.footnote).foregroundStyle(Theme.body) }
            .accessibilityIdentifier("collections-sample-demo")
        }
        if list.readOnly {
          Section { Text(CollectionCopy.readOnly).font(.footnote).foregroundStyle(Theme.body) }
        }
        if !pending.isEmpty {
          Section("Suggested") {
            ForEach(pending) { suggestion in
              SuggestionRow(suggestion: suggestion, readOnly: list.readOnly) {
                act { _ = try await collections.keep(suggestion) }
              } dismiss: {
                act { try await collections.dismiss(suggestion) }
              }
            }
          }
        }
        Section {
          if list.live.isEmpty {
            Text(CollectionCopy.empty).font(.subheadline).foregroundStyle(Theme.body)
          }
          ForEach(list.live) { summary in
            NavigationLink(value: CollectionRoute(id: summary.id, name: summary.name)) {
              CollectionRow(summary: summary)
            }
            .accessibilityIdentifier("collection:\(summary.name)")
            .swipeActions(edge: .trailing) {
              if !list.readOnly {
                Button(role: .destructive) { act { try await collections.delete(summary.id) } } label: {
                  Label("Delete", systemImage: "trash")
                }
              }
            }
            .swipeActions(edge: .leading) {
              if !list.readOnly {
                Button { act { try await collections.setPinned(!summary.pinned, summary.id) } } label: {
                  Label(summary.pinned ? "Unpin" : "Pin", systemImage: summary.pinned ? "pin.slash" : "pin")
                }
                .tint(Theme.accentFill)
              }
            }
            .contextMenu {
              if !list.readOnly {
                Button { act { try await collections.setPinned(!summary.pinned, summary.id) } } label: {
                  Label(summary.pinned ? "Unpin" : "Pin", systemImage: summary.pinned ? "pin.slash" : "pin")
                }
                Button {
                  renameText = summary.name
                  renaming = summary
                } label: { Label("Rename", systemImage: "pencil") }
                Button(role: .destructive) { act { try await collections.delete(summary.id) } } label: {
                  Label("Delete", systemImage: "trash")
                }
              }
            }
          }
          .onMove(perform: list.readOnly ? nil : move)
        }
        if !list.deleted.isEmpty {
          Section {
            ForEach(list.deleted) { gone in
              HStack {
                VStack(alignment: .leading, spacing: 2) {
                  Text(gone.name).foregroundStyle(Theme.title)
                  Text(CollectionCopy.count(gone.count)).font(.caption).foregroundStyle(Theme.body)
                }
                Spacer()
                Button("Restore") { act { try await collections.restore(gone.id) } }
                  .buttonStyle(.borderless)
                  .disabled(list.readOnly)
              }
            }
          } header: {
            Text("Recently deleted")
          } footer: {
            Text(CollectionCopy.deletedFooter)
          }
        }
      }
      .scrollContentBackground(.hidden)
      .refreshable { await reload() }
    }
  }

  private func create() {
    let name = newName.trimmingCharacters(in: .whitespaces)
    guard !name.isEmpty else { return }
    act { _ = try await collections.create(named: name, with: []) }
  }

  /// A dragged collection goes just before the one now at its new place (or to the end).
  private func move(from source: IndexSet, to destination: Int) {
    guard let from = source.first, list.live.indices.contains(from) else { return }
    let moving = list.live[from]
    var after = list.live
    after.move(fromOffsets: source, toOffset: destination)
    guard let at = after.firstIndex(of: moving) else { return }
    let before = at + 1 < after.count ? after[at + 1].id : nil
    list = CollectionsList(live: after, deleted: list.deleted, readOnly: list.readOnly)
    act { try await collections.order(moving.id, before: before) }
  }

  private func act(_ change: @escaping @Sendable () async throws -> Void) {
    Task {
      do { try await change() } catch { failure = CollectionCopy.failure(error) }
      await reload()
    }
  }

  private func reload() async {
    reloads += 1
    let mine = reloads
    let got = (try? await collections.list()) ?? .empty
    let offered = await collections.pending()
    guard mine == reloads else { return }
    list = got
    pending = offered
    loaded = true
  }
}

struct CollectionRoute: Hashable {
  let id: String
  let name: String
}

/// A small square picture for a row: the item's tile, or a quiet glyph.
struct CoverThumb: View {
  let item: MediaItem?
  var side: CGFloat = 56
  @Environment(AppModel.self) private var model
  @State private var image: UIImage?
  /// #833: bumped when a picture is shown or blurred again, so the cover is asked for again
  /// (the image ladder blurs what is sensitive), as MediaTile does.
  @State private var sensitiveTurn = 0

  private struct LoadKey: Hashable {
    let id: MediaID?
    let turn: Int
  }

  var body: some View {
    Theme.surface
      .frame(width: side, height: side)
      .overlay {
        if let shown = image ?? item.flatMap({ model.services.images.cachedImage(for: $0.id) }) {
          Image(uiImage: shown).resizable().scaledToFill()
        } else {
          Image(systemName: "rectangle.stack").foregroundStyle(Theme.body.opacity(0.6))
        }
      }
      .clipShape(RoundedRectangle(cornerRadius: 6))
      .accessibilityHidden(true)
      .task(id: LoadKey(id: item?.id, turn: sensitiveTurn)) {
        guard let item else { return }
        image = await model.services.images.thumbnail(for: item)
      }
      .onReceive(NotificationCenter.default.publisher(for: SensitiveImages.changed)) { _ in
        image = nil  // the cached image (blurred or not, as now) shows until the new one lands
        sensitiveTurn += 1
      }
  }
}

private struct CollectionRow: View {
  let summary: CollectionSummary

  var body: some View {
    HStack(spacing: 12) {
      CoverThumb(item: summary.cover)
      VStack(alignment: .leading, spacing: 2) {
        HStack(spacing: 4) {
          if summary.pinned {
            Image(systemName: "pin.fill").font(.caption2).foregroundStyle(Theme.accent).accessibilityLabel("Pinned")
          }
          Text(summary.name).foregroundStyle(Theme.title).lineLimit(2)
        }
        Text([CollectionCopy.kindName(summary.kind), CollectionCopy.count(summary.count)].compactMap { $0 }
          .joined(separator: " · "))
          .font(.caption.monospacedDigit())
          .foregroundStyle(Theme.body)
      }
    }
    .padding(.vertical, 2)
  }
}

private struct SuggestionRow: View {
  let suggestion: CollectionSuggestion
  let readOnly: Bool
  let keep: () -> Void
  let dismiss: () -> Void

  var body: some View {
    VStack(alignment: .leading, spacing: 8) {
      HStack(spacing: 12) {
        CoverThumb(item: suggestion.items.indices.contains(suggestion.cover) ? suggestion.items[suggestion.cover]
                   : suggestion.items.first)
        VStack(alignment: .leading, spacing: 2) {
          Text(suggestion.name).foregroundStyle(Theme.title)
          Text([CollectionCopy.kindName(suggestion.kind), suggestion.reason].compactMap { $0 }.joined(separator: " · "))
            .font(.caption)
            .foregroundStyle(Theme.body)
        }
      }
      HStack(spacing: 12) {
        Button("Keep", action: keep)
          .buttonStyle(.borderedProminent)
          .accessibilityIdentifier("suggestion-keep")
        Button("Dismiss", action: dismiss)
          .buttonStyle(.bordered)
          .accessibilityIdentifier("suggestion-dismiss")
      }
      .disabled(readOnly)
    }
    .padding(.vertical, 4)
  }
}

/// One collection: its items in its order in the library's grid, opened in the normal viewer, and
/// the ones this phone cannot find listed above it as missing.
struct CollectionScreen: View {
  let id: String
  let title: String
  /// The list behind, after a change here.
  let changed: () async -> Void
  @Environment(AppModel.self) private var model
  @Environment(\.dismiss) private var dismissScreen
  @State private var contents: CollectionContents?
  @State private var failure: String?
  @State private var picking = false
  @State private var renameShown = false
  @State private var renameText = ""
  @State private var pinned = false

  private var collections: CollectionsService { model.services.collections }

  private var shown: [(entry: CollectionEntry, item: MediaItem)] {
    (contents?.entries ?? []).compactMap { e in e.item.map { (e, $0) } }
  }

  private var missing: [CollectionEntry] { (contents?.entries ?? []).filter { $0.item == nil } }

  var body: some View {
    Group {
      if let contents {
        let present = shown
        let entries = GridSource(entries: present.enumerated().map { GridEntry(item: $0.element.item, position: $0.offset) })
        if present.isEmpty {
          ScrollView {
            VStack(alignment: .leading, spacing: 0) {
              missingRows
              if contents.entries.isEmpty {
                Text(CollectionCopy.albumEmpty).font(.subheadline).foregroundStyle(Theme.body)
                  .padding(24)
              }
            }
          }
        } else {
          MediaGrid(sections: [GridSection(id: "all", title: nil, range: 0..<present.count)], entries: entries,
                    context: "collection-\(id)") { missingRows }
            .environment(\.tileActions, actions(for:))
        }
      } else {
        GridSkeleton()
      }
    }
    .background(Theme.ground)
    .navigationTitle(contents?.name ?? title)
    .navigationBarTitleDisplayMode(.inline)
    .toolbar {
      ToolbarItem(placement: .topBarTrailing) {
        Button { picking = true } label: { Label("Add", systemImage: "plus") }
          .accessibilityIdentifier("collection-add")
      }
      ToolbarItem(placement: .topBarTrailing) {
        Menu {
          Button {
            renameText = contents?.name ?? title
            renameShown = true
          } label: { Label("Rename", systemImage: "pencil") }
          Button { act { try await collections.setPinned(!pinned, id) } } label: {
            Label(pinned ? "Unpin" : "Pin", systemImage: pinned ? "pin.slash" : "pin")
          }
          Button(role: .destructive) {
            Task {
              do {
                try await collections.delete(id)
                await changed()
                dismissScreen()
              } catch {
                failure = CollectionCopy.failure(error)
              }
            }
          } label: { Label("Delete Album", systemImage: "trash") }
        } label: { Label("More", systemImage: "ellipsis") }
          .accessibilityIdentifier("collection-more")
      }
    }
    .alert("Rename", isPresented: $renameShown) {
      TextField("Name", text: $renameText)
      Button("Rename") {
        let name = renameText
        act { try await collections.rename(id, to: name) }
      }
      Button("Cancel", role: .cancel) {}
    }
    .alert(failure ?? "", isPresented: Binding(get: { failure != nil }, set: { if !$0 { failure = nil } })) {
      Button("OK", role: .cancel) {}
    }
    .sheet(isPresented: $picking) {
      ItemPicker(title: "Add to “\(contents?.name ?? title)”") { items in
        act { try await collections.add(items, to: id) }
      }
      .environment(model)
    }
    .task { await reload() }
    .onReceive(NotificationCenter.default.publisher(for: CollectionCopy.changed)) { _ in Task { await reload() } }
  }

  @ViewBuilder
  private var missingRows: some View {
    let gone = missing
    if !gone.isEmpty {
      VStack(alignment: .leading, spacing: 8) {
        Text(contents?.unreachable == true ? CollectionCopy.unreachable(gone.count) : CollectionCopy.missing(gone.count))
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
        ForEach(gone) { entry in
          HStack(spacing: 12) {
            Theme.lifted.frame(width: 44, height: 44)
              .overlay { Image(systemName: "questionmark.square.dashed").foregroundStyle(Theme.body) }
              .clipShape(RoundedRectangle(cornerRadius: 6))
            VStack(alignment: .leading, spacing: 2) {
              Text(entry.name).foregroundStyle(Theme.title).lineLimit(1).truncationMode(.middle)
              Text(contents?.unreachable == true ? "Unavailable" : "Missing").font(.caption).foregroundStyle(Theme.warm)
            }
            Spacer()
            Button("Remove", role: .destructive) { act { try await collections.remove(entries: [entry.id], from: id) } }
              .buttonStyle(.borderless)
          }
          .accessibilityElement(children: .combine)
          .accessibilityIdentifier("missing:\(entry.name)")
        }
      }
      .padding(Theme.inset)
      .background(RoundedRectangle(cornerRadius: Theme.cardRadius).fill(Theme.surface))
      .padding(.horizontal, Theme.inset)
      .padding(.vertical, 8)
    }
  }

  /// A tile's menu: its place in the album, the cover, and Remove.
  private func actions(for item: MediaItem) -> [TileAction] {
    let present = shown
    guard let at = present.firstIndex(where: { $0.item.id == item.id }) else { return [] }
    let entry = present[at].entry.id
    var out = [TileAction(id: "cover", title: "Make Cover", systemImage: "photo.badge.checkmark") {
      act { try await collections.setCover(entry, of: id) }
    }]
    if at > 0 {
      let before = present[at - 1].entry.id
      out.append(TileAction(id: "earlier", title: "Move Earlier", systemImage: "arrow.left") {
        act { try await collections.move(entry: entry, before: before, in: id) }
      })
    }
    if at + 1 < present.count {
      let before = at + 2 < present.count ? present[at + 2].entry.id : nil
      out.append(TileAction(id: "later", title: "Move Later", systemImage: "arrow.right") {
        act { try await collections.move(entry: entry, before: before, in: id) }
      })
    }
    out.append(TileAction(id: "remove", title: "Remove from Album", systemImage: "minus.circle", destructive: true) {
      act { try await collections.remove(entries: [entry], from: id) }
    })
    return out
  }

  private func act(_ change: @escaping @Sendable () async throws -> Void) {
    Task {
      do { try await change() } catch { failure = CollectionCopy.failure(error) }
      await reload()
      await changed()
    }
  }

  private func reload() async {
    do {
      contents = try await collections.contents(of: id)
      pinned = (try? await collections.list())?.live.first { $0.id == id }?.pinned ?? false
    } catch {
      if contents == nil { contents = CollectionContents(id: id, name: title, entries: [], coverEntry: nil) }
      failure = CollectionCopy.failure(error)
    }
  }
}

/// Add to Album: the albums, with a check by those that already hold every item given, and New Album.
struct AddToCollectionSheet: View {
  let items: [MediaItem]
  @Environment(AppModel.self) private var model
  @Environment(\.dismiss) private var dismiss
  @State private var list = CollectionsList.empty
  @State private var holding: Set<String> = []
  @State private var naming = false
  @State private var newName = ""
  @State private var failure: String?

  private var collections: CollectionsService { model.services.collections }

  var body: some View {
    NavigationStack {
      List {
        Button {
          newName = ""
          naming = true
        } label: { Label(CollectionCopy.newAlbum + "…", systemImage: "plus") }
          .accessibilityIdentifier("add-to-new")
        ForEach(list.live.filter { $0.kind == .album }) { summary in
          Button {
            Task {
              do {
                try await collections.add(items, to: summary.id)
                NotificationCenter.default.post(name: CollectionCopy.changed, object: nil)
                dismiss()
              } catch {
                failure = CollectionCopy.failure(error)
              }
            }
          } label: {
            HStack(spacing: 12) {
              CoverThumb(item: summary.cover, side: 44)
              Text(summary.name).foregroundStyle(Theme.title)
              Spacer()
              if holding.contains(summary.id) {
                Image(systemName: "checkmark").foregroundStyle(Theme.accent).accessibilityLabel("Already in it")
              }
            }
          }
          .accessibilityIdentifier("add-to:\(summary.name)")
        }
      }
      .disabled(list.readOnly)
      .navigationTitle(items.count == 1 ? "Add to Album" : "Add \(items.count) to Album")
      .navigationBarTitleDisplayMode(.inline)
      .toolbar { ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } } }
      .alert(CollectionCopy.newAlbum, isPresented: $naming) {
        TextField("Name", text: $newName)
        Button("Create") {
          let name = newName.trimmingCharacters(in: .whitespaces)
          guard !name.isEmpty else { return }
          Task {
            do {
              _ = try await collections.create(named: name, with: items)
              NotificationCenter.default.post(name: CollectionCopy.changed, object: nil)
              dismiss()
            } catch {
              failure = CollectionCopy.failure(error)
            }
          }
        }
        Button("Cancel", role: .cancel) {}
      }
      .alert(failure ?? "", isPresented: Binding(get: { failure != nil }, set: { if !$0 { failure = nil } })) {
        Button("OK", role: .cancel) {}
      }
      .task {
        list = (try? await collections.list()) ?? .empty
        if items.count == 1, let only = items.first { holding = await collections.containing(only) }
      }
    }
    .presentationDetents([.medium, .large])
  }
}

/// The library's photos and clips with a check on each one chosen, for an album's Add.
struct ItemPicker: View {
  let title: String
  let done: ([MediaItem]) -> Void
  @Environment(AppModel.self) private var model
  @Environment(\.dismiss) private var dismiss
  @State private var list: (any MediaList)?
  @State private var chosen: [MediaID: MediaItem] = [:]
  @State private var order: [MediaID] = []

  private let columns = [GridItem(.adaptive(minimum: 96), spacing: 2)]

  var body: some View {
    NavigationStack {
      Group {
        if let list {
          ScrollView {
            LazyVGrid(columns: columns, spacing: 2) {
              ForEach(0..<list.count, id: \.self) { index in
                let item = list.item(at: index)
                let on = chosen[item.id] != nil
                Button { toggle(item) } label: {
                  MediaTile(entry: GridEntry(item: item, position: index), images: model.services.images)
                    .overlay(alignment: .topTrailing) {
                      Image(systemName: on ? "checkmark.circle.fill" : "circle")
                        .font(.title3)
                        .symbolRenderingMode(.palette)
                        .foregroundStyle(.white, on ? Theme.accent : .black.opacity(0.25))
                        .padding(6)
                    }
                }
                .buttonStyle(TileButtonStyle())
                .accessibilityAddTraits(on ? .isSelected : [])
                .accessibilityIdentifier("pick:\(item.id.raw)")
              }
            }
          }
        } else {
          GridSkeleton()
        }
      }
      .background(Theme.ground)
      .navigationTitle(title)
      .navigationBarTitleDisplayMode(.inline)
      .toolbar {
        ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
        ToolbarItem(placement: .confirmationAction) {
          Button(chosen.isEmpty ? "Add" : "Add \(chosen.count)") {
            done(order.compactMap { chosen[$0] })
            dismiss()
          }
          .disabled(chosen.isEmpty)
          .accessibilityIdentifier("pick-done")
        }
      }
      .task { list = try? await model.services.library.list(in: .everything) }
    }
  }

  private func toggle(_ item: MediaItem) {
    if chosen.removeValue(forKey: item.id) != nil {
      order.removeAll { $0 == item.id }
    } else {
      chosen[item.id] = item
      order.append(item.id)
    }
  }
}
