// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Share everywhere (issue #444, docs/design/16 "Share"): one share command,
// three ways in. ⌘⇧S (the router), the command bar's one share button beside
// Home and the right-click Share submenu all run the command table's `share`;
// the host picks the files (shell/share_menu.h: the range, else the outlined
// folder tile, else the marks, else the current file, or the right-clicked file
// when it is not one of them) and this shows the one menu: Driftwire first (or
// its one-click install), then the system's own targets through
// NSSharingServicePicker (Mail, Messages, AirDrop, Notes…). A folder has no
// files for the picker, so it goes to Driftwire, which sends it whole. Nothing is read
// or sent until a target is picked (rule 6). The Windows twin is
// IslandHost.Share.cs.
import AppKit
import Combine
import MVChromeBridge
import SwiftUI

@MainActor
final class ShareMenu {
  static let shared = ShareMenu()

  // shell::share_target / shell::share_from (src/shell/share_menu.h).
  enum Target: Int32 { case menu = 0, driftwire = 1, system = 2 }
  enum From: Int32 { case key = 0, bar = 1, gallery = 2, context = 3 }

  /// The bar's share button, where the menu opens.
  weak var barAnchor: NSView?

  /// The picker on screen and its delegate (the picker keeps a weak one).
  private var picker: NSSharingServicePicker?
  private var pickerDelegate: SharePickerDelegate?
  private var offer: NSPopover?
  private var watch: AnyCancellable?
  /// Where the last right-click menu opened, for what its Share entries show.
  private var contextAnchor: (view: NSView, rect: NSRect)?

  private init() {
    // The install offer goes once Driftwire attaches (it then opens its window).
    watch = SlotStore.shared.$windowScreens.sink { [weak self] screens in
      guard screens[DriftwireStore.addonID] != nil else { return }
      Task { @MainActor in self?.offer?.close() }
    }
  }

  /// The chrome's ways in: run the one share command.
  func request(_ target: Target, from: From, clicked: Int = -1) {
    mv_chrome_share(target.rawValue, from.rawValue, Int32(clicked))
  }

  /// The host's answer (MVChromeHost.presentShare): the files are known.
  func present(json: String, target: Target, from: From) {
    guard let files = Self.parse(json), !files.files.isEmpty else { return }
    guard let (view, rect) = anchor(for: from) else { return }
    switch target {
    case .driftwire:
      driftwire(files.files, view: view, rect: rect)
    case .menu where files.media.isEmpty:
      // A folder (the outlined tile): nothing the picker takes; Driftwire is the one target.
      driftwire(files.files, view: view, rect: rect)
    case .menu:
      showPicker(files, view: view, rect: rect, withDriftwire: true)
    case .system:
      // Picked from the right-click submenu, which listed Driftwire itself.
      showPicker(files, view: view, rect: rect, withDriftwire: false)
    }
  }

  /// The right-click Share submenu for the item at `clicked`, the menu's
  /// entries as on Windows: Driftwire (or its install), then the system's
  /// targets. Nothing is gathered here: picking an entry runs the share
  /// command with it, and the host resolves the files then (the selection
  /// when the clicked item is part of it, else that item alone).
  func menuItem(clicked: Int, event: NSEvent?) -> NSMenuItem {
    if let event, let view = event.window?.contentView {
      let at = view.convert(event.locationInWindow, from: nil)
      contextAnchor = (view, NSRect(x: at.x - 1, y: at.y - 1, width: 2, height: 2))
    } else {
      contextAnchor = nil
    }
    let sub = NSMenu(title: "Share")
    let nearby = ShareMenuAction(title: Self.driftwireTitle) {
      ShareMenu.shared.request(.driftwire, from: .context, clicked: clicked)
    }
    nearby.image = Self.appIcon(size: 16)
    nearby.toolTip = "Send to a MediaViewer nearby, over Wi-Fi or Bluetooth"
    sub.addItem(nearby)
    sub.addItem(.separator())
    let system = ShareMenuAction(title: "Mail, Messages, AirDrop and more\u{2026}") {
      ShareMenu.shared.request(.system, from: .context, clicked: clicked)
    }
    system.image = NSImage(systemSymbolName: "square.and.arrow.up", accessibilityDescription: nil)
    sub.addItem(system)
    let item = NSMenuItem(title: "Share", action: nil, keyEquivalent: "")
    item.image = NSImage(systemSymbolName: "square.and.arrow.up", accessibilityDescription: nil)
    item.submenu = sub
    return item
  }

  // MARK: - presenting

  /// Up to this many files the picker gets every file. Past it, opening the
  /// picker cost ~0.09 ms per file on the main thread (ShareKit stats and
  /// sandbox-checks each URL to match extensions: 65 ms warm for 500), so it
  /// is shown with one file per kind and each target it offers is handed all
  /// of them when picked (SharePickerDelegate). Measured, issue #444.
  static let exactLimit = 50

  private func showPicker(_ files: ShareFiles, view: NSView, rect: NSRect, withDriftwire: Bool) {
    guard !files.media.isEmpty else { return }
    let urls = files.media.map { URL(fileURLWithPath: $0, isDirectory: false) }
    let exact = urls.count <= Self.exactLimit
    let picker = NSSharingServicePicker(items: exact ? urls : Self.representatives(urls))
    let delegate = SharePickerDelegate(
      title: withDriftwire ? Self.driftwireTitle : nil,
      allItems: exact ? nil : urls,
      chooseDriftwire: { [weak self] in self?.driftwire(files.files, view: view, rect: rect) },
      refused: { title, count in Self.refused(title, count: count, in: view.window) })
    picker.delegate = delegate
    self.picker = picker
    pickerDelegate = delegate
    picker.show(relativeTo: rect, of: view, preferredEdge: .minY)
  }

  /// One file per extension, in order: what the picker matches targets on.
  static func representatives(_ urls: [URL]) -> [URL] {
    var seen = Set<String>()
    return urls.filter { seen.insert($0.pathExtension.lowercased()).inserted }.prefix(8).map { $0 }
  }

  /// A target the system offered for the kinds that will not take this many
  /// (Mail and Messages cap attachments): say so, send nothing.
  private static func refused(_ title: String, count: Int, in window: NSWindow?) {
    NSSound.beep()
    let alert = NSAlert()
    alert.messageText = "\(title) cannot take \(count) files at once."
    alert.informativeText = "Select fewer files, or send them with Driftwire or AirDrop."
    if let window {
      alert.beginSheetModal(for: window)
    } else {
      alert.runModal()
    }
  }

  /// Driftwire's window with these files, or its one-click install.
  private func driftwire(_ files: [String], view: NSView, rect: NSRect) {
    if DriftwireStore.shared.open(paths: files) { return }
    offer?.close()
    let popover = NSPopover()
    popover.behavior = .transient
    popover.contentViewController = NSHostingController(
      rootView: ThemedRoot(content: DriftwireOffer(paths: files).padding(14).frame(width: 320)))
    popover.show(relativeTo: rect, of: view, preferredEdge: .minY)
    offer = popover
  }

  /// A folder tile's right-click: that folder to Driftwire, whole (it walks
  /// it once picked). The chrome holds the path; nothing goes through the host.
  func shareFolder(_ path: String) {
    guard let (view, rect) = anchor(for: .bar) else { return }
    driftwire([path], view: view, rect: rect)
  }

  /// The bar button opens under itself; the key at the bar's button while the
  /// bar is up, else at the top centre of the window.
  private func anchor(for from: From) -> (NSView, NSRect)? {
    if from == .context, let c = contextAnchor, c.view.window != nil {
      return (c.view, c.rect)
    }
    if let v = barAnchor, v.window != nil, !v.isHiddenOrHasHiddenAncestor, v.window?.isVisible == true {
      return (v, v.bounds)
    }
    guard let content = (NSApp.keyWindow ?? NSApp.mainWindow)?.contentView else { return nil }
    let b = content.bounds
    let top = content.isFlipped ? b.minY : b.maxY - 1
    return (content, NSRect(x: b.midX - 1, y: top, width: 2, height: 1))
  }

  /// An add-on context entry the Share submenu already carries: Driftwire's
  /// "Send with Driftwire…" (its manifest's `send_files`). Left out of the
  /// right-click menus, so sending goes one way, through the share command.
  nonisolated static func routesThroughShare(_ item: SlotItem) -> Bool {
    item.addon == DriftwireStore.addonID && item.item == "send_files"
  }

  /// Driftwire's entry (and its install) wears the MediaViewer icon, at
  /// menu size for a menu row and larger for the picker's list.
  static func appIcon(size: CGFloat) -> NSImage {
    let icon = (NSApp.applicationIconImage ?? NSImage()).copy() as? NSImage ?? NSImage()
    icon.size = NSSize(width: size, height: size)
    return icon
  }

  /// Driftwire's entry: itself, or its one-click install.
  static var driftwireTitle: String {
    DriftwireStore.shared.ready || DriftwireStore.shared.installed ? "Driftwire" : "Install Driftwire\u{2026}"
  }

  // MARK: - the host's files

  struct ShareFiles {
    var files: [String]  // Driftwire's: the stops (it takes sidecars itself)
    var media: [String]  // the system picker's: media only
  }

  private static func parse(_ json: String) -> ShareFiles? {
    guard !json.isEmpty,
          let root = (try? JSONSerialization.jsonObject(with: Data(json.utf8))) as? [String: Any] else { return nil }
    return ShareFiles(files: root["files"] as? [String] ?? [], media: root["media"] as? [String] ?? [])
  }
}

private struct IconBox: @unchecked Sendable { let image: NSImage }

/// Puts Driftwire at the top of the system's list, and, when the picker was
/// shown with one file per kind (`allItems`), hands each target every file
/// once it is picked (a target that cannot take that many says so).
final class SharePickerDelegate: NSObject, NSSharingServicePickerDelegate {
  private let title: String?
  private let allItems: [URL]?
  private let chooseDriftwire: @MainActor () -> Void
  private let refused: @MainActor (String, Int) -> Void

  init(title: String?, allItems: [URL]?, chooseDriftwire: @escaping @MainActor () -> Void,
       refused: @escaping @MainActor (String, Int) -> Void) {
    self.title = title
    self.allItems = allItems
    self.chooseDriftwire = chooseDriftwire
    self.refused = refused
  }

  func sharingServicePicker(_ picker: NSSharingServicePicker, sharingServicesForItems items: [Any],
                            proposedSharingServices proposedServices: [NSSharingService]) -> [NSSharingService] {
    var services = proposedServices
    if let all = allItems {
      let refused = refused
      services = proposedServices.map { service in
        NSSharingService(title: service.title, image: service.image, alternateImage: service.alternateImage) {
          // Only now, after the pick: the target's own check on every file.
          if service.canPerform(withItems: all) {
            service.perform(withItems: all)
          } else {
            let name = service.title
            MainActor.assumeIsolated { refused(name, all.count) }
          }
        }
      }
    }
    guard let title else { return services }
    let choose = chooseDriftwire
    // NSImage is not Sendable: carry it out of the main-actor hop in a box.
    let image = MainActor.assumeIsolated { IconBox(image: ShareMenu.appIcon(size: 32)) }.image
    let nearby = NSSharingService(title: title, image: image, alternateImage: nil) {
      MainActor.assumeIsolated { choose() }
    }
    return [nearby] + services
  }
}

/// A menu row that runs a closure (it is its own target; the menu keeps it).
final class ShareMenuAction: NSMenuItem {
  private let run: @MainActor () -> Void

  init(title: String, run: @escaping @MainActor () -> Void) {
    self.run = run
    super.init(title: title, action: #selector(choose(_:)), keyEquivalent: "")
    target = self
  }

  @available(*, unavailable)
  required init(coder: NSCoder) { fatalError("not from a nib") }

  @objc private func choose(_ sender: Any?) {
    MainActor.assumeIsolated { run() }
  }
}

/// Registers the NSView behind a SwiftUI button as the menu's anchor.
struct ShareAnchor: NSViewRepresentable {
  let from: ShareMenu.From

  func makeNSView(context: Context) -> NSView {
    let v = NSView()
    register(v)
    return v
  }

  func updateNSView(_ nsView: NSView, context: Context) { register(nsView) }

  private func register(_ v: NSView) {
    MainActor.assumeIsolated { ShareMenu.shared.barAnchor = v }
  }
}

/// The command bar's one share button, beside Home: the current file in the
/// viewer; with the gallery open its range, else the outlined folder tile,
/// else the selected cell. Off with nothing to share.
struct BarShareButton: View {
  @ObservedObject private var store = FolderStore.shared
  @ObservedObject private var edit = EditStore.shared
  @State private var hover = false

  var body: some View {
    // shell::share_takes_folder's rule (a Photos album, or another computer's
    // folder, is no folder on disk).
    let folder = edit.galleryVisible && store.range.isEmpty && store.folders.indices.contains(store.folderCursor)
      && !store.folders[store.folderCursor].hasPrefix("photos:")
      && !store.folders[store.folderCursor].hasPrefix("remote:")
    let files = !store.names.isEmpty && (store.names.indices.contains(store.currentIndex) || !store.range.isEmpty)
    let enabled = folder || files
    let name = store.range.count > 1 ? "Share \(store.range.count) files"
      : folder ? "Share the folder \(store.folderName(store.folders[store.folderCursor]))" : "Share"
    Button { ShareMenu.shared.request(.menu, from: .bar) } label: {
      Image(systemName: "square.and.arrow.up")
        .font(.system(size: 12, weight: .semibold))
        .frame(width: 26, height: 26)
        .background(RoundedRectangle(cornerRadius: MVTheme.radius(4))
          .fill(Color.primary.opacity(hover && enabled ? 0.06 : 0)))
        .contentShape(Rectangle())
    }
    .buttonStyle(.plain)
    .foregroundStyle(enabled ? MVTheme.title : MVTheme.disabled)
    .disabled(!enabled)
    .onHover { hover = $0 }
    .background(ShareAnchor(from: .bar))
    .help("\(name): Driftwire, Mail, Messages, AirDrop and more (⇧⌘S)")
    .accessibilityLabel(name)
  }
}

/// A folder tile's (or chip's) right-click: Share ▸ Driftwire with that folder.
/// The system's targets take files, so they are not offered for a folder.
struct FolderShareMenu: View {
  let path: String

  var body: some View {
    if !path.hasPrefix("photos:") && !path.hasPrefix("remote:") {
      Menu {
        Button(ShareMenu.driftwireTitle) { ShareMenu.shared.shareFolder(path) }
      } label: {
        Label("Share", systemImage: "square.and.arrow.up")
      }
    }
  }
}

/// Right-click (or Control-click) on a gallery or filmstrip tile: the add-ons'
/// entries, then Share (issue #444). SwiftUI's own context menu cannot hold
/// the system's Share submenu, so this is picked up below SwiftUI, as
/// GalleryDrag picks up a drag: tiles report the one under the pointer, and a
/// local monitor shows the menu for it. One comparison per right-click.
@MainActor
final class TileMenu {
  static let shared = TileMenu()
  private var hovered: (index: Int, gallery: Bool)?
  private var monitor: Any?

  func hover(_ index: Int, inside: Bool, gallery: Bool) {
    if inside {
      hovered = (index, gallery)
      install()
    } else if hovered?.index == index && hovered?.gallery == gallery {
      hovered = nil
    }
  }

  private func install() {
    guard monitor == nil else { return }
    monitor = NSEvent.addLocalMonitorForEvents(matching: [.rightMouseDown, .leftMouseDown]) { event in
      let box = TileMenuEvent(event: event)
      return MainActor.assumeIsolated { TileMenuEvent(event: TileMenu.shared.handle(box.event)) }.event
    }
  }

  private func handle(_ event: NSEvent?) -> NSEvent? {
    guard let event else { return nil }
    let secondary = event.type == .rightMouseDown ||
      (event.type == .leftMouseDown && event.modifierFlags.contains(.control))
    guard secondary, let tile = hovered, tile.gallery == mv_chrome_gallery_visible(),
          let view = event.window?.contentView,
          let menu = Self.make(tile: tile.index, event: event) else { return event }
    NSMenu.popUpContextMenu(menu, with: event, for: view)
    return nil
  }

  /// A tile's menu, also the canvas's (MVChromeHost.canvasContextMenu): the
  /// add-ons' entries for that file, then Rename, Move To and Copy To, Share,
  /// and Move to Trash. Nil with no file there. The file commands act as the
  /// File menu's, on what Share's right-click takes (the selection when the
  /// tile is part of it, else that tile alone); one the host refuses here is
  /// greyed with its reason as the tip ("Home lets this computer view only…").
  static func make(tile: Int, event: NSEvent?) -> NSMenu? {
    guard FolderStore.shared.names.indices.contains(tile) else { return nil }
    let menu = SlotCanvasMenu.make(tile: tile) ?? NSMenu(title: "")
    if !menu.items.isEmpty { menu.addItem(.separator()) }
    menu.addItem(FileCommand.item("Rename…", kMenuRename, tile: tile))
    menu.addItem(FileCommand.item("Move To…", kMenuMoveTo, tile: tile))
    menu.addItem(FileCommand.item("Copy To…", kMenuCopyTo, tile: tile))
    menu.addItem(.separator())
    menu.addItem(ShareMenu.shared.menuItem(clicked: tile, event: event))
    menu.addItem(.separator())
    menu.addItem(FileCommand.item("Move to Trash", kMenuTrash, tile: tile))
    SensitiveCommand.add(to: menu, tile: tile)
    return menu
  }
}

/// #833: a tile's sensitive-content rows, only while Settings → Local search
/// → Sensitive content is on. Show / Hide again last until the app quits;
/// the marks are remembered by Local search.
@MainActor
private final class SensitiveCommand: NSObject {
  enum Kind { case show, hide, notSensitive, blur }
  let kind: Kind
  let tile: Int

  private init(kind: Kind, tile: Int) {
    self.kind = kind
    self.tile = tile
  }

  static func add(to menu: NSMenu, tile: Int) {
    guard mv_chrome_sensitive_enabled() else { return }
    let state = mv_chrome_item_sensitive(Int32(clamping: tile))
    menu.addItem(.separator())
    switch state {
    case 1:
      menu.addItem(item("Show", .show, tile))
      menu.addItem(item("This Isn't Sensitive", .notSensitive, tile))
    case 2:
      menu.addItem(item("Hide Again", .hide, tile))
      menu.addItem(item("This Isn't Sensitive", .notSensitive, tile))
    default:
      menu.addItem(item("Blur This One", .blur, tile))
    }
  }

  private static func item(_ title: String, _ kind: Kind, _ tile: Int) -> NSMenuItem {
    let target = SensitiveCommand(kind: kind, tile: tile)
    let row = NSMenuItem(title: title, action: #selector(run(_:)), keyEquivalent: "")
    row.target = target
    row.representedObject = target
    return row
  }

  @objc func run(_ sender: Any?) {
    let tile = Int32(clamping: self.tile)
    switch kind {
    case .show: mv_chrome_item_reveal(tile, true)
    case .hide: mv_chrome_item_reveal(tile, false)
    case .notSensitive: _ = mv_chrome_item_sensitive_mark(tile, 0)
    case .blur:
      // A picture shown this run and then marked blurs at once.
      mv_chrome_item_reveal(tile, false)
      _ = mv_chrome_item_sensitive_mark(tile, 1)
    }
  }
}

/// One of a tile menu's file commands (mv_chrome_tile_command).
@MainActor
private final class FileCommand: NSObject {
  let cmd: MvMenuCmd
  let tile: Int

  private init(cmd: MvMenuCmd, tile: Int) {
    self.cmd = cmd
    self.tile = tile
  }

  static func item(_ title: String, _ cmd: MvMenuCmd, tile: Int) -> NSMenuItem {
    let target = FileCommand(cmd: cmd, tile: tile)
    let row = NSMenuItem(title: title, action: #selector(run(_:)), keyEquivalent: "")
    row.target = target
    row.representedObject = target  // the target is weak: the row keeps it alive
    var tip = [CChar](repeating: 0, count: 512)
    let allowed = tip.withUnsafeMutableBufferPointer { b in
      mv_chrome_tile_command_allowed(cmd, Int32(clamping: tile), b.baseAddress, Int32(b.count))
    }
    // A greyed row's target is dropped so AppKit's auto-enable leaves it off.
    if !allowed {
      row.action = nil
      let why = String(decoding: tip.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
      if !why.isEmpty { row.toolTip = why }
    }
    return row
  }

  @objc func run(_ sender: Any?) {
    let cmd = self.cmd, tile = Int32(clamping: self.tile)
    // After the menu has closed: Rename's sheet and the pickers are modal.
    DispatchQueue.main.async { mv_chrome_tile_command(cmd, tile) }
  }
}

private struct TileMenuEvent: @unchecked Sendable {
  let event: NSEvent?
}
