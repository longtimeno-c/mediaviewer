// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #814 Timeline (years, months, days, a scrubber) and #815 Memories (On this day, trips), both on
// All media under its folders.
import MobileKit
import SwiftUI

/// All media as a timeline (#814): under its folders and Memories, a switch between Years and
/// Months (cover tiles with counts) and Days (the grid with a header per day and a scrubber down the
/// edge), No date last. Until the timeline is read, All media's own grid stands in for it.
struct LibraryTimeline<Header: View>: View {
  enum Mode: String, CaseIterable, Identifiable {
    case years = "Years", months = "Months", days = "Days"
    var id: String { rawValue }
  }

  /// All media: its grid while the timeline is read, or if it cannot be.
  let page: FolderPage
  @ViewBuilder var header: Header

  @Environment(AppModel.self) private var model
  @State private var mode = Mode.days
  @State private var entries = GridSource.empty
  @State private var days: [DayRange] = []
  /// The day the grid scrolls to (its first position).
  @State private var target: Int?

  static var context: String { "timeline" }

  var body: some View {
    Group {
      if days.isEmpty {
        MediaGrid(sections: page.sections, entries: page.entries, context: page.context) { header }
      } else {
        switch mode {
        case .days:
          MediaGrid(sections: sections, entries: entries, context: Self.context, scrollTarget: $target) {
            header
            picker
          }
          .overlay(alignment: .trailing) {
            Scrubber(days: days) { target = $0 }.frame(width: 28)
          }
        case .months:
          CoverGrid(groups: TimelineGroups.group(days, by: \.month), title: TimelineDates.month, wide: false,
                    marked: TimelineMarks.months(model.library.shownMemories), pick: open) { header; picker }
        case .years:
          CoverGrid(groups: TimelineGroups.group(days, by: \.year), title: TimelineDates.year, wide: true,
                    marked: TimelineMarks.years(model.library.shownMemories), pick: open) { header; picker }
        }
      }
    }
    // Read again for a new catalogue or a change of library (the page listed again).
    .task(id: TimelineKey(catalogue: model.connection.catalogue, signature: page.entriesSignature,
                          count: page.entries.count)) { await load() }
  }

  private var picker: some View {
    Picker("Show", selection: $mode) {
      ForEach(Mode.allCases) { Text($0.rawValue).tag($0) }
    }
    .pickerStyle(.segmented)
    .padding(.horizontal, Theme.inset)
    .padding(.top, 12)
    .accessibilityIdentifier("timeline-mode")
  }

  /// A month or year tile goes to its first day in the Days grid.
  private func open(_ group: DayGroup) {
    mode = .days
    let first = group.firstPosition
    Task { @MainActor in
      // After the grid is on screen.
      target = nil
      await Task.yield()
      target = first
    }
  }

  /// A header per day; a day in a trip or an On this day memory says so (TimelineMarks).
  private var sections: [GridSection] {
    let marks = TimelineMarks.days(model.library.shownMemories, states: model.library.memoryStates)
    return days.map { day in
      var title = "\(TimelineDates.day(day.key)) · \(day.range.count)"
      if let mark = marks[day.key] { title += " · \(mark)" }
      return GridSection(id: String(day.key), title: title, range: day.range)
    }
  }

  private func load() async {
    guard let got = try? await model.library.timeline() else { return }
    entries = GridSource(list: got)
    days = got.days
  }
}

/// Where Memories sit on the timeline: the owner's ask (2026-12-14) that the timeline mark a kept
/// or suggested collection's dates. Trips win over On this day on a day both cover.
enum TimelineMarks {
  static func days(_ memories: [Memory], states: [String: SuggestionState]) -> [Int: String] {
    var out: [Int: String] = [:]
    for m in memories where m.kind == .onThisDay { out[m.first] = "On this day" }
    for m in memories where m.kind == .trip {
      let name = m.name.isEmpty ? "Trip" : "Trip to \(m.name)"
      let mark = states[m.id] == .kept ? "\(name) (album)" : name
      var day = m.first
      while day <= m.last, day != 0 {
        out[day] = mark
        day = next(day)
      }
    }
    return out
  }

  /// Months (yyyymm) a trip touches.
  static func months(_ memories: [Memory]) -> Set<Int> {
    var out = Set<Int>()
    for m in memories where m.kind == .trip {
      var month = m.first / 100
      while month <= m.last / 100 {
        out.insert(month)
        month = month % 100 == 12 ? (month / 100 + 1) * 100 + 1 : month + 1
      }
    }
    return out
  }

  static func years(_ memories: [Memory]) -> Set<Int> {
    Set(memories.filter { $0.kind == .trip }.flatMap { ($0.first / 10000)...($0.last / 10000) })
  }

  /// The day after a yyyymmdd key, on the proleptic Gregorian calendar.
  static func next(_ key: Int) -> Int {
    let (y, m, d) = (key / 10000, key / 100 % 100, key % 100)
    let leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0
    let length = [31, leap ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31][max(0, min(11, m - 1))]
    if d < length { return key + 1 }
    return m == 12 ? (y + 1) * 10000 + 101 : y * 10000 + (m + 1) * 100 + 1
  }
}

private struct TimelineKey: Hashable {
  let catalogue: CatalogueInfo?
  let signature: Int
  let count: Int
}

/// A month or a year of the timeline.
struct DayGroup: Identifiable {
  let key: Int  // a month (yyyymm) or a year; 0 for No date
  let count: Int
  let cover: MediaItem?
  let firstPosition: Int
  var id: Int { key }
}

enum TimelineGroups {
  /// Months or years from the days (newest first, No date last). Each takes the busiest day's cover.
  static func group(_ days: [DayRange], by key: KeyPath<DayRange, Int>) -> [DayGroup] {
    var out: [DayGroup] = []
    var busiest = 0
    for day in days {
      let k = day.isUndated ? 0 : day[keyPath: key]
      if let last = out.last, last.key == k {
        let cover = day.range.count > busiest ? day.cover : last.cover
        busiest = max(busiest, day.range.count)
        out[out.count - 1] = DayGroup(key: k, count: last.count + day.range.count, cover: cover,
                                      firstPosition: last.firstPosition)
      } else {
        busiest = day.range.count
        out.append(DayGroup(key: k, count: day.range.count, cover: day.cover, firstPosition: day.range.lowerBound))
      }
    }
    return out
  }
}

/// Months or years as cover tiles: name and count under each.
private struct CoverGrid<Header: View>: View {
  let groups: [DayGroup]
  let title: (Int) -> String
  let wide: Bool
  /// Groups holding a trip: an airplane beside the count.
  let marked: Set<Int>
  let pick: (DayGroup) -> Void
  @ViewBuilder var header: Header

  var body: some View {
    ScrollView {
      header
      LazyVGrid(columns: [GridItem(.adaptive(minimum: wide ? 170 : 110), spacing: 8)], spacing: 12) {
        ForEach(groups) { group in
          Button { pick(group) } label: {
            VStack(alignment: .leading, spacing: 4) {
              Cover(item: group.cover)
                .aspectRatio(1, contentMode: .fit)
                .clipShape(RoundedRectangle(cornerRadius: 6))
              Text(title(group.key)).font(.subheadline.weight(.semibold)).foregroundStyle(Theme.title)
                .lineLimit(1)
              HStack(spacing: 4) {
                Text(group.count.formatted())
                if marked.contains(group.key) {
                  Image(systemName: "airplane").accessibilityLabel("Trip")
                }
              }
              .font(.footnote).foregroundStyle(Theme.body)
            }
            // The cover's own picture takes no touches: the whole tile does.
            .contentShape(Rectangle())
          }
          .buttonStyle(.plain)
          .accessibilityElement(children: .combine)
          .accessibilityIdentifier("timeline-group:\(group.key)")
        }
      }
      .padding(Theme.inset)
    }
    .barHidesOnScroll()
  }
}

/// One item's thumbnail as a cover, or an empty square.
private struct Cover: View {
  let item: MediaItem?
  @Environment(AppModel.self) private var model

  var body: some View {
    Color.clear.overlay {
      if let item {
        MediaTile(entry: GridEntry(item: item), images: model.services.images)
          .allowsHitTesting(false)
      } else {
        Theme.surface.overlay { Image(systemName: "calendar").foregroundStyle(Theme.body) }
      }
    }
    .clipped()
  }
}

/// #815 On this day and trips, a row of cards on All media under its folders. Worked out on the
/// phone from the catalogue; nothing shows when there are none (no item on today's date in an
/// earlier year, no trips away from home). A card opens the viewer on that memory's days.
struct MemoryShelf: View {
  @Environment(AppModel.self) private var model
  @Environment(\.accessibilityReduceMotion) private var reduceMotion

  private var memories: [Memory] { model.library.shownMemories }

  var body: some View {
    // Always a view (of no height while there are no memories), so the task below runs: on an
    // empty Group it never would.
    VStack(alignment: .leading, spacing: 0) {
      Color.clear.frame(height: 0)
      if !memories.isEmpty {
        VStack(alignment: .leading, spacing: 8) {
          Text("Memories")
            .font(.subheadline.weight(.semibold))
            .foregroundStyle(Theme.title)
            .padding(.horizontal, Theme.inset)
            .accessibilityAddTraits(.isHeader)
          ScrollView(.horizontal, showsIndicators: false) {
            LazyHStack(spacing: 8) {
              ForEach(memories) { memory in
                Button { Task { await open(memory) } } label: {
                  MemoryCard(memory: memory, kept: model.library.memoryStates[memory.id] == .kept)
                }
                .buttonStyle(.plain)
                .contextMenu { if model.library.keepsMemories { actions(memory) } }
                .accessibilityIdentifier("memory:\(memory.id)")
              }
            }
            .padding(.horizontal, Theme.inset)
          }
        }
        .padding(.top, 12)
        .padding(.bottom, 4)
      }
    }
    // Again for a new catalogue, and on a new day.
    .task(id: ShelfKey(catalogue: model.connection.catalogue, today: TimelineDates.today())) {
      await model.library.loadMemories(today: TimelineDates.today())
    }
  }

  /// A suggested collection kept as an album, or never suggested again; the albums model holds
  /// both (LibraryStore.suggestions), so they last.
  @ViewBuilder private func actions(_ memory: Memory) -> some View {
    if model.library.memoryStates[memory.id] != .kept {
      Button { Task { await model.library.keep(memory) } } label: {
        Label("Keep as album", systemImage: "rectangle.stack.badge.plus")
      }
    }
    Button(role: .destructive) { Task { await model.library.dismiss(memory) } } label: {
      Label("Don't suggest this", systemImage: "eye.slash")
    }
  }

  private func open(_ memory: Memory) async {
    guard let picked = try? await model.library.timeline(days: memory.days), picked.count > 0 else { return }
    model.open(ViewerRequest(context: "memory", entries: GridSource(list: picked), startIndex: 0, playClip: false),
               reduceMotion: reduceMotion)
  }
}

private struct ShelfKey: Hashable {
  let catalogue: CatalogueInfo?
  let today: Int
}

private struct MemoryCard: View {
  let memory: Memory
  let kept: Bool

  var body: some View {
    // The words at the top: a clip's length is on the cover's bottom corner.
    ZStack(alignment: .topLeading) {
      Cover(item: memory.cover)
      LinearGradient(colors: [.black.opacity(0.6), .clear], startPoint: .top, endPoint: .center)
      VStack(alignment: .leading, spacing: 2) {
        Text(heading).font(.subheadline.weight(.semibold)).lineLimit(1)
        Text(detail).font(.caption).lineLimit(1)
      }
      .foregroundStyle(.white)
      .padding(8)
    }
    .overlay(alignment: .bottomLeading) {
      if kept {
        Label("Album", systemImage: "checkmark.circle.fill").font(.caption2.weight(.semibold))
          .foregroundStyle(.white)
          .padding(.horizontal, 6).padding(.vertical, 3)
          .background(.black.opacity(0.55), in: Capsule())
          .padding(6)
      }
    }
    .frame(width: 150, height: 150)
    .clipShape(RoundedRectangle(cornerRadius: Theme.cardRadius))
    .contentShape(RoundedRectangle(cornerRadius: Theme.cardRadius))
    .accessibilityElement(children: .combine)
  }

  private var heading: String {
    switch memory.kind {
    case .onThisDay:
      let years = TimelineDates.today() / 10000 - memory.first / 10000
      return years == 1 ? "A year ago" : "\(years) years ago"
    case .trip:
      return memory.name.isEmpty ? "A trip" : memory.name
    }
  }

  private var detail: String {
    let span = memory.first == memory.last ? TimelineDates.day(memory.first)
      : "\(TimelineDates.short(memory.first)) – \(TimelineDates.short(memory.last)) \(memory.last / 10000)"
    return "\(span) · \(memory.count)"
  }
}

/// A bar down the grid's edge: dragging along it goes through the days by month, the month shown
/// beside the finger. Its height stands for the list by position, so a busy month gets more of it.
private struct Scrubber: View {
  let days: [DayRange]
  let go: (Int) -> Void
  @State private var label: String?
  @State private var y: CGFloat = 0
  @State private var lastDay = -1

  var body: some View {
    GeometryReader { geo in
      let total = max(1, (days.last?.range.upperBound ?? 1))
      ZStack(alignment: .top) {
        Capsule().fill(Theme.lifted.opacity(label == nil ? 0.5 : 0.9)).frame(width: 6)
          .frame(maxHeight: .infinity).padding(.vertical, 8)
      }
      .frame(width: 28)
      .frame(maxWidth: .infinity, maxHeight: .infinity)
      .contentShape(Rectangle())
      // The month beside the finger, out to the left of the bar's own narrow strip.
      .overlay(alignment: .topTrailing) {
        if let label {
          Text(label).font(.footnote.weight(.semibold)).foregroundStyle(Theme.title)
            .fixedSize()
            .padding(.horizontal, 10).padding(.vertical, 6)
            .background(Theme.surface, in: Capsule())
            .shadow(radius: 2)
            .offset(x: -36, y: min(max(0, y - 14), geo.size.height - 28))
            .allowsHitTesting(false)
        }
      }
      .gesture(
        DragGesture(minimumDistance: 0)
          .onChanged { drag in
            y = drag.location.y
            let fraction = min(max(0, drag.location.y / max(1, geo.size.height)), 1)
            let position = min(Int(fraction * CGFloat(total)), total - 1)
            let index = Self.day(at: position, in: days)
            guard index != lastDay else { return }
            lastDay = index
            label = days[index].isUndated ? "No date" : TimelineDates.month(days[index].month)
            go(days[index].range.lowerBound)
          }
          .onEnded { _ in label = nil; lastDay = -1 }
      )
    }
    .accessibilityHidden(true)
  }

  /// The day holding a position (days are in position order).
  static func day(at position: Int, in days: [DayRange]) -> Int {
    var lo = 0, hi = days.count - 1
    while lo < hi {
      let mid = (lo + hi + 1) / 2
      if days[mid].range.lowerBound <= position { lo = mid } else { hi = mid - 1 }
    }
    return lo
  }
}

/// Day keys (yyyymmdd) as words. A key is the camera's own calendar day: formatted as that date,
/// never moved by the phone's time zone.
enum TimelineDates {
  private static let utc: Calendar = {
    var c = Calendar(identifier: .gregorian)
    c.timeZone = TimeZone(identifier: "UTC")!
    return c
  }()

  private static func date(_ key: Int) -> Date? {
    utc.date(from: DateComponents(year: key / 10000, month: max(1, key / 100 % 100), day: max(1, key % 100), hour: 12))
  }

  private static func format(_ key: Int, _ style: Date.FormatStyle) -> String {
    guard key != 0, let d = date(key) else { return "No date" }
    var s = style
    s.timeZone = utc.timeZone
    return d.formatted(s)
  }

  static func day(_ key: Int) -> String {
    format(key, .dateTime.weekday(.abbreviated).day().month(.abbreviated).year())
  }

  static func short(_ key: Int) -> String { format(key, .dateTime.day().month(.abbreviated)) }

  static func month(_ month: Int) -> String {
    month == 0 ? "No date" : format(month * 100 + 1, .dateTime.month(.wide).year())
  }

  static func year(_ year: Int) -> String { year == 0 ? "No date" : String(year) }

  /// Today on the phone's own calendar.
  static func today(_ now: Date = Date()) -> Int {
    let c = Calendar.current.dateComponents([.year, .month, .day], from: now)
    return (c.year ?? 0) * 10000 + (c.month ?? 0) * 100 + (c.day ?? 0)
  }
}
