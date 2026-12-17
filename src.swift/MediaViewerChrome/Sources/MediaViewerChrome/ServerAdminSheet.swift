// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/remote-admin.md §3: a paired server administered from this Mac, behind the owner's
// passphrase. The folder tree's server row → "Administer This Server…" opens it. It sends the
// same {"do":…} verbs the host's own Phone access card sends, through
// mv_chrome_remote_admin_* (each blocks: always off the main actor). The passphrase is never
// kept here; the core keeps the key made from it for the unlock's ten minutes, and Lock or
// closing the sheet forgets it.
import MVChromeBridge
import SwiftUI

/// One phone or computer the server lists (`devices` and `grants`).
struct AdminDevice: Identifiable, Equatable {
  let key: String
  let name: String
  let computer: Bool
  /// "change" or "view": a phone on the unlimited list always changes (it backs up).
  let role: String
  /// On the unlimited list (`devices`): a phone that backs up. It has no view/change choice here;
  /// the host's own card turns its backup off.
  let unlimited: Bool
  let person: String
  let guest: Bool
  let expires: Int64
  /// Signed in as admin from it right now (this Mac, or another).
  let adminNow: Bool
  var id: String { key }
}

/// A person the server's devices may belong to (`people`).
struct AdminPerson: Identifiable, Equatable {
  let name: String
  let role: String
  let devices: Int
  var id: String { name }
}

/// One answer of mv_chrome_remote_admin_*: the answer's object, or why not.
/// Built on a worker and handed to the main actor once; never changed after.
struct AdminAnswer: @unchecked Sendable {
  let ok: Bool
  let answer: [String: Any]
  let error: String
  let why: String
  let until: Int64

  static func parse(_ line: String) -> AdminAnswer {
    let doc = (try? JSONSerialization.jsonObject(with: Data(line.utf8))) as? [String: Any] ?? [:]
    let refusal = doc["refusal"] as? [String: Any] ?? [:]
    return AdminAnswer(ok: doc["ok"] as? Bool ?? false,
                       answer: doc["answer"] as? [String: Any] ?? [:],
                       error: doc["error"] as? String ?? "io",
                       why: doc["why"] as? String ?? "",
                       until: (refusal["until"] as? NSNumber)?.int64Value ?? 0)
  }

  /// What the sheet says about a refusal, in the person's words.
  var words: String {
    switch why {
    case "no-passphrase":
      return "This server has no admin passphrase yet. Set one on the server first (Settings → Add-ons → Phone access)."
    case "needs-unlock": return "Unlock again with the admin passphrase."
    case "passphrase": return "That isn't the admin passphrase."
    case "passphrase-changed": return "The admin passphrase was changed on the server. Unlock with the new one."
    case "locked-out":
      if until > 0 {
        let when = Date(timeIntervalSince1970: TimeInterval(until))
        return "Too many wrong passphrases. Try again after \(when.formatted(date: .omitted, time: .shortened))."
      }
      return "Too many wrong passphrases. Try again later."
    case "slow-down": return "Wait a moment, then try again."
    default:
      switch error {
      case "permission_denied": return "The server refused that."
      case "not_found": return "The server no longer lists that."
      case "timeout", "io", "unreachable": return "The server didn't answer. Check that it's on and connected."
      default: return "The server couldn't do that (\(error))."
      }
    }
  }
}

@MainActor
final class ServerAdmin: ObservableObject {
  let serverKey: String
  let serverName: String
  @Published var offered: Bool?  // nil while asking
  /// Why not, as the server said (ServerAdminRefusal.words): "" until asked or from an older one.
  @Published var refusal = ""
  @Published var unlocked = false
  @Published var busy = false
  @Published var message = ""
  @Published var devices: [AdminDevice] = []
  @Published var people: [AdminPerson] = []
  /// This Mac's own key on the server's lists ("" unknown): its row says so and cannot remove itself.
  @Published var ownKey = ""
  /// Locked out after too many wrong passphrases, until this (unix seconds; 0 not).
  @Published var lockedUntil: Int64 = 0

  var lockedOut: Bool { lockedUntil > Int64(Date().timeIntervalSince1970) }

  init(serverKey: String, serverName: String) {
    self.serverKey = serverKey
    self.serverName = serverName
  }

  private nonisolated static func call(_ key: String, _ body: (UnsafePointer<CChar>, UnsafeMutablePointer<CChar>?, Int32) -> Int32) -> AdminAnswer {
    var buf = [CChar](repeating: 0, count: 256 * 1024)
    let n = key.withCString { k in buf.withUnsafeMutableBufferPointer { body(k, $0.baseAddress, Int32($0.count)) } }
    guard n > 0 else { return AdminAnswer.parse("") }
    return AdminAnswer.parse(String(cString: buf))
  }

  private func request(_ json: [String: Any]) async -> AdminAnswer {
    guard let data = try? JSONSerialization.data(withJSONObject: json), let text = String(data: data, encoding: .utf8) else {
      return AdminAnswer.parse("")
    }
    let key = serverKey
    return await Task.detached(priority: .userInitiated) {
      ServerAdmin.call(key) { k, b, s in text.withCString { mv_chrome_remote_admin_request(k, $0, b, s) } }
    }.value
  }

  func start() async {
    let key = serverKey
    ownKey = await Task.detached(priority: .userInitiated) { () -> String in
      var buf = [CChar](repeating: 0, count: 128)
      let n = key.withCString { k in buf.withUnsafeMutableBufferPointer { mv_chrome_remote_admin_own_key(k, $0.baseAddress, Int32($0.count)) } }
      return n > 0 && Int(n) < buf.count ? String(cString: buf) : ""
    }.value
    offered = await Task.detached(priority: .userInitiated) { key.withCString { mv_chrome_remote_admin_offered($0) } }.value
    if offered == false { refusal = RemoteServerList.read().first { $0.key == key }?.admin ?? "" }
    // Unlocked in the last ten minutes (the core kept the key): straight in.
    if offered == true {
      let probe = await request(["do": "devices"])
      if probe.ok {
        unlocked = true
        await refresh()
      }
    }
  }

  func unlock(_ passphrase: String) async {
    busy = true
    message = ""
    let key = serverKey
    let got = await Task.detached(priority: .userInitiated) {
      ServerAdmin.call(key) { k, b, s in passphrase.withCString { mv_chrome_remote_admin_unlock(k, $0, b, s) } }
    }.value
    busy = false
    guard got.ok else {
      message = got.words
      if got.why == "locked-out" {
        lockedUntil = got.until > 0 ? got.until : Int64(Date().timeIntervalSince1970) + 15 * 60
      }
      return
    }
    lockedUntil = 0
    unlocked = true
    await refresh()
  }

  func lock() {
    unlocked = false
    devices = []
    people = []
    let key = serverKey
    Task.detached { key.withCString { mv_chrome_remote_admin_lock($0) } }
  }

  /// One change, then the lists again. A refusal is said; one for want of an unlock locks the sheet.
  func change(_ json: [String: Any]) async {
    busy = true
    message = ""
    let got = await request(json)
    busy = false
    if !got.ok {
      message = got.words
      if got.why == "needs-unlock" || got.why == "passphrase-changed" { unlocked = false }
      return
    }
    await refresh()
  }

  func refresh() async {
    let phones = await request(["do": "devices"])
    let limited = await request(["do": "grants"])
    let folk = await request(["do": "people"])
    guard phones.ok else {
      message = phones.words
      if phones.why == "needs-unlock" { unlocked = false }
      return
    }
    var list: [AdminDevice] = []
    for d in phones.answer["devices"] as? [[String: Any]] ?? [] {
      list.append(AdminDevice(key: d["key"] as? String ?? "", name: d["name"] as? String ?? "",
                              computer: d["desktop"] as? Bool ?? false, role: "change", unlimited: true,
                              person: d["person"] as? String ?? "", guest: false, expires: 0,
                              adminNow: d["admin_now"] as? Bool ?? false))
    }
    for g in limited.answer["grants"] as? [[String: Any]] ?? [] {
      list.append(AdminDevice(key: g["key"] as? String ?? "", name: g["name"] as? String ?? "",
                              computer: g["desktop"] as? Bool ?? false,
                              role: (g["backup"] as? Bool ?? false) ? "change" : "view", unlimited: false,
                              person: g["person"] as? String ?? "", guest: g["guest"] as? Bool ?? false,
                              expires: (g["expires"] as? NSNumber)?.int64Value ?? 0,
                              adminNow: g["admin_now"] as? Bool ?? false))
    }
    devices = list.filter { !$0.key.isEmpty }.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    people = (folk.answer["people"] as? [[String: Any]] ?? []).map {
      AdminPerson(name: $0["name"] as? String ?? "", role: $0["role"] as? String ?? "view",
                  devices: ($0["devices"] as? [Any])?.count ?? 0)
    }
  }
}

struct ServerAdminSheet: View {
  @StateObject private var admin: ServerAdmin
  @State private var passphrase = ""
  @State private var renaming: AdminDevice?
  @State private var newName = ""
  @State private var removing: AdminDevice?
  @State private var addingPerson = false
  @State private var personName = ""
  let done: () -> Void

  init(serverKey: String, serverName: String, done: @escaping () -> Void) {
    _admin = StateObject(wrappedValue: ServerAdmin(serverKey: serverKey, serverName: serverName))
    self.done = done
  }

  var body: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(14)) {
      HStack {
        Text("Administer \(admin.serverName)").font(MVTheme.font(20)).foregroundStyle(MVTheme.title)
          .lineLimit(1).truncationMode(.middle)
        Spacer()
        if admin.busy { ProgressView().controlSize(.small) }
      }
      Group {
        if admin.offered == nil {
          HStack(spacing: MVTheme.space(8)) {
            ProgressView().controlSize(.small)
            Text("Asking the server…").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
          }
        } else if admin.offered == false {
          Text(ServerAdminRefusal.words(admin.refusal, server: admin.serverName))
            .font(MVTheme.font(12)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
        } else if !admin.unlocked {
          unlockView
        } else {
          manageView
        }
      }
      if !admin.message.isEmpty {
        // A refusal: the icon set's triangle in the accent, as the bar's warnings are.
        HStack(alignment: .firstTextBaseline, spacing: MVTheme.space(6)) {
          Image(systemName: "exclamationmark.triangle.fill").font(.system(size: 11))
          Text(admin.message).font(MVTheme.font(12)).fixedSize(horizontal: false, vertical: true)
        }
        .foregroundStyle(MVTheme.accent)
      }
      HStack {
        if admin.unlocked {
          Button("Lock") { admin.lock() }.help("Forget the passphrase on this Mac now")
        }
        Spacer()
        Button("Done") {
          admin.lock()
          done()
        }
        .keyboardShortcut(.cancelAction)
      }
    }
    .padding(MVTheme.space(20))
    .frame(width: 560)
    .task { await admin.start() }
    .alert("Rename", isPresented: Binding(get: { renaming != nil }, set: { if !$0 { renaming = nil } })) {
      TextField("Name", text: $newName)
      Button("Cancel", role: .cancel) {}
      Button("Rename") {
        guard let d = renaming else { return }
        let name = newName.trimmingCharacters(in: .whitespaces)
        Task { await admin.change(["do": "rename", "key": d.key, "name": name]) }
      }
      .disabled(newName.trimmingCharacters(in: .whitespaces).isEmpty)
    } message: {
      Text("The name this device is listed under on \(admin.serverName).")
    }
    .confirmationDialog(removing.map { "Remove “\($0.name)”?" } ?? "",
                        isPresented: Binding(get: { removing != nil }, set: { if !$0 { removing = nil } }),
                        titleVisibility: .visible) {
      Button("Remove", role: .destructive) {
        guard let d = removing else { return }
        Task { await admin.change(["do": "revoke", "key": d.key]) }
      }
    } message: {
      Text(removing?.adminNow == true
           ? "It is signed in as admin right now. It loses access at once and has to be paired again."
           : "It loses access at once and has to be paired again.")
    }
    .alert("Add Person", isPresented: $addingPerson) {
      TextField("Name", text: $personName)
      Button("Cancel", role: .cancel) {}
      Button("Add") {
        let name = personName.trimmingCharacters(in: .whitespaces)
        Task { await admin.change(["do": "person_set", "name": name, "role": "change"]) }
      }
      .disabled(personName.trimmingCharacters(in: .whitespaces).isEmpty)
    } message: {
      Text("Their devices can change files. You can change that after.")
    }
  }

  private var unlockView: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(10)) {
      Text("Enter the server's admin passphrase to manage its phones, computers and people from this Mac. It's checked by the server and never kept here.")
        .font(MVTheme.font(12)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      HStack {
        SecureField("Admin passphrase", text: $passphrase)
          .textFieldStyle(.roundedBorder)
          .onSubmit(unlock)
          .disabled(admin.lockedOut)
        Button("Unlock", action: unlock)
          .keyboardShortcut(.defaultAction)
          .disabled(passphrase.isEmpty || admin.busy || admin.lockedOut)
      }
    }
  }

  private func unlock() {
    guard !admin.lockedOut else { return }
    let typed = passphrase
    passphrase = ""
    guard !typed.isEmpty else { return }
    Task { await admin.unlock(typed) }
  }

  /// In a box that scrolls: the Trash section (#834) can open long lists of files.
  private var manageView: some View {
    ScrollView { manageList }.frame(minHeight: 260, maxHeight: 520)
  }

  private var manageList: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(6)) {
      Text("Phones and computers").font(MVTheme.font(13)).fontWeight(.semibold).foregroundStyle(MVTheme.title)
      if admin.devices.isEmpty {
        Text("Nothing is paired.").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
      }
      ForEach(admin.devices) { deviceRow($0) }
      if admin.devices.contains(where: { $0.computer && !$0.unlimited }) {
        Text("A computer's role reaches its Finder share once someone presses Finish… on the server itself.")
          .font(MVTheme.font(11)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      }
      Spacer().frame(height: MVTheme.space(10))

      HStack {
        Text("People").font(MVTheme.font(13)).fontWeight(.semibold).foregroundStyle(MVTheme.title)
        Spacer()
        Button("Add Person…") {
          personName = ""
          addingPerson = true
        }
        .disabled(admin.busy)
      }
      if admin.people.isEmpty {
        Text("No one yet. A person's role is every one of their devices' role.")
          .font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
      }
      ForEach(admin.people) { personRow($0) }

      // A shared folder's trash (#834): ServerAdminTrash.swift.
      Spacer().frame(height: MVTheme.space(10))
      ServerTrashSection(serverKey: admin.serverKey) { [weak admin] in admin?.unlocked = false }
    }
    .frame(maxWidth: .infinity, alignment: .leading)
  }

  private func roleBinding(_ current: String, apply: @escaping (String) -> Void) -> Binding<String> {
    Binding(get: { current }, set: { new in if new != current { apply(new) } })
  }

  private func deviceRow(_ d: AdminDevice) -> some View {
    HStack(spacing: MVTheme.space(8)) {
      Image(systemName: d.computer ? "laptopcomputer" : "iphone").foregroundStyle(MVTheme.body).frame(width: 18)
      VStack(alignment: .leading, spacing: 1) {
        Text(d.name).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
        if let note = deviceNote(d) {
          Text(note).font(MVTheme.font(11)).foregroundStyle(MVTheme.body).lineLimit(1)
        }
      }
      Spacer(minLength: MVTheme.space(8))
      if d.unlimited {
        Text("Can change files").font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
          .help("A phone that backs up. Its backup is turned off on the server's own card.")
      } else if d.person.isEmpty {
        Picker("", selection: roleBinding(d.role) { role in
          Task { await admin.change(["do": "grant", "key": d.key, "role": role]) }
        }) {
          Text("Can view files").tag("view")
          Text("Can change files").tag("change")
        }
        .labelsHidden().frame(width: 150).disabled(admin.busy)
      }
      Menu {
        Button("Rename…") {
          newName = d.name
          renaming = d
        }
        if !admin.people.isEmpty {
          Menu("Belongs To") {
            Button("Nobody") { Task { await admin.change(["do": "device_person", "key": d.key, "person": ""]) } }
            ForEach(admin.people) { p in
              Button(p.name) { Task { await admin.change(["do": "device_person", "key": d.key, "person": p.name]) } }
            }
          }
        }
        if d.key != admin.ownKey {
          Divider()
          Button("Remove…", role: .destructive) { removing = d }
        }
      } label: {
        Image(systemName: "ellipsis.circle")
      }
      .menuStyle(.borderlessButton).menuIndicator(.hidden).fixedSize().disabled(admin.busy)
      .accessibilityLabel("More for \(d.name)")
    }
    .padding(.vertical, MVTheme.space(3))
  }

  private func deviceNote(_ d: AdminDevice) -> String? {
    var parts: [String] = []
    if d.key == admin.ownKey { parts.append("This Mac") }
    if !d.person.isEmpty { parts.append("\(d.person)'s · " + (d.role == "change" ? "Can change files" : "Can view files")) }
    if d.guest { parts.append("Guest") }
    if d.expires > 0 {
      parts.append("Until " + Date(timeIntervalSince1970: TimeInterval(d.expires)).formatted(date: .abbreviated, time: .shortened))
    }
    if d.adminNow && d.key != admin.ownKey { parts.append("Signed in as admin") }
    return parts.isEmpty ? nil : parts.joined(separator: " · ")
  }

  private func personRow(_ p: AdminPerson) -> some View {
    HStack(spacing: MVTheme.space(8)) {
      Image(systemName: "person.crop.circle").foregroundStyle(MVTheme.body).frame(width: 18)
      VStack(alignment: .leading, spacing: 1) {
        Text(p.name).font(MVTheme.font()).foregroundStyle(MVTheme.title).lineLimit(1)
        Text(p.devices == 1 ? "1 device" : "\(p.devices) devices").font(MVTheme.font(11)).foregroundStyle(MVTheme.body)
      }
      Spacer(minLength: MVTheme.space(8))
      Picker("", selection: roleBinding(p.role) { role in
        Task { await admin.change(["do": "person_set", "name": p.name, "role": role]) }
      }) {
        Text("Can view files").tag("view")
        Text("Can change files").tag("change")
      }
      .labelsHidden().frame(width: 150).disabled(admin.busy)
      Button(role: .destructive) {
        Task { await admin.change(["do": "person_remove", "name": p.name]) }
      } label: {
        Image(systemName: "minus.circle")
      }
      .buttonStyle(.borderless).disabled(admin.busy)
      .help("Remove \(p.name). Their devices keep the access they have.")
      .accessibilityLabel("Remove \(p.name)")
    }
    .padding(.vertical, MVTheme.space(3))
  }
}
