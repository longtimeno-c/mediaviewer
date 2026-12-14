// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/albums.md (#819): the values behind the Collections view. Pure Foundation, no
// bridge, so the test target compiles it through a symlink (CollectionsModelTests.swift):
// what mv_albums_call's answers (mediaviewer.h 0.48) read as, the requests the view sends,
// and where a move puts a row. The Windows twin is src.managed/Shared/CollectionWords.cs.
import Foundation

/// A live collection: an owner's album or a kept suggestion (trip, person, place …).
struct CollectionRow: Identifiable, Equatable {
  let id: String
  let name: String
  let count: Int
  /// An openable path, "" when it has no items.
  let cover: String
  let kind: String
  let pinned: Bool
  /// The folder it is kept in step with (albums.md §1.1); "" for an ordinary album.
  let folder: String
  let subfolders: Bool

  var follows: Bool { !folder.isEmpty }

  /// What the row says under its name: "12 items · Trip", "12 items · Kept in step with Holiday".
  var detail: String {
    let items = CollectionWords.items(count)
    if follows { return "\(items) · Kept in step with \((folder as NSString).lastPathComponent)" }
    let what = CollectionWords.kind(kind)
    return what == "Album" ? items : "\(items) · \(what)"
  }
}

/// An album in Recently deleted (kept 30 days).
struct DeletedCollection: Identifiable, Equatable {
  let id: String
  let name: String
  let count: Int
}

/// One reference in a collection, as `items` resolved it.
struct CollectionItem: Identifiable, Equatable {
  let entry: String
  let path: String
  let name: String
  /// here, moved (found again and repointed), missing, remote (a Photos or server item).
  let state: String
  /// A followed folder's file has no entry (it is read from the folder): its path keys it.
  var id: String { entry.isEmpty ? "path:" + path : entry }
  var missing: Bool { state == "missing" }
}

struct CollectionItems: Equatable {
  var id = ""
  var name = ""
  var items: [CollectionItem] = []
  var missing = 0
  var folder = ""
  /// A followed folder that cannot be read now: the items are the ones kept from before.
  var folderMissing = false
}

enum SuggestionState: String {
  case ready, computing, unavailable
}

/// An offer from a producer (Local search, the timeline). `json` is the object exactly as
/// `suggestions` gave it: keep and dismiss pass it back, with the name edited if wanted.
struct SuggestionCard: Identifiable, Equatable {
  let id: String
  let kind: String
  let name: String
  let reason: String
  let count: Int
  let coverPath: String
  let json: String
}

enum CollectionWords {
  static func items(_ n: Int) -> String { n == 1 ? "1 item" : "\(n) items" }

  static func kind(_ kind: String) -> String {
    switch kind {
    case "trip": return "Trip"
    case "on-this-day": return "On this day"
    case "person": return "Person"
    case "place": return "Place"
    case "event": return "Event"
    case "highlights": return "Highlights"
    default: return "Album"
    }
  }

  /// The viewer's list title for a collection: its name, and how many of its items could
  /// not be found (they are never dropped: the view lists them, the title says so).
  static func listTitle(_ name: String, missing: Int) -> String {
    missing == 0 ? name : "\(name) (\(missing) missing)"
  }

  /// "Added 3 items to Beach", or that they were all there already.
  static func added(_ added: Int, of asked: Int, to name: String) -> String {
    if added == 0 { return asked == 1 ? "Already in \(name)" : "Already all in \(name)" }
    return "Added \(items(added)) to \(name)"
  }

  /// A status name the core refused with, in words.
  static func error(_ status: String) -> String {
    switch status {
    case "MV_ERR_PERMISSION_DENIED": return "The albums file can't be read, so nothing was changed."
    case "MV_ERR_INVALID_ARG": return "That couldn't be done (the album or a file may be gone)."
    default: return "That couldn't be done."
    }
  }
}

enum CollectionsJSON {
  static func object(_ text: String) -> [String: Any] {
    (try? JSONSerialization.jsonObject(with: Data(text.utf8))) as? [String: Any] ?? [:]
  }

  private static func int(_ v: Any?) -> Int { (v as? NSNumber)?.intValue ?? 0 }

  /// The core's refusal, when the answer is one ({"error":"<status>"}).
  static func error(_ text: String) -> String? { object(text)["error"] as? String }

  static func listing(_ text: String) -> (rows: [CollectionRow], deleted: [DeletedCollection], readOnly: Bool) {
    let o = object(text)
    let rows = (o["albums"] as? [[String: Any]] ?? []).compactMap { a -> CollectionRow? in
      guard let id = a["id"] as? String else { return nil }
      return CollectionRow(id: id, name: a["name"] as? String ?? "", count: int(a["count"]),
                           cover: a["cover"] as? String ?? "", kind: a["kind"] as? String ?? "album",
                           pinned: a["pinned"] as? Bool ?? false, folder: a["folder"] as? String ?? "",
                           subfolders: a["subfolders"] as? Bool ?? false)
    }
    let deleted = (o["deleted"] as? [[String: Any]] ?? []).compactMap { a -> DeletedCollection? in
      guard let id = a["id"] as? String else { return nil }
      return DeletedCollection(id: id, name: a["name"] as? String ?? "", count: int(a["count"]))
    }
    return (rows, deleted, o["read_only"] as? Bool ?? false)
  }

  static func items(_ text: String) -> CollectionItems? {
    let o = object(text)
    guard let id = o["id"] as? String else { return nil }
    let items = (o["items"] as? [[String: Any]] ?? []).compactMap { r -> CollectionItem? in
      guard let entry = r["entry"] as? String else { return nil }
      let path = r["path"] as? String ?? ""
      let name = r["name"] as? String ?? ""
      return CollectionItem(entry: entry, path: path,
                            name: name.isEmpty ? (path as NSString).lastPathComponent : name,
                            state: r["state"] as? String ?? "here")
    }
    return CollectionItems(id: id, name: o["name"] as? String ?? "", items: items, missing: int(o["missing"]),
                           folder: o["folder"] as? String ?? "", folderMissing: o["folder_missing"] as? Bool ?? false)
  }

  static func suggestions(_ text: String) -> (state: SuggestionState, cards: [SuggestionCard]) {
    let o = object(text)
    let state = SuggestionState(rawValue: o["state"] as? String ?? "") ?? .unavailable
    let cards = (o["suggestions"] as? [[String: Any]] ?? []).compactMap { s -> SuggestionCard? in
      guard let id = s["id"] as? String,
            let data = try? JSONSerialization.data(withJSONObject: s, options: [.sortedKeys]),
            let json = String(data: data, encoding: .utf8) else { return nil }
      return SuggestionCard(id: id, kind: s["kind"] as? String ?? "", name: s["name"] as? String ?? "",
                            reason: s["reason"] as? String ?? "", count: int(s["count"]),
                            coverPath: s["cover_path"] as? String ?? "", json: json)
    }
    return (state, cards)
  }

  /// {"do":verb, ...fields}.
  static func request(_ verb: String, _ fields: [String: Any] = [:]) -> String {
    var o = fields
    o["do"] = verb
    guard let data = try? JSONSerialization.data(withJSONObject: o, options: [.sortedKeys]) else { return "{}" }
    return String(data: data, encoding: .utf8) ?? "{}"
  }

  /// keep (with the name as edited) or dismiss: the suggestion goes back as it came. An
  /// empty name keeps the producer's.
  static func answer(_ card: SuggestionCard, keep: Bool, name: String = "") -> String {
    var s = object(card.json)
    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
    if keep && !trimmed.isEmpty { s["name"] = trimmed }
    return request(keep ? "keep" : "dismiss", ["suggestion": s])
  }
}

enum CollectionOrder {
  /// The `before` that moves `ids[index]` one place up (delta -1) or down (+1), as the
  /// `move` and `order` verbs take it ("" is the end); nil when it cannot go that way.
  /// [groupStart, groupEnd) keeps pinned collections among themselves: a move never
  /// crosses its edges.
  static func before(_ ids: [String], moving index: Int, by delta: Int, groupStart: Int = 0,
                     groupEnd: Int? = nil) -> String? {
    let end = min(groupEnd ?? ids.count, ids.count)
    guard index >= groupStart, index < end else { return nil }
    if delta < 0 {
      guard index - 1 >= groupStart else { return nil }
      return ids[index - 1]
    }
    guard index + 1 < end else { return nil }
    return index + 2 < ids.count ? ids[index + 2] : ""
  }
}
