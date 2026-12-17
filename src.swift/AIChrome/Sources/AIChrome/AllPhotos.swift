// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// ⌘⇧T (#814, #815; docs/design/17 "Timeline"): All photos, in the Gallery. Every indexed
// photo and clip (all indexed roots), newest first and No date last, opened as a dated
// list the gallery groups by Days, Months or Years, with the library's Memories (On this
// day, trips) as a row of cards above the groups. Dates live in the Gallery: there is no
// Timeline panel of its own (owner, 2026-12-14).
//
// Both reads from the pack (timeline_items_json, moments_json) and the work over them run
// off the main thread; the main thread only hands the host the finished request.
import AppKit
import CAiApi
import Foundation

/// What the host's openList: is given, made off the main thread.
struct AllPhotosRequest: Sendable {
  let paths: [String]
  let days: [Int32]
  let memories: String  // JSON, "" none
}

enum AllPhotos {
  /// Photos and clips (MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS), in every indexed folder
  /// (MV_AI_SCOPE_ALL): the library, not the open folder.
  static let kinds: UInt32 = 1 | 2
  static let scope: UInt32 = 2
  /// Every day there is, and No date.
  static let everything = "00010101-99991231,none"
  static let title = "All photos"
  /// Months: the grouping All photos asks for when the Group setting is None.
  static let group: Int32 = 2

  /// [worker] The list and its memories, or nil when the pack cannot say (an older
  /// pack, nothing indexed).
  static func read(_ t: AITable, today: Int32) -> AllPhotosRequest? {
    let json = t.json {
      t.a.timeline_items_json?(t.ctx, everything, "", scope, kinds, $0, $1, $2) ?? MV_ERR_INVALID_ARG
    }
    guard let root = parseJSON(json) as? [String: Any], let paths = root["paths"] as? [String],
          !paths.isEmpty else { return nil }
    let ids = (root["ids"] as? [Any] ?? []).map { int64($0) }
    // An older pack gives no days: the list opens undated (one block, no groups).
    let rawDays = root["days"] as? [Any] ?? []
    let days = rawDays.count == paths.count ? rawDays.map { Int32(truncatingIfNeeded: int64($0)) } : []
    var memories = ""
    if !days.isEmpty, t.a.moments_json != nil {
      let m = t.json { t.a.moments_json?(t.ctx, today, "", scope, kinds, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      if let m = parseJSON(m) as? [String: Any] {
        memories = cards(m, days: days, ids: ids.count == paths.count ? ids : [], today: today)
      }
    }
    return AllPhotosRequest(paths: paths, days: days, memories: memories)
  }

  /// moments_json's On this day and trips as the gallery's cards: {"title","detail",
  /// "first","count","cover"}, positions in the list. A memory's days are contiguous
  /// in it (newest first by capture time, so by day).
  static func cards(_ m: [String: Any], days: [Int32], ids: [Int64], today: Int32) -> String {
    var at: [Int64: Int] = [:]
    at.reserveCapacity(ids.count)
    for (i, id) in ids.enumerated() where at[id] == nil { at[id] = i }
    /// The positions of the days first...last: (first position, how many).
    func span(_ first: Int32, _ last: Int32) -> (Int, Int)? {
      guard let lo = days.firstIndex(where: { $0 >= first && $0 <= last }) else { return nil }
      var hi = lo
      while hi + 1 < days.count, days[hi + 1] >= first, days[hi + 1] <= last { hi += 1 }
      return (lo, hi - lo + 1)
    }
    var out: [[String: Any]] = []
    func add(title: String, detail: String, first: Int32, last: Int32, cover: Int64) {
      guard let (lo, n) = span(first, last) else { return }
      let c = at[cover].flatMap { $0 >= lo && $0 < lo + n ? $0 : nil } ?? lo
      out.append(["title": title, "detail": detail + " · " + n.formatted(), "first": lo, "count": n, "cover": c])
    }
    for o in m["on_this_day"] as? [[String: Any]] ?? [] {
      let day = Int32(truncatingIfNeeded: int64(o["day"]))
      let years = Int(today / 10000) - Int(day / 10000)
      add(title: years == 1 ? "A year ago" : "\(years) years ago", detail: dayLine(day),
          first: day, last: day, cover: int64(o["cover"]))
    }
    for o in m["trips"] as? [[String: Any]] ?? [] {
      let first = Int32(truncatingIfNeeded: int64(o["first"])), last = Int32(truncatingIfNeeded: int64(o["last"]))
      let name = o["name"] as? String ?? ""
      add(title: name.isEmpty ? "A trip" : name, detail: rangeLine(first, last),
          first: first, last: last, cover: int64(o["cover"]))
    }
    guard !out.isEmpty, let data = try? JSONSerialization.data(withJSONObject: out) else { return "" }
    return String(decoding: data, as: UTF8.self)
  }

  // MARK: words

  private static let utc = TimeZone(identifier: "UTC")!

  private static func date(_ key: Int32) -> Date? {
    var c = Calendar(identifier: .gregorian)
    c.timeZone = utc
    var dc = DateComponents()
    dc.year = Int(key / 10000)
    dc.month = Int(key / 100 % 100)
    dc.day = Int(key % 100)
    return c.date(from: dc)
  }

  /// "Sat 14 Dec 2024": the capture day's own calendar, never moved by a time zone.
  static func dayLine(_ key: Int32) -> String {
    guard let d = date(key) else { return String(key) }
    let f = DateFormatter()
    f.timeZone = utc
    f.setLocalizedDateFormatFromTemplate("EEEdMMMy")
    return f.string(from: d)
  }

  /// "29 – 31 Dec 2025".
  static func rangeLine(_ first: Int32, _ last: Int32) -> String {
    guard first != last else { return dayLine(first) }
    guard let a = date(first), let b = date(last) else { return "" }
    let f = DateIntervalFormatter()
    f.timeZone = utc
    f.dateTemplate = "dMMMy"
    return f.string(from: a, to: b)
  }

  /// Today on this Mac's calendar, as On this day means it.
  static func todayKey() -> Int32 {
    let c = Calendar.current.dateComponents([.year, .month, .day], from: Date())
    // One step at a time: as one expression the CI compiler gives up type-checking it.
    let year: Int = c.year ?? 1970
    let month: Int = c.month ?? 1
    let day: Int = c.day ?? 1
    let key: Int = year * 10000 + month * 100 + day
    return Int32(key)
  }
}

/// The chrome, weakly, across the hop to a worker and back: read on the main actor only.
final class WeakChrome: @unchecked Sendable {
  weak var chrome: MVAIChrome?
  init(_ chrome: MVAIChrome) { self.chrome = chrome }
}
