// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #834: the Server admin sheet's Trash section. Each shared folder's trash, by the day
// things were deleted, newest first, with Restore per file and "Empty Trash…" behind a question
// that says how many files and how much; and the server's automatic emptying (Never, 30, 90 or
// 365 days). Every request goes through mv_chrome_remote_admin_request on a detached task (each
// blocks), as ServerAdminSheet.swift's do. Values and words: ServerTrashWords.swift.
import MVChromeBridge
import SwiftUI

@MainActor
final class ServerTrash: ObservableObject {
  let serverKey: String
  @Published var folders: [TrashFolder] = []
  /// The server's automatic emptying (days, 0 off); nil from a server too old to have it.
  @Published var autoDays: Int64?
  /// Folder id → its trash as last listed (only the folders opened).
  @Published var pages: [String: TrashPage] = [:]
  @Published var open: Set<String> = []
  @Published var busy = false
  /// What the last restore or empty did, or why it could not.
  @Published var note = ""
  /// Called when the server asks for the passphrase again: the sheet locks.
  var relock: () -> Void = {}

  init(serverKey: String) { self.serverKey = serverKey }

  private func request(_ json: [String: Any]) async -> AdminAnswer {
    guard let data = try? JSONSerialization.data(withJSONObject: json), let text = String(data: data, encoding: .utf8) else {
      return AdminAnswer.parse("")
    }
    let key = serverKey
    return await Task.detached(priority: .userInitiated) { () -> AdminAnswer in
      var buf = [CChar](repeating: 0, count: 256 * 1024)
      let n = key.withCString { k in
        text.withCString { t in buf.withUnsafeMutableBufferPointer { mv_chrome_remote_admin_request(k, t, $0.baseAddress, Int32($0.count)) } }
      }
      return n > 0 ? AdminAnswer.parse(String(cString: buf)) : AdminAnswer.parse("")
    }.value
  }

  /// A refusal said in the note; one for want of an unlock locks the sheet.
  private func failed(_ got: AdminAnswer) {
    note = got.words
    if got.why == "needs-unlock" || got.why == "passphrase-changed" { relock() }
  }

  func refresh() async {
    busy = true
    defer { busy = false }
    let got = await request(TrashWords.roots())
    guard got.ok else { return failed(got) }
    folders = TrashWords.folders(got.answer)
    autoDays = TrashWords.autoDays(got.answer)
    for id in open { await load(id) }
  }

  func load(_ id: String, more: Bool = false) async {
    let offset = more ? (pages[id]?.next ?? 0) : 0
    let got = await request(TrashWords.list(root: id, offset: offset))
    guard got.ok else { return failed(got) }
    var page = TrashWords.page(got.answer)
    if more, let had = pages[id] { page.items = had.items + page.items }
    pages[id] = page
  }

  func toggle(_ id: String) async {
    if open.contains(id) {
      open.remove(id)
    } else {
      open.insert(id)
      busy = true
      await load(id)
      busy = false
    }
  }

  func restore(_ folder: TrashFolder, _ item: TrashItem) async {
    busy = true
    note = ""
    let got = await request(TrashWords.restore(root: folder.id, day: item.day, rel: item.rel))
    busy = false
    guard got.ok else { return failed(got) }
    note = TrashWords.restored(asked: item.rel, placed: got.answer["rel"] as? String ?? "")
    await refresh()
  }

  func empty(_ folder: TrashFolder) async {
    busy = true
    note = ""
    let got = await request(TrashWords.empty(root: folder.id))
    busy = false
    guard got.ok else { return failed(got) }
    note = TrashWords.emptied(files: TrashWords.int(got.answer["count"]), bytes: TrashWords.int(got.answer["bytes"]),
                              left: TrashWords.int(got.answer["left"]))
    await refresh()
  }

  func setAutoDays(_ days: Int64) async {
    busy = true
    note = ""
    let got = await request(TrashWords.setAutoDays(days))
    busy = false
    guard got.ok else { return failed(got) }
    await refresh()
  }
}

/// The Trash section, at the end of the unlocked sheet.
struct ServerTrashSection: View {
  @StateObject private var trash: ServerTrash
  @State private var emptying: TrashFolder?

  init(serverKey: String, relock: @escaping () -> Void) {
    let t = ServerTrash(serverKey: serverKey)
    t.relock = relock
    _trash = StateObject(wrappedValue: t)
  }

  var body: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(6)) {
      HStack {
        Text("Trash").font(MVTheme.font(13)).fontWeight(.semibold).foregroundStyle(MVTheme.title)
        Spacer()
        if trash.busy { ProgressView().controlSize(.small) }
      }
      Text("What phones and computers delete in a shared folder waits here until you empty it.")
        .font(MVTheme.font(11)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      if let days = trash.autoDays {
        Picker("Empty automatically", selection: Binding(get: { days }, set: { new in
          if new != days { Task { await trash.setAutoDays(new) } }
        })) {
          ForEach(TrashWords.dayChoices, id: \.self) { Text(TrashWords.autoWords($0)).tag($0) }
        }
        .font(MVTheme.font(12)).frame(width: 300).disabled(trash.busy)
        .help("Deletes for good what has been in the trash this long, once a day on the server.")
      }
      ForEach(trash.folders) { folderView($0) }
      if !trash.note.isEmpty {
        Text(trash.note).font(MVTheme.font(12)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      }
    }
    .task { await trash.refresh() }
    .confirmationDialog(emptying.map { "Empty the trash of “\($0.label)”?" } ?? "",
                        isPresented: Binding(get: { emptying != nil }, set: { if !$0 { emptying = nil } }),
                        titleVisibility: .visible) {
      Button("Empty Trash", role: .destructive) {
        guard let f = emptying else { return }
        Task { await trash.empty(f) }
      }
    } message: {
      if let f = emptying {
        Text(TrashWords.emptyQuestion(folder: f.label, files: f.trashFiles, bytes: f.trashBytes))
      }
    }
  }

  private func folderView(_ f: TrashFolder) -> some View {
    VStack(alignment: .leading, spacing: MVTheme.space(4)) {
      HStack(spacing: MVTheme.space(8)) {
        Image(systemName: "trash").foregroundStyle(MVTheme.body).frame(width: 18)
        VStack(alignment: .leading, spacing: 1) {
          Text(f.label).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
          Text(TrashWords.summary(files: f.trashFiles, bytes: f.trashBytes)).font(MVTheme.font(11)).foregroundStyle(MVTheme.body)
        }
        Spacer(minLength: MVTheme.space(8))
        if f.trashFiles > 0 {
          Button(trash.open.contains(f.id) ? "Hide" : "Show") { Task { await trash.toggle(f.id) } }
            .disabled(trash.busy)
          Button("Empty Trash…") { emptying = f }.disabled(trash.busy)
        }
      }
      if trash.open.contains(f.id), let page = trash.pages[f.id] {
        pageView(f, page)
      }
    }
    .padding(.vertical, MVTheme.space(3))
  }

  private func pageView(_ f: TrashFolder, _ page: TrashPage) -> some View {
    VStack(alignment: .leading, spacing: MVTheme.space(4)) {
      // Days newest first, as the server sends them; each day's files by where they were.
      ForEach(page.days, id: \.day) { day in
        let items = page.items.filter { $0.day == day.day }
        if !items.isEmpty {
          Text(TrashWords.day(day.day)).font(MVTheme.font(11)).fontWeight(.semibold).foregroundStyle(MVTheme.body)
            .padding(.top, MVTheme.space(4))
          ForEach(items) { item in
            HStack(spacing: MVTheme.space(8)) {
              VStack(alignment: .leading, spacing: 1) {
                Text(item.name).font(MVTheme.font(12)).foregroundStyle(MVTheme.title).lineLimit(1).truncationMode(.middle)
                if !item.folder.isEmpty {
                  Text(item.folder).font(MVTheme.font(11)).foregroundStyle(MVTheme.body).lineLimit(1).truncationMode(.head)
                }
              }
              Spacer(minLength: MVTheme.space(8))
              Text(TrashWords.size(item.size)).font(MVTheme.font(11)).foregroundStyle(MVTheme.body)
              Button("Restore") { Task { await trash.restore(f, item) } }
                .disabled(trash.busy)
                .help("Put it back where it was. A name taken since gets a number; nothing is replaced.")
                .accessibilityLabel("Restore \(item.name)")
            }
          }
        }
      }
      if page.next != nil {
        Button("Show More") { Task { await trash.load(f.id, more: true) } }.disabled(trash.busy)
      }
      if page.capped {
        Text("This trash is very large; only part of it is listed.").font(MVTheme.font(11)).foregroundStyle(MVTheme.body)
      }
    }
    .padding(.leading, 26)
  }
}
