// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Issue #834: the values behind the Server admin sheet's Trash section (ServerAdminTrash.swift):
// each shared folder's trash from `roots`, one `trash_list` page, the words the sheet says and
// the {"do":…} verbs it sends, as the Windows sheet's ServerAdminWords.cs. Pure: no bridge here,
// so the package tests compile it through a symlink.
import Foundation

/// A shared folder the server lists (`roots`), with what its trash holds.
struct TrashFolder: Identifiable, Equatable {
  let id: String
  let label: String
  let trashBytes: Int64
  let trashFiles: Int64
}

/// One file in a folder's trash: the UTC day it was deleted ("2026-12-14") and where it was.
struct TrashItem: Identifiable, Equatable {
  let day: String
  let rel: String
  let size: Int64
  let mtime: Int64
  var id: String { day + "/" + rel }

  /// Its file name, and the folder it was in ("" at the top of the shared folder).
  var name: String { rel.split(separator: "/").last.map(String.init) ?? rel }
  var folder: String {
    guard let slash = rel.lastIndex(of: "/") else { return "" }
    return String(rel[..<slash])
  }
}

/// One day of a folder's trash: all its files and bytes (not one page's).
struct TrashDay: Equatable {
  let day: String
  let count: Int64
  let bytes: Int64
}

/// One page of `trash_list`; `next` is where the next page starts (nil: none).
struct TrashPage: Equatable {
  var count: Int64 = 0
  var bytes: Int64 = 0
  var capped = false
  var days: [TrashDay] = []
  var items: [TrashItem] = []
  var next: Int64?
}

enum TrashWords {
  /// The automatic emptying's choices (`set_trash_days`): 0 is off.
  static let dayChoices: [Int64] = [0, 30, 90, 365]

  static func int(_ v: Any?) -> Int64 { (v as? NSNumber)?.int64Value ?? 0 }

  static func folders(_ roots: [String: Any]) -> [TrashFolder] {
    (roots["roots"] as? [[String: Any]] ?? []).compactMap { r in
      guard let id = r["id"] as? String, !id.isEmpty else { return nil }
      let t = r["trash"] as? [String: Any] ?? [:]
      return TrashFolder(id: id, label: r["label"] as? String ?? "", trashBytes: int(t["bytes"]),
                         trashFiles: int(t["files"]))
    }
  }

  /// The server's automatic emptying (days, 0 off); nil from a server too old to have it.
  static func autoDays(_ roots: [String: Any]) -> Int64? {
    (roots["trash_days"] as? NSNumber)?.int64Value
  }

  static func page(_ answer: [String: Any]) -> TrashPage {
    var p = TrashPage()
    p.count = int(answer["count"])
    p.bytes = int(answer["bytes"])
    p.capped = answer["capped"] as? Bool ?? false
    p.days = (answer["days"] as? [[String: Any]] ?? []).compactMap { d in
      guard let day = d["day"] as? String, !day.isEmpty else { return nil }
      return TrashDay(day: day, count: int(d["count"]), bytes: int(d["bytes"]))
    }
    p.items = (answer["entries"] as? [[String: Any]] ?? []).compactMap { e in
      guard let day = e["day"] as? String, !day.isEmpty, let rel = e["rel"] as? String, !rel.isEmpty else { return nil }
      return TrashItem(day: day, rel: rel, size: int(e["size"]), mtime: int(e["mtime"]))
    }
    p.next = (answer["next"] as? NSNumber)?.int64Value
    return p
  }

  static func size(_ bytes: Int64) -> String { ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file) }
  static func items(_ n: Int64) -> String { n == 1 ? "1 item" : "\(n) items" }

  /// "Empty", "12 items · 4.2 MB".
  static func summary(files: Int64, bytes: Int64) -> String {
    files <= 0 && bytes <= 0 ? "Empty" : "\(items(files)) · \(size(bytes))"
  }

  /// A day's heading, "Deleted Monday, 14 December 2026" in the person's own date words.
  /// The day is UTC, as the server files it.
  static func day(_ day: String, locale: Locale = .current) -> String {
    let f = DateFormatter()
    f.calendar = Calendar(identifier: .gregorian)
    f.timeZone = TimeZone(identifier: "UTC")
    f.locale = Locale(identifier: "en_US_POSIX")
    f.dateFormat = "yyyy-MM-dd"
    guard let d = f.date(from: day) else { return day }
    let out = DateFormatter()
    out.timeZone = TimeZone(identifier: "UTC")
    out.locale = locale
    out.dateStyle = .full
    out.timeStyle = .none
    return "Deleted " + out.string(from: d)
  }

  static func emptyQuestion(folder: String, files: Int64, bytes: Int64) -> String {
    "Permanently delete \(items(files)) (\(size(bytes))) from the trash of “\(folder)”? This can't be undone."
  }

  static func restored(asked: String, placed: String) -> String {
    placed.isEmpty || placed == asked ? "Put back “\(asked)”." : "Put back as “\(placed)”: “\(asked)” was taken."
  }

  static func emptied(files: Int64, bytes: Int64, left: Int64) -> String {
    (files <= 0 ? "Nothing was deleted." : "Deleted \(items(files)) (\(size(bytes))) for good.")
      + (left > 0 ? " Some of it is in use and was left; try again later." : "")
  }

  /// "Never", "After 30 days", "After 1 year".
  static func autoWords(_ days: Int64) -> String {
    days <= 0 ? "Never" : days == 365 ? "After 1 year" : "After \(days) days"
  }

  // ---- the verbs -----------------------------------------------------------------------------

  static func roots() -> [String: Any] { ["do": "roots"] }
  static func list(root: String, offset: Int64 = 0) -> [String: Any] {
    offset > 0 ? ["do": "trash_list", "root": root, "offset": offset] : ["do": "trash_list", "root": root]
  }
  static func restore(root: String, day: String, rel: String) -> [String: Any] {
    ["do": "trash_restore", "root": root, "day": day, "rel": rel]
  }
  static func empty(root: String) -> [String: Any] { ["do": "trash_empty", "root": root] }
  static func setAutoDays(_ days: Int64) -> [String: Any] { ["do": "set_trash_days", "days": days] }
}
