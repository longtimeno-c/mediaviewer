// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/albums.md (#819): the Collections view. One screen over the window, laid out as
// Settings is (a title row, the page, a footer with Done): the owner's albums and the kept
// collections (pinned first, then their order), the suggestions on offer with Keep and
// Dismiss, and Recently deleted. A collection opens in the viewer as a list, as a search
// result does (Back to folder returns), or as a slideshow. Its items page lists every
// reference, a file that is gone included (marked Missing, never dropped).
//
// Every read and edit is one mv_albums_call verb on a worker (mv_chrome_albums_call): it
// reads and writes the albums file and reads media files. The host opens this view for one
// of three things (mv_chrome_collections_request): the view, adding the selection to an
// album, or the folder on screen as an album.
//
// Keyboard-complete. Lists: ↑ ↓ choose, Return opens (or adds, keeps, restores), ⌘↑ ⌘↓
// reorder, Delete deletes (removes an item, dismisses a suggestion), → the items page,
// ← and Esc back. Collections: R rename, P pin, S slideshow, N new album, F album from
// folder. Items: C cover. Tab reaches every button.
import AppKit
import MVChromeBridge
import SwiftUI

@MainActor
final class CollectionsStore: ObservableObject {
  static let shared = CollectionsStore()

  enum Page: Equatable { case list, items(String), add, folder }
  enum Entry: Equatable, Hashable { case suggestion(String), collection(String), deleted(String) }

  @Published var page: Page = .list
  @Published private(set) var rows: [CollectionRow] = []
  @Published private(set) var deleted: [DeletedCollection] = []
  @Published private(set) var readOnly = false
  @Published private(set) var suggestionState: SuggestionState = .unavailable
  @Published private(set) var cards: [SuggestionCard] = []
  @Published private(set) var items = CollectionItems()
  @Published var message = ""
  @Published var cursor = 0
  @Published var itemCursor = 0
  /// The selection the host passed for Add to Album, and the folder on screen ("" none).
  @Published private(set) var addPaths: [String] = []
  @Published private(set) var folder = ""
  /// Opened straight into adding or a folder album: Esc there closes, not back to the list.
  private(set) var direct = false

  private var active = false
  private var generation: UInt64 = .max
  /// #833: covers are chosen again when the sensitive set changes (a blurred picture is a
  /// cover only when chosen or alone).
  private var sensitiveGeneration: UInt64 = .max
  private var askedSuggestionsAt: CFAbsoluteTime = 0

  private init() {
    ChromePulse.shared.add { [weak self] in self?.poll() ?? false }
  }

  // MARK: the bridge

  /// One verb, its answer read whole: a read that outgrows the buffer is asked again
  /// (reads change nothing; an edit's answer is short and never cut). [worker]
  nonisolated static func isRead(_ request: String) -> Bool {
    let verb = (CollectionsJSON.object(request)["do"] as? String) ?? ""
    return ["list", "items", "suggestions", "containing", "pending"].contains(verb)
  }

  nonisolated static func call(_ request: String) -> String {
    var size = 256 * 1024
    for _ in 0..<4 {
      var buf = [CChar](repeating: 0, count: size)
      let need = Int(buf.withUnsafeMutableBufferPointer { b in
        request.withCString { mv_chrome_albums_call($0, b.baseAddress, Int32(b.count)) }
      })
      if need < size { return String(cString: buf) }
      // Only a read is asked again: an edit is never run twice (and its answer is short).
      guard Self.isRead(request) else { return String(cString: buf) }
      size = need + 4096
    }
    return "{\"error\":\"MV_ERR_OUT_OF_MEMORY\"}"
  }

  /// Runs `request` on a worker, then `done` with its answer here; a refusal is said in the
  /// footer instead. The view re-reads once the albums' generation moves.
  /// An edit on its way: a second submit (Return pressed twice) waits for none and is dropped,
  /// so it never makes the same album twice.
  private var editing = false

  func perform(_ request: String, done: @escaping @MainActor (String) -> Void = { _ in }) {
    let isEdit = !Self.isRead(request)
    if isEdit {
      if editing { return }
      editing = true
    }
    Task.detached(priority: .userInitiated) {
      let answer = Self.call(request)
      await MainActor.run {
        if isEdit { self.editing = false }
        if let error = CollectionsJSON.error(answer) {
          self.message = CollectionWords.error(error)
          NSSound.beep()
        } else {
          done(answer)
        }
        _ = self.poll()
      }
    }
  }

  // MARK: life

  /// The view appeared: what the host opened it for, and a fresh read.
  func begin() {
    let need = Int(mv_chrome_collections_request(nil, 0))
    var text = "{}"
    if need > 0 {
      var buf = [CChar](repeating: 0, count: need + 1)
      _ = buf.withUnsafeMutableBufferPointer { mv_chrome_collections_request($0.baseAddress, Int32($0.count)) }
      text = String(cString: buf)
    }
    let o = CollectionsJSON.object(text)
    addPaths = o["paths"] as? [String] ?? []
    folder = o["folder"] as? String ?? ""
    switch o["mode"] as? String {
    case "add": page = .add; direct = true
    case "folder": page = .folder; direct = true
    default: page = .list; direct = false
    }
    message = ""
    cursor = 0
    itemCursor = 0
    active = true
    generation = .max
    askedSuggestionsAt = 0
    _ = poll()
  }

  func end() { active = false }

  func close() { mv_chrome_collections_close() }

  /// Re-reads when the albums changed; asks again for suggestions while they are computing.
  private func poll() -> Bool {
    guard active else { return false }
    let g = mv_chrome_albums_generation()
    let sensitive = mv_chrome_sensitive_generation()
    if g != generation || sensitive != sensitiveGeneration {
      generation = g
      sensitiveGeneration = sensitive
      reload()
    }
    let now = CFAbsoluteTimeGetCurrent()
    if askedSuggestionsAt == 0 || (suggestionState == .computing && now - askedSuggestionsAt > 2) {
      askedSuggestionsAt = now
      Task.detached(priority: .utility) {
        let answer = Self.call(CollectionsJSON.request("suggestions"))
        let got = CollectionsJSON.suggestions(answer)
        await MainActor.run {
          self.suggestionState = got.state
          if self.cards != got.cards { self.cards = got.cards }
        }
      }
    }
    return suggestionState == .computing
  }

  private func reload() {
    var itemsID: String?
    if case .items(let id) = page { itemsID = id }
    Task.detached(priority: .userInitiated) { [itemsID] in
      let list = CollectionsJSON.listing(Self.call(CollectionsJSON.request("list")))
      let items = itemsID.flatMap { CollectionsJSON.items(Self.call(CollectionsJSON.request("items", ["id": $0]))) }
      await MainActor.run {
        if self.rows != list.rows { self.rows = list.rows }
        if self.deleted != list.deleted { self.deleted = list.deleted }
        self.readOnly = list.readOnly
        if let items, self.items != items { self.items = items }
        self.clampCursors()
      }
    }
    // Answered suggestions drop out of the offer.
    askedSuggestionsAt = 0
  }

  // MARK: the list page

  var entries: [Entry] {
    cards.map { .suggestion($0.id) } + rows.map { .collection($0.id) } + deleted.map { .deleted($0.id) }
  }

  var currentEntry: Entry? {
    let e = entries
    return cursor >= 0 && cursor < e.count ? e[cursor] : nil
  }

  func row(_ id: String) -> CollectionRow? { rows.first { $0.id == id } }

  private func clampCursors() {
    cursor = min(max(cursor, 0), max(entries.count - 1, 0))
    itemCursor = min(max(itemCursor, 0), max(items.items.count - 1, 0))
  }

  func select(_ entry: Entry) {
    if let i = entries.firstIndex(of: entry) { cursor = i }
  }

  func step(_ delta: Int) {
    switch page {
    case .items: itemCursor = min(max(itemCursor + delta, 0), max(items.items.count - 1, 0))
    case .add: cursor = min(max(cursor + delta, 0), max(addTargets.count, 0))  // 0 is "New album"
    default: cursor = min(max(cursor + delta, 0), max(entries.count - 1, 0))
    }
  }

  /// Opens a collection in the viewer: its items read now (a followed folder's from the
  /// folder), those that are gone left out and counted in the title. how: 0 canvas, 1 gallery,
  /// 2 slideshow.
  func open(_ id: String, how: Int32, at entry: String? = nil) {
    perform(CollectionsJSON.request("items", ["id": id])) { answer in
      guard let got = CollectionsJSON.items(answer) else { return }
      let shown = got.items.filter { !$0.missing && !$0.path.isEmpty }
      guard !shown.isEmpty else {
        self.message = got.items.isEmpty ? "\(got.name) has nothing in it yet." : "None of \(got.name)'s items can be found."
        NSSound.beep()
        return
      }
      let select = entry.flatMap { e in shown.firstIndex { $0.entry == e } } ?? 0
      let title = CollectionWords.listTitle(got.name, missing: got.items.count - shown.count)
      Self.openList(title: title, paths: shown.map(\.path), select: select, how: how)
    }
  }

  private static func openList(title: String, paths: [String], select: Int, how: Int32) {
    var cstrings = paths.map { strdup($0) }
    defer { cstrings.forEach { free($0) } }
    let ok = cstrings.withUnsafeMutableBufferPointer { b -> Bool in
      b.withMemoryRebound(to: UnsafePointer<CChar>?.self) { r in
        title.withCString { mv_chrome_open_collection($0, r.baseAddress, Int32(r.count), Int32(select), how) }
      }
    }
    if !ok { NSSound.beep() }
  }

  func showItems(_ id: String) {
    items = CollectionItems(id: id, name: row(id)?.name ?? "")
    itemCursor = 0
    page = .items(id)
    message = ""
    generation = .max
    _ = poll()
  }

  func backToList() {
    if direct { return close() }
    if case .items(let id) = page { page = .list; select(.collection(id)) } else { page = .list }
    message = ""
  }

  func create(_ name: String, items: [String] = [], done: @escaping @MainActor (String) -> Void = { _ in }) {
    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmed.isEmpty else { return NSSound.beep() }
    var fields: [String: Any] = ["name": trimmed]
    if !items.isEmpty { fields["items"] = items }
    perform(CollectionsJSON.request("create", fields)) { answer in
      let id = CollectionsJSON.object(answer)["id"] as? String ?? ""
      done(id)
    }
  }

  func rename(_ id: String, to name: String) {
    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !trimmed.isEmpty, trimmed != row(id)?.name else { return }
    perform(CollectionsJSON.request("rename", ["id": id, "name": trimmed]))
  }

  func togglePin(_ id: String) {
    guard let r = row(id) else { return }
    perform(CollectionsJSON.request("pin", ["id": id, "pinned": !r.pinned]))
  }

  func moveCollection(_ id: String, by delta: Int) {
    guard let r = row(id), let i = rows.firstIndex(of: r) else { return }
    let ids = rows.map(\.id)
    let pinnedEnd = rows.firstIndex { !$0.pinned } ?? rows.count
    let before = r.pinned
      ? CollectionOrder.before(ids, moving: i, by: delta, groupStart: 0, groupEnd: pinnedEnd)
      : CollectionOrder.before(ids, moving: i, by: delta, groupStart: pinnedEnd)
    guard let before else { return NSSound.beep() }
    cursor += delta
    perform(CollectionsJSON.request("order", ["id": id, "before": before]))
  }

  func delete(_ id: String) {
    let name = row(id)?.name ?? ""
    perform(CollectionsJSON.request("delete", ["id": id])) { _ in
      self.message = "Deleted \(name). It stays in Recently deleted for 30 days."
    }
  }

  func restore(_ id: String) {
    perform(CollectionsJSON.request("restore", ["id": id])) { _ in self.select(.collection(id)) }
  }

  func keep(_ card: SuggestionCard, name: String = "") {
    perform(CollectionsJSON.answer(card, keep: true, name: name)) { answer in
      if let id = CollectionsJSON.object(answer)["id"] as? String { self.select(.collection(id)) }
      self.message = "Kept \(name.isEmpty ? card.name : name)."
    }
  }

  func dismiss(_ card: SuggestionCard) {
    perform(CollectionsJSON.answer(card, keep: false)) { _ in self.message = "It won't be suggested again." }
  }

  // MARK: the items page

  var currentItem: CollectionItem? {
    itemCursor >= 0 && itemCursor < items.items.count ? items.items[itemCursor] : nil
  }

  func removeItem(_ item: CollectionItem) {
    guard !(row(items.id)?.follows ?? false) else { return followedRefusal() }
    perform(CollectionsJSON.request("remove", ["id": items.id, "entries": [item.entry]]))
  }

  func moveItem(by delta: Int) {
    guard !(row(items.id)?.follows ?? false) else { return followedRefusal() }
    let ids = items.items.map(\.entry)
    guard let before = CollectionOrder.before(ids, moving: itemCursor, by: delta) else { return NSSound.beep() }
    let entry = ids[itemCursor]
    itemCursor += delta
    perform(CollectionsJSON.request("move", ["id": items.id, "entry": entry, "before": before]))
  }

  func setCover(_ item: CollectionItem) {
    guard !(row(items.id)?.follows ?? false) else { return followedRefusal() }
    perform(CollectionsJSON.request("cover", ["id": items.id, "entry": item.entry])) { _ in
      self.message = "\(item.name) is the cover."
    }
  }

  func stopFollowing() {
    perform(CollectionsJSON.request("follow", ["id": items.id, "follow": false])) { _ in
      self.message = "Now an album of its own: the folder's files as they are now."
    }
  }

  private func followedRefusal() {
    NSSound.beep()
    message = "This album is kept in step with its folder: the folder decides what is in it."
  }

  // MARK: adding and folders

  /// The albums the selection can go into: a followed folder's takes nothing.
  var addTargets: [CollectionRow] { rows.filter { !$0.follows } }

  func add(to id: String) {
    let name = row(id)?.name ?? ""
    let asked = addPaths.count
    perform(CollectionsJSON.request("add", ["id": id, "items": addPaths])) { answer in
      let reply = CollectionsJSON.object(answer)
      let added = (reply["count"] as? Int) ?? (reply["entries"] as? [Any])?.count ?? 0
      self.finishAdding(CollectionWords.added(added, of: asked, to: name))
    }
  }

  func addToNew(_ name: String) {
    let asked = addPaths.count
    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
    create(name, items: addPaths) { _ in self.finishAdding(CollectionWords.added(asked, of: asked, to: trimmed)) }
  }

  private func finishAdding(_ words: String) {
    if direct {
      words.withCString { mv_chrome_collections_notice($0) }
      close()
    } else {
      message = words
      page = .list
    }
  }

  var folderName: String { (folder as NSString).lastPathComponent }

  func makeFromFolder(name: String, follow: Bool, subfolders: Bool) {
    guard !folder.isEmpty else { return NSSound.beep() }
    var fields: [String: Any] = ["path": folder, "follow": follow, "subfolders": subfolders]
    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
    if !trimmed.isEmpty { fields["name"] = trimmed }
    perform(CollectionsJSON.request("from_folder", fields)) { answer in
      let id = CollectionsJSON.object(answer)["id"] as? String ?? ""
      self.direct = false
      self.page = .list
      self.message = follow ? "Made \(trimmed.isEmpty ? self.folderName : trimmed), kept in step with its folder."
                            : "Made \(trimmed.isEmpty ? self.folderName : trimmed) from the folder's files."
      self.generation = .max
      _ = self.poll()
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) { self.select(.collection(id)) }
    }
  }
}

// MARK: - the view

struct CollectionsView: View {
  @ObservedObject private var store = CollectionsStore.shared
  @ObservedObject private var thumbs = SlotThumbs.shared
  @FocusState private var focus: Field?
  /// An inline name being typed: a new album, a rename, a suggestion's name before Keep.
  @State private var editing: Editing?
  @State private var text = ""
  // The folder page's choices.
  @State private var follow = false
  @State private var subfolders = false

  enum Field: Hashable { case list, name }
  enum Editing: Equatable { case newAlbum, rename(String), keep(String), addNew, folderName }

  var body: some View {
    VStack(spacing: 0) {
      header
      Rectangle().fill(MVTheme.hairline).frame(height: 1)
      ScrollViewReader { scroll in
        ScrollView {
          VStack(alignment: .leading, spacing: MVTheme.space(8)) {
            switch store.page {
            case .list: listPage
            case .items: itemsPage
            case .add: addPage
            case .folder: folderPage
            }
          }
          .padding(MVTheme.space(24))
          .frame(maxWidth: 900, alignment: .leading)
          .frame(maxWidth: .infinity)
        }
        .onChange(of: store.cursor) { _, _ in scrollToCursor(scroll) }
        .onChange(of: store.itemCursor) { _, _ in scrollToCursor(scroll) }
      }
      .frame(maxWidth: .infinity, maxHeight: .infinity)
      Rectangle().fill(MVTheme.hairline).frame(height: 1)
      footer
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .background(ThemeField())
    .focusable()
    .focused($focus, equals: .list)
    .focusEffectDisabled()
    .onKeyPress(phases: [.down, .repeat]) { press in key(press) }
    .onAppear {
      store.begin()
      if store.page == .folder { startEditing(.folderName, store.folderName) } else { focus = .list }
    }
    .onDisappear { store.end() }
    .onChange(of: store.page) { _, page in
      if page == .folder { startEditing(.folderName, store.folderName) } else if editing == nil { focus = .list }
    }
  }

  // MARK: frame

  private var title: String {
    switch store.page {
    case .list: return "Collections"
    case .items: return store.items.name.isEmpty ? "Collection" : store.items.name
    case .add: return "Add \(CollectionWords.items(store.addPaths.count)) to an album"
    case .folder: return "Album from folder"
    }
  }

  private var header: some View {
    HStack(spacing: MVTheme.space(12)) {
      if store.page != .list && !store.direct {
        SettingsButton(title: "‹ Collections") { cancelEditing(); store.backToList() }
          .accessibilityLabel("Back to Collections")
      }
      Text(title).font(MVTheme.font(24)).foregroundStyle(MVTheme.title).lineLimit(1)
      Spacer(minLength: 0)
      if store.page == .list {
        SettingsButton(title: "New Album") { startEditing(.newAlbum, "") }.disabled(store.readOnly)
        SettingsButton(title: "Album from Folder…") { store.page = .folder }
          .disabled(store.folder.isEmpty || store.readOnly)
          .help(store.folder.isEmpty ? "Open a folder on this Mac first." : "Make an album from \(store.folderName).")
      }
    }
    .padding(.horizontal, MVTheme.space(24)).padding(.vertical, MVTheme.space(18))
  }

  private var hint: String {
    switch store.page {
    case .list: return "↑ ↓ choose · Return open · S slideshow · → items · R rename · P pin · ⌘↑ ⌘↓ order · ⌫ delete"
    case .items: return "↑ ↓ choose · Return open here · ⌫ remove · ⌘↑ ⌘↓ order · C cover · Esc back"
    case .add: return "↑ ↓ choose · Return add · Esc cancel"
    case .folder: return "Return make the album · Esc cancel"
    }
  }

  private var footer: some View {
    HStack(spacing: MVTheme.space(12)) {
      Text(store.message.isEmpty ? hint : store.message)
        .font(MVTheme.font(12)).foregroundStyle(MVTheme.body).lineLimit(2)
        .accessibilityAddTraits(.updatesFrequently)
      Spacer()
      SettingsButton(title: "Done") { store.close() }
    }
    .padding(.horizontal, MVTheme.space(24)).padding(.vertical, MVTheme.space(12))
  }

  private func scrollToCursor(_ scroll: ScrollViewProxy) {
    switch store.page {
    case .items: if let i = store.currentItem { scroll.scrollTo(i.id) }
    case .list: if let e = store.currentEntry { scroll.scrollTo(e) }
    case .add: scroll.scrollTo(store.cursor == 0 ? "new" : (store.addTargets[safe: store.cursor - 1]?.id ?? ""))
    case .folder: break
    }
  }

  // MARK: rows

  private func thumb(_ path: String, size: CGFloat, missing: Bool = false) -> some View {
    RoundedRectangle(cornerRadius: MVTheme.radius(6))
      .fill(MVTheme.surface2)
      .frame(width: size, height: size)
      .overlay {
        if missing {
          Image(systemName: "questionmark.square.dashed").foregroundStyle(MVTheme.body)
        } else if let image = thumbs.images[path] {
          Image(nsImage: image).resizable().aspectRatio(contentMode: .fill)
            .frame(width: size, height: size).clipped()
        } else if path.isEmpty {
          Image(systemName: "photo.on.rectangle").foregroundStyle(MVTheme.body)
        }
      }
      .clipShape(RoundedRectangle(cornerRadius: MVTheme.radius(6)))
      .onAppear { if !path.isEmpty && !missing { thumbs.want(path) } }
      .accessibilityHidden(true)
  }

  /// One surface per row; the keyboard's row has the selection wash.
  private func rowShell<Content: View>(selected: Bool, @ViewBuilder _ content: () -> Content) -> some View {
    HStack(spacing: MVTheme.space(12)) { content() }
      .padding(MVTheme.space(10))
      .frame(maxWidth: .infinity, alignment: .leading)
      .background(RoundedRectangle(cornerRadius: MVTheme.radius(8))
        .fill(selected ? MVTheme.selectionWash : MVTheme.surface))
      .settingsCardOutline(MVTheme.radius(8))
      .contentShape(Rectangle())
  }

  private func nameField(_ prompt: String, onSubmit: @escaping () -> Void) -> some View {
    TextField(prompt, text: $text)
      .textFieldStyle(.roundedBorder)
      .font(MVTheme.font())
      .focused($focus, equals: .name)
      .onSubmit(onSubmit)
      .onExitCommand { cancelEditing() }
      .frame(maxWidth: 360)
  }

  private func startEditing(_ what: Editing, _ initial: String) {
    editing = what
    text = initial
    DispatchQueue.main.async { focus = .name }
  }

  private func cancelEditing() {
    editing = nil
    text = ""
    focus = .list
    if store.page == .folder && store.direct { store.close() }
  }

  private func finishEditing() {
    let what = editing
    let name = text
    editing = nil
    text = ""
    focus = .list
    switch what {
    case .newAlbum: store.create(name) { id in store.select(.collection(id)) }
    case .rename(let id): store.rename(id, to: name)
    case .keep(let id): if let card = store.cards.first(where: { $0.id == id }) { store.keep(card, name: name) }
    case .addNew: store.addToNew(name)
    case .folderName: store.makeFromFolder(name: name, follow: follow, subfolders: subfolders)
    case nil: if store.page == .folder { store.makeFromFolder(name: name, follow: follow, subfolders: subfolders) }
    }
  }

  // MARK: the list page

  @ViewBuilder private var listPage: some View {
    if store.readOnly {
      Text("The albums file can't be read just now, so nothing here can be changed.")
        .font(MVTheme.font(13)).foregroundStyle(MVTheme.warm)
    }
    suggestionsSection
    SettingsSectionTitle(title: "Albums and collections")
    if editing == .newAlbum {
      HStack(spacing: MVTheme.space(8)) {
        nameField("Album name", onSubmit: finishEditing)
        SettingsButton(title: "Create") { finishEditing() }
        SettingsButton(title: "Cancel") { cancelEditing() }
      }
    }
    if store.rows.isEmpty {
      Text("No albums yet. New Album makes one; ⇧⌘L adds the photos you've marked to an album.")
        .font(MVTheme.font(13)).foregroundStyle(MVTheme.body)
    }
    ForEach(store.rows) { row in collectionRow(row).id(CollectionsStore.Entry.collection(row.id)) }
    if !store.deleted.isEmpty {
      SettingsSectionTitle(title: "Recently deleted")
      ForEach(store.deleted) { d in
        let selected = store.currentEntry == .deleted(d.id)
        rowShell(selected: selected) {
          VStack(alignment: .leading, spacing: MVTheme.space(2)) {
            Text(d.name).font(MVTheme.font()).foregroundStyle(MVTheme.title)
            Text(CollectionWords.items(d.count)).font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
          }
          Spacer(minLength: 0)
          SettingsButton(title: "Restore") { store.restore(d.id) }.disabled(store.readOnly)
        }
        .onTapGesture { store.select(.deleted(d.id)); focus = .list }
        .id(CollectionsStore.Entry.deleted(d.id))
      }
    }
  }

  @ViewBuilder private var suggestionsSection: some View {
    switch store.suggestionState {
    case .computing where store.cards.isEmpty:
      SettingsSectionTitle(title: "Suggested")
      Text("Looking through your library for suggestions…").font(MVTheme.font(13)).foregroundStyle(MVTheme.body)
    case .unavailable where store.cards.isEmpty:
      Text("Suggested collections (trips, people, places) come from Local search when it is installed.")
        .font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
    default:
      if !store.cards.isEmpty {
        SettingsSectionTitle(title: "Suggested")
        ForEach(store.cards) { card in suggestionRow(card).id(CollectionsStore.Entry.suggestion(card.id)) }
      }
    }
  }

  private func suggestionRow(_ card: SuggestionCard) -> some View {
    let selected = store.currentEntry == .suggestion(card.id)
    return rowShell(selected: selected) {
      thumb(card.coverPath, size: 56)
      VStack(alignment: .leading, spacing: MVTheme.space(2)) {
        if editing == .keep(card.id) {
          nameField("Name", onSubmit: finishEditing)
        } else {
          Text(card.name).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
        }
        Text(card.reason.isEmpty ? "\(CollectionWords.items(card.count)) · \(CollectionWords.kind(card.kind))" : card.reason)
          .font(MVTheme.font(12)).foregroundStyle(MVTheme.body).lineLimit(2)
      }
      Spacer(minLength: 0)
      if editing == .keep(card.id) {
        SettingsButton(title: "Keep") { finishEditing() }
        SettingsButton(title: "Cancel") { cancelEditing() }
      } else {
        SettingsButton(title: "Keep") { store.keep(card) }.disabled(store.readOnly)
        SettingsButton(title: "Rename and Keep…") { store.select(.suggestion(card.id)); startEditing(.keep(card.id), card.name) }
          .disabled(store.readOnly)
        SettingsButton(title: "Dismiss") { store.dismiss(card) }.disabled(store.readOnly)
      }
    }
    .onTapGesture { store.select(.suggestion(card.id)); focus = .list }
    .accessibilityElement(children: .contain)
    .accessibilityLabel("Suggested: \(card.name)")
  }

  private func collectionRow(_ row: CollectionRow) -> some View {
    let selected = store.currentEntry == .collection(row.id)
    return rowShell(selected: selected) {
      thumb(row.cover, size: 64)
      VStack(alignment: .leading, spacing: MVTheme.space(2)) {
        if editing == .rename(row.id) {
          nameField("Name", onSubmit: finishEditing)
        } else {
          HStack(spacing: MVTheme.space(6)) {
            if row.pinned { Image(systemName: "pin.fill").font(.system(size: 11)).foregroundStyle(MVTheme.body) }
            Text(row.name).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
          }
        }
        Text(row.detail).font(MVTheme.font(12)).foregroundStyle(MVTheme.body).lineLimit(1)
      }
      Spacer(minLength: 0)
      if selected && editing == nil {
        HStack(spacing: MVTheme.space(6)) {
          SettingsButton(title: "Open") { store.open(row.id, how: 0) }
          SettingsButton(title: "Slideshow") { store.open(row.id, how: 2) }
          SettingsButton(title: "Items") { store.showItems(row.id) }
          SettingsButton(title: "Rename") { startEditing(.rename(row.id), row.name) }.disabled(store.readOnly)
          SettingsButton(title: row.pinned ? "Unpin" : "Pin") { store.togglePin(row.id) }.disabled(store.readOnly)
          SettingsButton(title: "Delete") { store.delete(row.id) }.disabled(store.readOnly)
        }
      }
    }
    .onTapGesture(count: 2) { store.open(row.id, how: 0) }
    .onTapGesture { store.select(.collection(row.id)); focus = .list }
    .accessibilityElement(children: .contain)
    .accessibilityLabel("\(row.name), \(row.detail)\(row.pinned ? ", pinned" : "")")
  }

  // MARK: the items page

  @ViewBuilder private var itemsPage: some View {
    let follows = store.row(store.items.id)?.follows ?? false
    HStack(spacing: MVTheme.space(8)) {
      Text(itemsSummary).font(MVTheme.font(13)).foregroundStyle(MVTheme.body)
      Spacer(minLength: 0)
      SettingsButton(title: "Open") { store.open(store.items.id, how: 0) }
      SettingsButton(title: "Gallery") { store.open(store.items.id, how: 1) }
      SettingsButton(title: "Slideshow") { store.open(store.items.id, how: 2) }
      if follows {
        SettingsButton(title: "Stop Following Folder") { store.stopFollowing() }.disabled(store.readOnly)
      }
    }
    if store.items.folderMissing {
      Text("The folder can't be read just now (a drive unplugged, or the folder renamed). These are the items it had.")
        .font(MVTheme.font(13)).foregroundStyle(MVTheme.warm)
    }
    if store.items.items.isEmpty {
      Text("Nothing in it yet. In the viewer, ⇧⌘L adds the marked photos, or the one on screen.")
        .font(MVTheme.font(13)).foregroundStyle(MVTheme.body)
    }
    ForEach(Array(store.items.items.enumerated()), id: \.element.id) { i, item in
      itemRow(item, selected: i == store.itemCursor, follows: follows)
        .onTapGesture(count: 2) { if !item.missing { store.open(store.items.id, how: 0, at: item.entry) } }
        .onTapGesture { store.itemCursor = i; focus = .list }
        .id(item.id)
    }
  }

  private var itemsSummary: String {
    var words = CollectionWords.items(store.items.items.count)
    if store.items.missing > 0 { words += " · \(store.items.missing) missing" }
    if let r = store.row(store.items.id), r.follows {
      words += " · kept in step with \(r.folder)\(r.subfolders ? " and its subfolders" : "")"
    }
    return words
  }

  private func itemRow(_ item: CollectionItem, selected: Bool, follows: Bool) -> some View {
    rowShell(selected: selected) {
      thumb(item.path, size: 48, missing: item.missing)
      VStack(alignment: .leading, spacing: MVTheme.space(2)) {
        HStack(spacing: MVTheme.space(6)) {
          Text(item.name).font(MVTheme.font()).foregroundStyle(item.missing ? MVTheme.body : MVTheme.title).lineLimit(1)
          if item.missing {
            Text("Missing").font(MVTheme.font(12)).foregroundStyle(MVTheme.warm)
          } else if item.state == "moved" {
            Text("Found at its new place").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
          }
        }
        Text(item.path).font(MVTheme.font(11)).foregroundStyle(MVTheme.body).lineLimit(1).truncationMode(.middle)
      }
      Spacer(minLength: 0)
      if selected && !follows {
        HStack(spacing: MVTheme.space(6)) {
          SettingsButton(title: "Make Cover") { store.setCover(item) }.disabled(item.missing || store.readOnly)
          SettingsButton(title: "Remove") { store.removeItem(item) }.disabled(store.readOnly)
        }
      }
    }
    .accessibilityElement(children: .contain)
    .accessibilityLabel(item.missing ? "\(item.name), missing" : item.name)
  }

  // MARK: adding

  @ViewBuilder private var addPage: some View {
    rowShell(selected: store.cursor == 0) {
      if editing == .addNew {
        nameField("New album name", onSubmit: finishEditing)
        SettingsButton(title: "Create and Add") { finishEditing() }
        SettingsButton(title: "Cancel") { editing = nil; focus = .list }
      } else {
        Text("New album…").font(MVTheme.font()).foregroundStyle(MVTheme.title)
        Spacer(minLength: 0)
      }
    }
    .onTapGesture { store.cursor = 0; startEditing(.addNew, "") }
    .id("new")
    ForEach(Array(store.addTargets.enumerated()), id: \.element.id) { i, row in
      rowShell(selected: store.cursor == i + 1) {
        thumb(row.cover, size: 40)
        VStack(alignment: .leading, spacing: MVTheme.space(2)) {
          Text(row.name).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
          Text(row.detail).font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
        }
        Spacer(minLength: 0)
        if store.cursor == i + 1 { SettingsButton(title: "Add") { store.add(to: row.id) } }
      }
      .onTapGesture(count: 2) { store.add(to: row.id) }
      .onTapGesture { store.cursor = i + 1; focus = .list }
      .id(row.id)
    }
  }

  // MARK: a folder as an album

  @ViewBuilder private var folderPage: some View {
    Text(store.folder).font(MVTheme.font(13)).foregroundStyle(MVTheme.body).lineLimit(1).truncationMode(.middle)
    SettingsRow(title: "Name", detail: "", labelsContent: false) {
      nameField("Album name", onSubmit: finishEditing)
    }
    SettingsRow(title: "Kept in step with the folder",
                detail: follow ? "New files in the folder appear in the album and deleted ones go. While it follows, the folder decides what is in it."
                               : "Off: the album gets the folder's files as they are now, and is then an album like any other.") {
      Toggle("Kept in step with the folder", isOn: $follow).toggleStyle(.switch).fixedSize()
    }
    SettingsRow(title: "Include subfolders", detail: "Their photos and videos too.") {
      Toggle("Include subfolders", isOn: $subfolders).toggleStyle(.switch).fixedSize()
    }
    HStack {
      Spacer()
      SettingsButton(title: "Cancel") { cancelEditing(); store.backToList() }
      Button("Make Album") { makeFolderAlbum() }.buttonStyle(AccentButtonStyle()).disabled(store.readOnly)
    }
    Text("No file is moved, copied or changed: an album only points at them.")
      .font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
  }

  // MARK: keys

  private func key(_ press: KeyPress) -> KeyPress.Result {
    // A name being typed owns its keys (Return and Esc come through onSubmit / onExitCommand).
    if focus == .name { return .ignored }
    let command = press.modifiers.contains(.command)
    switch press.key {
    case .upArrow:
      if command { reorder(-1) } else { store.step(-1) }
      return .handled
    case .downArrow:
      if command { reorder(1) } else { store.step(1) }
      return .handled
    case .escape:
      escape()
      return .handled
    case .return:
      activate(gallery: command)
      return .handled
    case .delete, .deleteForward:
      deleteCurrent()
      return .handled
    case .rightArrow:
      if store.page == .list, case .collection(let id)? = store.currentEntry { store.showItems(id) }
      return .handled
    case .leftArrow:
      if store.page != .list { store.backToList() }
      return .handled
    default: break
    }
    guard !command, press.characters.count == 1 else { return .ignored }
    return letter(press.characters.lowercased()) ? .handled : .ignored
  }

  private func letter(_ c: String) -> Bool {
    switch store.page {
    case .list:
      switch (c, store.currentEntry) {
      case ("n", _): if !store.readOnly { startEditing(.newAlbum, "") }
      case ("f", _): if !store.folder.isEmpty { store.page = .folder }
      case ("s", .collection(let id)?): store.open(id, how: 2)
      case ("r", .collection(let id)?): startEditing(.rename(id), store.row(id)?.name ?? "")
      case ("r", .suggestion(let id)?): startEditing(.keep(id), store.cards.first { $0.id == id }?.name ?? "")
      case ("p", .collection(let id)?): store.togglePin(id)
      default: return false
      }
      return true
    case .items:
      switch c {
      case "c": if let item = store.currentItem, !item.missing { store.setCover(item) }
      case "s": store.open(store.items.id, how: 2)
      default: return false
      }
      return true
    case .add:
      if c == "n" { store.cursor = 0; startEditing(.addNew, ""); return true }
      return false
    case .folder:
      return false
    }
  }

  private func escape() {
    if editing != nil { return cancelEditing() }
    if store.page == .list { store.close() } else { store.backToList() }
  }

  private func activate(gallery: Bool) {
    switch store.page {
    case .list:
      switch store.currentEntry {
      case .collection(let id)?: store.open(id, how: gallery ? 1 : 0)
      case .suggestion(let id)?: if let card = store.cards.first(where: { $0.id == id }) { store.keep(card) }
      case .deleted(let id)?: store.restore(id)
      case nil: break
      }
    case .items:
      if let item = store.currentItem {
        if item.missing { NSSound.beep() } else { store.open(store.items.id, how: gallery ? 1 : 0, at: item.entry) }
      }
    case .add:
      if store.cursor == 0 { startEditing(.addNew, "") }
      else if let row = store.addTargets[safe: store.cursor - 1] { store.add(to: row.id) }
    case .folder:
      makeFolderAlbum()
    }
  }

  private func makeFolderAlbum() {
    let name = text
    editing = nil
    focus = .list
    store.makeFromFolder(name: name, follow: follow, subfolders: subfolders)
  }

  private func deleteCurrent() {
    switch store.page {
    case .list:
      switch store.currentEntry {
      case .collection(let id)?: store.delete(id)
      case .suggestion(let id)?: if let card = store.cards.first(where: { $0.id == id }) { store.dismiss(card) }
      default: NSSound.beep()
      }
    case .items: if let item = store.currentItem { store.removeItem(item) }
    default: break
    }
  }

  private func reorder(_ delta: Int) {
    switch store.page {
    case .list: if case .collection(let id)? = store.currentEntry { store.moveCollection(id, by: delta) }
    case .items: store.moveItem(by: delta)
    default: break
    }
  }
}
