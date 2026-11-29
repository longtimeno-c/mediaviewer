// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/design/26 "Backup to a server": Settings -> Photos Library -> Change… -> a server's
// folder opens this sheet. The backup goes into that folder, into one of its folders, or into
// a New Folder made there: one for each person sharing the server, as the phone's "Back up to"
// does (docs/plans/mobile.md §10b "A folder each"). Folders inside open the same way; Back
// returns. The values are ServerFolderPick.swift's; listing and making ask the server off the
// main actor.
import MVChromeBridge
import SwiftUI

struct ServerFolderSheet: View {
  /// The key and the name it is shown as ("Home › Photos › Ana"), or nil to keep the
  /// destination as it is.
  let finish: ((key: String, name: String)?) -> Void

  @State private var trail: ServerFolderTrail
  @State private var selection: String
  /// nil while asking.
  @State private var inside: [ServerFolder]?
  @State private var naming = false
  @State private var typed = ""
  @State private var making = false
  @State private var failure = ""

  init(root: ServerFolder, finish: @escaping ((key: String, name: String)?) -> Void) {
    self.finish = finish
    _trail = State(initialValue: ServerFolderTrail(root: root))
    _selection = State(initialValue: root.key)
  }

  /// The name the chosen folder is shown as.
  private var chosenName: String {
    if selection == trail.current.key { return trail.title }
    let leaf = inside?.first { $0.key == selection }?.name ?? ""
    return leaf.isEmpty ? trail.title : trail.title + " › " + leaf
  }

  /// Why this Mac may not add files to the chosen folder ("" when it may). No I/O.
  private var problem: String {
    var buf = [CChar](repeating: 0, count: 512)
    let n = buf.withUnsafeMutableBufferPointer { b in selection.withCString { mv_chrome_write_problem($0, b.baseAddress, Int32(b.count)) } }
    return n > 0 ? String(cString: buf) : ""
  }

  var body: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(14)) {
      HStack(spacing: MVTheme.space(8)) {
        if trail.canGoBack {
          Button { go { trail.back() } } label: { Image(systemName: "chevron.left") }
            .buttonStyle(.borderless)
            .keyboardShortcut("[", modifiers: .command)
            .help("Back (⌘[)")
            .accessibilityLabel("Back")
        }
        Text(trail.title).font(MVTheme.font(20)).foregroundStyle(MVTheme.title)
          .lineLimit(1).truncationMode(.head)
      }
      Text("Back up into this folder, or into a folder inside it — one for each person sharing the server.")
        .font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
        .fixedSize(horizontal: false, vertical: true)
      ScrollView {
        VStack(alignment: .leading, spacing: MVTheme.space(2)) {
          pickRow(trail.current, title: "Back up to \(trail.current.name)", opens: false)
          if let inside {
            if !inside.isEmpty {
              Text("Folders in \(trail.current.name)").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
                .padding(.top, MVTheme.space(8)).padding(.bottom, MVTheme.space(2))
            }
            ForEach(inside) { pickRow($0, title: $0.name, opens: true) }
          } else {
            HStack(spacing: MVTheme.space(8)) {
              ProgressView().controlSize(.small)
              Text("Asking the server…").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
            }
            .padding(.vertical, MVTheme.space(6))
          }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
      }
      .frame(minHeight: 180, maxHeight: 320)
      if !failure.isEmpty || !problem.isEmpty {
        Text(failure.isEmpty ? problem : failure).font(MVTheme.font(12)).foregroundStyle(MVTheme.title)
          .fixedSize(horizontal: false, vertical: true)
      }
      HStack(spacing: MVTheme.space(12)) {
        Button("New Folder…") {
          typed = ""
          naming = true
        }
        .keyboardShortcut("n", modifiers: [.command, .shift])
        .disabled(making || inside == nil || !writableHere)
        .help("A folder inside \(trail.current.name) (⇧⌘N)")
        Spacer()
        Button("Cancel") { finish(nil) }.keyboardShortcut(.cancelAction)
        Button("Back Up Here") { finish((key: selection, name: chosenName)) }
          .keyboardShortcut(.defaultAction)
          .disabled(!problem.isEmpty || making)
      }
    }
    .padding(MVTheme.space(20))
    .frame(width: 460)
    .task(id: trail.current.key) { await load() }
    .alert("New Folder", isPresented: $naming) {
      TextField("Name", text: $typed)
      Button("Cancel", role: .cancel) {}
      Button("Make") { Task { await make() } }
        .disabled(ServerFolder.folderName(typed) == nil)
    } message: {
      Text("Inside \(trail.title). The backup goes into the folder you choose.")
    }
  }

  /// Whether this Mac may add a folder where the sheet is.
  private var writableHere: Bool {
    var buf = [CChar](repeating: 0, count: 512)
    let n = buf.withUnsafeMutableBufferPointer { b in trail.current.key.withCString { mv_chrome_write_problem($0, b.baseAddress, Int32(b.count)) } }
    return n <= 0
  }

  private func pickRow(_ f: ServerFolder, title: String, opens: Bool) -> some View {
    HStack(spacing: 0) {
      Button {
        selection = f.key
      } label: {
        HStack(spacing: MVTheme.space(8)) {
          Image(systemName: selection == f.key ? "checkmark.circle.fill" : "circle")
            .foregroundStyle(selection == f.key ? MVTheme.accent : MVTheme.body)
          Image(systemName: "folder").foregroundStyle(MVTheme.body)
          Text(title).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
          Spacer(minLength: 0)
        }
        .padding(.vertical, MVTheme.space(5))
        .contentShape(Rectangle())
      }
      .buttonStyle(.plain)
      .accessibilityAddTraits(selection == f.key ? .isSelected : [])
      if opens {
        Button { go { trail.open(f) } } label: {
          Image(systemName: "chevron.right").font(.system(size: 10, weight: .semibold))
            .foregroundStyle(MVTheme.body)
            .frame(width: 28, height: 24)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .help("Folders in \(f.name)")
        .accessibilityLabel("Folders in \(f.name)")
      }
    }
  }

  /// Opens or leaves a folder: the folder itself is chosen, and its folders are asked for.
  private func go(_ change: () -> Void) {
    change()
    selection = trail.current.key
    inside = nil
    failure = ""
  }

  @MainActor private func load() async {
    let key = trail.current.key
    let listed = await Task.detached(priority: .userInitiated) { () -> [ServerFolder] in
      var buf = [CChar](repeating: 0, count: 64 * 1024)
      let n = key.withCString { k in buf.withUnsafeMutableBufferPointer { mv_chrome_list_subdirectories(k, $0.baseAddress, Int32($0.count)) } }
      guard n > 0, Int(n) < buf.count else { return [] }
      return ServerFolder.parse(listing: String(cString: buf))
    }.value
    guard key == trail.current.key else { return }
    inside = listed
  }

  /// A taken name is the folder already there: it is chosen, nothing is made.
  @MainActor private func make() async {
    guard let name = ServerFolder.folderName(typed) else { return }
    if let there = inside?.first(where: { $0.name.lowercased() == name.lowercased() }) {
      selection = there.key
      return
    }
    let parent = trail.current.key
    making = true
    failure = ""
    let made = await Task.detached(priority: .userInitiated) { () -> String? in
      var buf = [CChar](repeating: 0, count: 4096)
      let n = parent.withCString { p in name.withCString { nm in
        buf.withUnsafeMutableBufferPointer { mv_chrome_make_folder(p, nm, $0.baseAddress, Int32($0.count)) }
      } }
      return n > 0 && Int(n) < buf.count ? String(cString: buf) : nil
    }.value
    making = false
    guard parent == trail.current.key else { return }
    guard let made else {
      failure = "Could not make “\(name)” in \(trail.current.name). The server may have refused the name or not answered."
      return
    }
    let folder = ServerFolder(key: made, name: name)
    inside = ((inside ?? []) + [folder]).sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    selection = made
  }
}
