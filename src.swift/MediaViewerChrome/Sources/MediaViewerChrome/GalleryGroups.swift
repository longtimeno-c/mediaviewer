// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The gallery's date groups and Memories row (#814, docs/design/16 "Gallery"). With Group
// set to Days, Months or Years and a date-ordered listing (a folder sorted by date taken,
// All photos), the photos fall under a header wherever their group changes, each group
// starting a row of its own. The rule is io/gallery_groups.h's (group_key, section_starts):
// the host moves the arrow keys by it (galleryMoveRows), so the grid drawn here and the
// keys agree. The groups are worked out once per listing, filter, days and setting, never
// per render: a 24,000-item library is one pass over its days.
import Foundation
import MVChromeBridge

/// One group of shown photos: its header and its cells (listing indices, grid order).
struct GallerySection: Identifiable {
  /// Its first cell's place among the shown photos: unique, and stable while the
  /// listing and the filter are.
  let id: Int
  let title: String
  let items: ArraySlice<Int>
}

/// One card of a dated list's Memories row (mv_chrome_list_memories_json).
struct GalleryMemory: Identifiable, Equatable {
  let id: Int
  let title: String
  let detail: String
  let first: Int
  let count: Int
  let cover: Int
}

enum GalleryDates {
  /// io::group_key: the day (yyyymmdd), its month (yyyymm) or its year; 0 for no date.
  static func key(_ day: Int32, group: Int32) -> Int32 {
    guard day > 0 else { return 0 }
    switch group {
    case 1: return day
    case 2: return day / 100
    case 3: return day / 10000
    default: return 0
    }
  }

  private static let utc = TimeZone(identifier: "UTC")!

  private static func formatter(_ template: String) -> DateFormatter {
    let f = DateFormatter()
    f.timeZone = utc
    f.setLocalizedDateFormatFromTemplate(template)
    return f
  }

  // The capture day's own calendar: a key is shown as it is, never moved by a zone.
  private static let dayFormat = formatter("EEEEdMMMMy")    // Saturday 14 December 2024
  private static let monthFormat = formatter("MMMMy")       // December 2024

  private static func date(_ day: Int32) -> Date? {
    var c = DateComponents()
    c.calendar = Calendar(identifier: .gregorian)
    c.calendar?.timeZone = utc
    c.timeZone = utc
    c.year = Int(day / 10000)
    c.month = Int(max(1, day / 100 % 100))
    c.day = Int(max(1, day % 100))
    return c.date
  }

  /// "Saturday 14 December 2024 · 12", "December 2024 · 291", "2024 · 3,535", "No date · 4".
  static func title(key: Int32, group: Int32, count: Int) -> String {
    let n = count.formatted()
    guard key > 0 else { return "No date · \(n)" }
    switch group {
    case 1:
      return (date(key).map { dayFormat.string(from: $0) } ?? String(key)) + " · \(n)"
    case 2:
      return (date(key * 100 + 1).map { monthFormat.string(from: $0) } ?? String(key)) + " · \(n)"
    default:
      return "\(key) · \(n)"
    }
  }

  static func memories(json: String, count: Int) -> [GalleryMemory] {
    guard !json.isEmpty, let data = json.data(using: .utf8),
          let rows = (try? JSONSerialization.jsonObject(with: data)) as? [[String: Any]] else { return [] }
    var out: [GalleryMemory] = []
    for row in rows {
      let first = (row["first"] as? NSNumber)?.intValue ?? -1
      guard first >= 0, first < count else { continue }
      let cover = (row["cover"] as? NSNumber)?.intValue ?? first
      out.append(GalleryMemory(
        id: out.count,
        title: row["title"] as? String ?? "",
        detail: row["detail"] as? String ?? "",
        first: first,
        count: (row["count"] as? NSNumber)?.intValue ?? 0,
        cover: cover >= 0 && cover < count ? cover : first))
    }
    return out
  }
}

/// The groups of what the grid shows, made again only when an input moves. Not
/// observed: the gallery's body asks it on each pass and gets the cached answer.
@MainActor
final class GalleryGroupCache {
  static let shared = GalleryGroupCache()

  private var daysGeneration: UInt64 = .max
  private var group: Int32 = -1
  private var filter: [Int]?
  private var nameCount = -1
  private(set) var sections: [GallerySection] = []

  /// The groups of the shown photos (`filter`, file search's indices, or the whole
  /// listing), or [] when the listing is not grouped.
  func sections(store: FolderStore, filter: [Int]?) -> [GallerySection] {
    let wanted: Int32 = store.dated ? store.galleryGroup : 0
    // An array compare is a buffer identity check while the filter is unchanged.
    if daysGeneration == store.daysGeneration, group == wanted, nameCount == store.names.count,
       self.filter == filter {
      return sections
    }
    daysGeneration = store.daysGeneration
    group = wanted
    nameCount = store.names.count
    self.filter = filter
    guard wanted != 0, nameCount > 0 else {
      sections = []
      return sections
    }
    let count = nameCount
    let shown = filter.map { $0.filter { $0 >= 0 && $0 < count } } ?? store.itemIndices
    let days = store.days
    var out: [GallerySection] = []
    var start = 0
    var current: Int32 = 0
    for (pos, index) in shown.enumerated() {
      let k = GalleryDates.key(index < days.count ? days[index] : 0, group: wanted)
      if pos == 0 {
        current = k
      } else if k != current {
        out.append(GallerySection(id: start, title: GalleryDates.title(key: current, group: wanted, count: pos - start),
                                  items: shown[start..<pos]))
        start = pos
        current = k
      }
    }
    if !shown.isEmpty {
      out.append(GallerySection(id: start, title: GalleryDates.title(key: current, group: wanted, count: shown.count - start),
                                items: shown[start..<shown.count]))
    }
    sections = out
    return sections
  }
}
