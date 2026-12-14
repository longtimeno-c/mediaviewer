// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Timeline (#814, #815; docs/design/17 "Timeline"): the index's photos and clips by the
// day they were taken, years → months → days, each with its count and a picture that stands
// for it, and above the years the library's memories: On this day and trips. A floating
// panel over the viewer like Search (SearchPanel.swift), never modal.
//
// Keyboard-complete: arrows move, Return goes in (a year to its months, a month to its days)
// and on a day opens the viewer on that day's first item, its whole month listed so the
// arrows carry on; ⌘Return opens the selected year or month as it is; Esc or Backspace goes
// back up, and Esc at the top closes. The pack answers on a worker (timeline_json is
// [worker-thread]); tiles load as they come on screen, through ThumbGate, decoded off the
// main thread (ImageLoad), so a library of 20,000 items opens as fast as its counts.
import AppKit
import CAiApi
import SwiftUI

/// One cell of the grid: a year, month or day, a memory, or No date.
struct TimelineCell: Identifiable, Equatable {
  enum Kind: Equatable { case year, month, day, undated, onThisDay, trip }
  let kind: Kind
  let key: Int32         // yyyy, yyyymm, yyyymmdd; 0 for No date; a memory's first day
  let last: Int32        // a trip's last day (else = key)
  let count: Int
  let cover: Int64
  let title: String
  let subtitle: String
  var id: String { "\(kind)-\(key)-\(last)" }
}

@MainActor
final class TimelineModel: ObservableObject {
  enum Level: Equatable { case top, year(Int32), month(Int32) }

  @Published private(set) var level: Level = .top
  @Published private(set) var cells: [TimelineCell] = []
  @Published private(set) var memories = 0  // the first `memories` cells at the top are memories
  @Published var selected = 0
  @Published private(set) var loading = true
  @Published private(set) var note = ""
  @Published private(set) var total = 0

  private let table: AITable
  weak var chrome: MVAIChrome?
  /// [day, count, cover], newest first, as timeline_json answers.
  private var days: [(key: Int32, count: Int, cover: Int64)] = []
  private var undated = (count: 0, cover: Int64(0))
  private var moments: [TimelineCell] = []
  private var places = true
  private var loadSeq = 0
  private var selectionAt: [String: Int] = [:]  // where each level was left
  private var slots: [Int64: ImageSlot] = [:]

  /// Photos and clips (MV_AI_KIND_PHOTOS | MV_AI_KIND_VIDEOS), in every indexed folder
  /// (MV_AI_SCOPE_ALL): the library's timeline, not the open folder's.
  nonisolated static let kinds: UInt32 = 1 | 2
  nonisolated static let scope: UInt32 = 2

  init(table: AITable) { self.table = table }

  var hasTimeline: Bool { table.a.timeline_json != nil }

  // MARK: loading

  /// Reads the counts and the memories again (on every show: indexing goes on meanwhile).
  func reload() {
    loadSeq += 1
    let seq = loadSeq
    loading = true
    let t = table
    let today = Self.todayKey()
    Task.detached(priority: .userInitiated) {
      let kinds = TimelineModel.kinds
      let scope = TimelineModel.scope
      let counts = t.json { t.a.timeline_json?(t.ctx, "", scope, kinds, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      let memories = t.json { t.a.moments_json?(t.ctx, today, "", scope, kinds, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      await MainActor.run { [weak self] in
        guard let self, self.loadSeq == seq else { return }
        self.apply(counts: counts, memories: memories)
      }
    }
  }

  private func apply(counts: String?, memories json: String?) {
    loading = false
    guard let counts, let root = parseJSON(counts) as? [String: Any] else {
      note = "The timeline could not be read. Is Local search still indexing?"
      cells = []
      return
    }
    note = ""
    total = Int(int64(root["total"]))
    let u = root["undated"] as? [String: Any] ?? [:]
    undated = (Int(int64(u["count"])), int64(u["cover"]))
    days = (root["days"] as? [[Any]] ?? []).compactMap { row in
      guard row.count >= 3 else { return nil }
      return (Int32(truncatingIfNeeded: int64(row[0])), Int(int64(row[1])), int64(row[2]))
    }
    moments = []
    if let json, let m = parseJSON(json) as? [String: Any] {
      places = m["places"] as? Bool ?? false
      for o in m["on_this_day"] as? [[String: Any]] ?? [] {
        let day = Int32(truncatingIfNeeded: int64(o["day"]))
        let years = Int(Self.todayKey() / 10000) - Int(day / 10000)
        moments.append(TimelineCell(kind: .onThisDay, key: day, last: day, count: Int(int64(o["count"])),
                                    cover: int64(o["cover"]),
                                    title: years == 1 ? "A year ago today" : "\(years) years ago today",
                                    subtitle: Self.dayTitle(day)))
      }
      for o in m["trips"] as? [[String: Any]] ?? [] {
        let first = Int32(truncatingIfNeeded: int64(o["first"])), last = Int32(truncatingIfNeeded: int64(o["last"]))
        let name = o["name"] as? String ?? ""
        let dates = Self.rangeTitle(first, last)
        moments.append(TimelineCell(kind: .trip, key: first, last: last, count: Int(int64(o["count"])),
                                    cover: int64(o["cover"]), title: name.isEmpty ? "Trip" : name,
                                    subtitle: dates))
      }
    }
    rebuild(keepSelection: true)
  }

  private func rebuild(keepSelection: Bool) {
    var out: [TimelineCell] = []
    memories = 0
    switch level {
    case .top:
      out = moments
      memories = moments.count
      var years: [(Int32, Int, Int64, Int)] = []  // year, count, cover, busiest day
      for d in days {
        let y = d.key / 10000
        if let i = years.indices.last, years[i].0 == y {
          years[i].1 += d.count
          if d.count > years[i].3 { years[i].2 = d.cover; years[i].3 = d.count }
        } else {
          years.append((y, d.count, d.cover, d.count))
        }
      }
      out += years.map { TimelineCell(kind: .year, key: $0.0, last: $0.0, count: $0.1, cover: $0.2,
                                      title: String($0.0), subtitle: Self.items($0.1)) }
      if undated.count > 0 {
        out.append(TimelineCell(kind: .undated, key: 0, last: 0, count: undated.count, cover: undated.cover,
                                title: "No date", subtitle: Self.items(undated.count)))
      }
    case .year(let y):
      var months: [(Int32, Int, Int64, Int)] = []
      for d in days where d.key / 10000 == y {
        let m = d.key / 100
        if let i = months.indices.last, months[i].0 == m {
          months[i].1 += d.count
          if d.count > months[i].3 { months[i].2 = d.cover; months[i].3 = d.count }
        } else {
          months.append((m, d.count, d.cover, d.count))
        }
      }
      out = months.map { TimelineCell(kind: .month, key: $0.0, last: $0.0, count: $0.1, cover: $0.2,
                                       title: Self.monthName($0.0), subtitle: Self.items($0.1)) }
    case .month(let m):
      out = days.filter { $0.key / 100 == m }.map {
        TimelineCell(kind: .day, key: $0.key, last: $0.key, count: $0.count, cover: $0.cover,
                     title: Self.dayTitle($0.key), subtitle: Self.items($0.count))
      }
    }
    cells = out
    let saved = selectionAt[levelKey] ?? 0
    selected = keepSelection ? min(max(selected, 0), max(out.count - 1, 0)) : min(saved, max(out.count - 1, 0))
  }

  private var levelKey: String {
    switch level {
    case .top: return "top"
    case .year(let y): return "y\(y)"
    case .month(let m): return "m\(m)"
    }
  }

  var heading: String {
    switch level {
    case .top: return "Timeline"
    case .year(let y): return String(y)
    case .month(let m): return Self.monthName(m) + " " + String(m / 100)
    }
  }

  var backTitle: String? {
    switch level {
    case .top: return nil
    case .year: return "Timeline"
    case .month(let m): return String(m / 100)
    }
  }

  // MARK: moving

  /// Return: in, or open. False when there is nothing to do.
  func activate(_ index: Int? = nil) -> Bool {
    let i = index ?? selected
    guard cells.indices.contains(i) else { return false }
    selected = i
    let c = cells[i]
    switch c.kind {
    case .year:
      go(.year(c.key))
      return true
    case .month:
      go(.month(c.key))
      return true
    case .day:
      // The whole month, the viewer on this day's first item: the arrows carry on past it.
      let month = c.key / 100
      let newer = days.filter { $0.key / 100 == month && $0.key > c.key }.reduce(0) { $0 + $1.count }
      open(ranges: Self.monthRange(month), title: Self.monthName(month) + " " + String(month / 100), select: newer)
      return true
    case .undated:
      open(ranges: "none", title: "No date", select: 0)
      return true
    case .onThisDay:
      open(ranges: String(c.key), title: c.title, select: 0)
      return true
    case .trip:
      open(ranges: "\(c.key)-\(c.last)", title: c.title == "Trip" ? c.subtitle : c.title, select: 0)
      return true
    }
  }

  /// ⌘Return: the selected year or month as it is, from its first item.
  func openSelectedWhole() -> Bool {
    guard cells.indices.contains(selected) else { return false }
    let c = cells[selected]
    switch c.kind {
    case .year: open(ranges: "\(c.key)0101-\(c.key)1231", title: c.title, select: 0)
    case .month: open(ranges: Self.monthRange(c.key), title: c.title + " " + String(c.key / 100), select: 0)
    default: return activate()
    }
    return true
  }

  /// Esc / Backspace: up a level. False at the top (the panel closes).
  func up() -> Bool {
    switch level {
    case .top: return false
    case .year(let y):
      go(.top)
      if let i = cells.firstIndex(where: { $0.kind == .year && $0.key == y }) { selected = i }
    case .month(let m):
      go(.year(m / 100))
      if let i = cells.firstIndex(where: { $0.kind == .month && $0.key == m }) { selected = i }
    }
    return true
  }

  private func go(_ to: Level) {
    selectionAt[levelKey] = selected
    level = to
    rebuild(keepSelection: false)
  }

  func move(by delta: Int) {
    guard !cells.isEmpty else { return }
    selected = min(max(selected + delta, 0), cells.count - 1)
  }

  /// Up (-1) or Down (1) a row. Memories and the tiles below are two grids, each starting its own
  /// rows: crossing between them keeps the column.
  func moveRow(_ dir: Int, columns: Int) {
    guard !cells.isEmpty else { return }
    selected = TimelineModel.row(from: selected, dir: dir, columns: max(columns, 1), split: memories, count: cells.count)
  }

  static func row(from sel: Int, dir: Int, columns cols: Int, split: Int, count: Int) -> Int {
    let (start, end) = sel < split ? (0, split) : (split, count)
    let local = sel - start, col = local % cols
    let target = local + dir * cols
    if target >= 0 && target < end - start { return start + target }
    let lastRow = (end - start - 1) / cols
    if dir > 0 && local / cols < lastRow { return end - 1 }  // a shorter last row below
    if dir > 0 && end < count { return end + min(col, count - end - 1) }  // into the tiles below
    if dir < 0 && start > 0 {  // into the memories' last row
      let rowStart = ((start - 1) / cols) * cols
      return min(rowStart + col, start - 1)
    }
    return sel
  }

  private func open(ranges: String, title: String, select: Int) {
    let t = table
    Task.detached(priority: .userInitiated) {
      let kinds = TimelineModel.kinds
      let json = t.json {
        t.a.timeline_items_json?(t.ctx, ranges, "", TimelineModel.scope, kinds, $0, $1, $2)
          ?? MV_ERR_INVALID_ARG
      }
      let paths = (json.flatMap { parseJSON($0) as? [String: Any] }?["paths"] as? [String]) ?? []
      await MainActor.run { [weak self] in
        guard let self, !paths.isEmpty else { return }
        let request: NSDictionary = [
          "title": title,
          "paths": paths,
          "moments": paths.map { _ in NSNumber(value: -1) },
          "select": NSNumber(value: min(max(select, 0), paths.count - 1)),
          "gallery": NSNumber(value: false),
        ]
        _ = self.chrome?.hostOpenTimelineList(request)
      }
    }
  }

  // MARK: tiles

  func slot(_ asset: Int64) -> ImageSlot {
    if let s = slots[asset] { return s }
    let s = ImageSlot()
    slots[asset] = s
    return s
  }

  func requestThumb(_ asset: Int64) {
    guard asset != 0 else { return }
    let s = slot(asset)
    s.onScreen = true
    guard !s.requested else { return }
    let key = "asset|\(asset)"
    if let hit = ImageCache.shared.get(key) {
      s.image = hit
      s.requested = true
      return
    }
    s.requested = true
    let t = table
    s.task = Task.detached(priority: .utility) {
      await ThumbGate.shared.acquire()
      defer { Task { await ThumbGate.shared.release() } }
      if Task.isCancelled { return }
      guard let path = t.path({ t.a.asset_thumb?(t.ctx, asset, $0, $1) ?? MV_ERR_INVALID_ARG }),
            let image = ImageLoad.decode(path: path, maxPixel: 384) else { return }
      ImageCache.shared.put(key, image)
      await MainActor.run { s.image = image }
    }
  }

  func tileGone(_ asset: Int64) {
    guard let s = slots[asset] else { return }
    s.onScreen = false
    if s.image == nil {
      s.task?.cancel()
      s.task = nil
      s.requested = false
    }
  }

  // MARK: words

  static func items(_ n: Int) -> String { n == 1 ? "1 item" : "\(n.formatted()) items" }

  private static let utc: Calendar = {
    var c = Calendar(identifier: .gregorian)
    c.timeZone = TimeZone(identifier: "UTC")!
    return c
  }()

  static func date(_ key: Int32) -> Date? {
    var dc = DateComponents()
    dc.year = Int(key / 10000)
    dc.month = Int(key / 100 % 100)
    dc.day = Int(key % 100)
    return utc.date(from: dc)
  }

  /// The capture day's own calendar: the key is shown as it is, never moved by a time zone.
  static func dayTitle(_ key: Int32) -> String {
    guard let d = date(key) else { return String(key) }
    return d.formatted(Date.FormatStyle(date: .complete, time: .omitted, timeZone: utc.timeZone))
  }

  static func monthName(_ yyyymm: Int32) -> String {
    guard let d = date(yyyymm * 100 + 1) else { return String(yyyymm) }
    return d.formatted(Date.FormatStyle(timeZone: utc.timeZone).month(.wide))
  }

  static func rangeTitle(_ first: Int32, _ last: Int32) -> String {
    guard let a = date(first), let b = date(last) else { return "" }
    if first == last { return dayTitle(first) }
    let style = Date.IntervalFormatStyle(date: .abbreviated, time: .omitted, timeZone: utc.timeZone)
    return (a..<b).formatted(style)
  }

  static func monthRange(_ yyyymm: Int32) -> String {
    let y = Int(yyyymm / 100), m = Int(yyyymm % 100)
    var dc = DateComponents()
    dc.year = y
    dc.month = m
    let n = utc.date(from: dc).flatMap { utc.range(of: .day, in: .month, for: $0)?.count } ?? 31
    return "\(yyyymm)01-\(yyyymm)\(String(format: "%02d", n))"
  }

  /// Today on this Mac's calendar, as On this day means it.
  static func todayKey() -> Int32 {
    let c = Calendar.current.dateComponents([.year, .month, .day], from: Date())
    return Int32((c.year ?? 1970) * 10000 + (c.month ?? 1) * 100 + (c.day ?? 1))
  }
}

// MARK: - the panel

@MainActor
final class TimelinePanelController: NSObject {
  let model: TimelineModel
  let state = PanelState()
  private let panel: SearchPanel
  private weak var parentWindow: NSWindow?
  private var keyMonitor: Any?
  private var parentKeyObserver: NSObjectProtocol?
  private var hideSeq = 0
  /// The grid's columns as laid out: Up and Down move by a row.
  var columns = 5

  init(model: TimelineModel) {
    self.model = model
    panel = SearchPanel(contentRect: NSRect(x: 0, y: 0, width: 860, height: 620),
                        styleMask: [.borderless, .fullSizeContentView], backing: .buffered, defer: true)
    super.init()
    panel.isOpaque = false
    panel.backgroundColor = .clear
    panel.hasShadow = false
    panel.isReleasedWhenClosed = false
    panel.hidesOnDeactivate = true
    panel.collectionBehavior = [.fullScreenAuxiliary, .moveToActiveSpace]
    panel.animationBehavior = .none
    panel.setAccessibilityTitle("Timeline")
    let root = TimelineRootView(model: model, panel: state, controller: self, close: { [weak self] in self?.hide() })
    let hosting = NSHostingView(rootView: AIThemeRoot { root })
    hosting.sizingOptions = []
    panel.contentView = hosting
    keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
      let window = event.windowNumber, code = event.keyCode, flags = event.modifierFlags
      let taken = MainActor.assumeIsolated { self?.key(window: window, code: code, flags: flags) ?? false }
      return taken ? nil : event
    }
  }

  /// The grid's keys, through a monitor so they work whatever SwiftUI has focused.
  private func key(window: Int, code: UInt16, flags: NSEvent.ModifierFlags) -> Bool {
    guard window == panel.windowNumber, state.shown else { return false }
    let mods = flags.intersection([.command, .option, .control, .shift])
    switch code {
    case 53, 51:  // Esc, Backspace
      guard mods.isEmpty else { return false }
      if !model.up() && code == 53 { hide() }
      return true
    case 36, 76:  // Return, keypad Enter
      if mods == .command { return model.openSelectedWhole() }
      return mods.isEmpty && model.activate()
    case 123: model.move(by: -1)  // Left
    case 124: model.move(by: 1)   // Right
    case 125: model.moveRow(1, columns: columns)   // Down
    case 126: model.moveRow(-1, columns: columns)  // Up
    case 115: model.selected = 0  // Home
    case 119: model.selected = max(model.cells.count - 1, 0)  // End
    default: return false
    }
    state.focusSeq += 1  // scroll to the selection
    return true
  }

  func show(over parent: NSWindow?) {
    hideSeq += 1
    let wanted = CGSize(width: 820 + 2 * SearchPanelController.margin, height: 580 + 2 * SearchPanelController.margin)
    if let parent {
      let f = parent.frame
      let w = min(wanted.width, max(420, f.width - 24)), h = min(wanted.height, max(320, f.height - 40))
      panel.setFrame(NSRect(x: f.midX - w / 2, y: f.midY - h / 2, width: w, height: h), display: false)
      if panel.parent !== parent {
        panel.parent?.removeChildWindow(panel)
        parent.addChildWindow(panel, ordered: .above)
      }
      if parentWindow !== parent || parentKeyObserver == nil {
        if let parentKeyObserver { NotificationCenter.default.removeObserver(parentKeyObserver) }
        parentKeyObserver = NotificationCenter.default.addObserver(
          forName: NSWindow.didBecomeKeyNotification, object: parent, queue: .main) { [weak self] _ in
            MainActor.assumeIsolated {
              guard let self, self.state.shown, self.panel.isVisible else { return }
              self.hide()
            }
          }
      }
      parentWindow = parent
    } else {
      panel.center()
    }
    let wasShown = state.shown && panel.isVisible
    panel.makeKeyAndOrderFront(nil)
    if !wasShown {
      withAnimation(.spring(response: 0.32, dampingFraction: 0.86)) { state.shown = true }
      model.reload()
    }
  }

  func hide() {
    guard state.shown else { return }
    withAnimation(.easeOut(duration: 0.14)) { state.shown = false }
    hideSeq += 1
    let seq = hideSeq
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { [weak self] in
      MainActor.assumeIsolated {
        guard let self, self.hideSeq == seq, !self.state.shown else { return }
        self.parentWindow?.removeChildWindow(self.panel)
        self.panel.orderOut(nil)
        self.parentWindow?.makeKeyAndOrderFront(nil)
      }
    }
  }

  func close() {
    hideSeq += 1
    state.shown = false
    parentWindow?.removeChildWindow(panel)
    panel.orderOut(nil)
    if let keyMonitor { NSEvent.removeMonitor(keyMonitor) }
    keyMonitor = nil
    if let parentKeyObserver { NotificationCenter.default.removeObserver(parentKeyObserver) }
    parentKeyObserver = nil
  }
}

struct TimelineRootView: View {
  @ObservedObject var model: TimelineModel
  @ObservedObject var panel: PanelState
  let controller: TimelinePanelController
  let close: () -> Void
  @Environment(\.accessibilityReduceMotion) private var reduceMotion

  private let tile: CGFloat = 148
  private let spacing: CGFloat = 12

  var body: some View {
    VStack(spacing: 0) {
      header
      Rectangle().fill(AITheme.hairline).frame(height: 1)
      content.frame(maxWidth: .infinity, maxHeight: .infinity)
      Rectangle().fill(AITheme.hairline).frame(height: 1)
      footer
    }
    .background(VisualEffect())
    .clipShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
    .overlay(RoundedRectangle(cornerRadius: 12, style: .continuous).stroke(AITheme.hairline, lineWidth: 1))
    .shadow(color: .black.opacity(0.28), radius: 22, y: 10)
    .scaleEffect(panel.shown || reduceMotion ? 1 : 0.96)
    .opacity(panel.shown ? 1 : 0)
    .padding(SearchPanelController.margin)
  }

  private var header: some View {
    HStack(spacing: 10) {
      if let back = model.backTitle {
        Button { _ = model.up() } label: {
          Label(back, systemImage: "chevron.left").font(AITheme.font(13))
        }
        .buttonStyle(.plain)
        .foregroundStyle(AITheme.body)
        .accessibilityHint("Backspace")
      } else {
        Image(systemName: "calendar").font(.system(size: 18, weight: .medium)).foregroundStyle(AITheme.body)
      }
      Text(model.heading).font(AITheme.font(20)).fontWeight(.semibold).foregroundStyle(AITheme.title)
      Spacer()
      if model.total > 0 {
        Text(TimelineModel.items(model.total)).font(AITheme.font(12)).foregroundStyle(AITheme.body)
      }
    }
    .padding(.horizontal, 18).padding(.vertical, 14)
  }

  @ViewBuilder private var content: some View {
    if model.loading && model.cells.isEmpty {
      Text("Reading the timeline…").font(AITheme.font(13)).foregroundStyle(AITheme.body)
    } else if !model.note.isEmpty {
      Text(model.note).font(AITheme.font(13)).foregroundStyle(AITheme.body).padding()
    } else if model.cells.isEmpty {
      Text("Nothing indexed has a date yet. Index a folder in Settings → Local search.")
        .font(AITheme.font(13)).foregroundStyle(AITheme.body).padding()
    } else {
      GeometryReader { geo in
        let cols = max(1, Int((geo.size.width - 32 + spacing) / (tile + spacing)))
        ScrollViewReader { proxy in
          ScrollView {
            LazyVStack(alignment: .leading, spacing: 14) {
              if model.memories > 0 {
                section("Memories", range: 0..<model.memories, columns: cols)
              }
              section(model.memories > 0 ? "Years" : nil, range: model.memories..<model.cells.count, columns: cols)
            }
            .padding(16)
          }
          .onChange(of: panel.focusSeq) { _, _ in
            if model.cells.indices.contains(model.selected) {
              withAnimation(.easeOut(duration: 0.12)) { proxy.scrollTo(model.cells[model.selected].id) }
            }
          }
          .onAppear { controller.columns = cols }
          .onChange(of: cols) { _, c in controller.columns = c }
        }
      }
    }
  }

  @ViewBuilder private func section(_ title: String?, range: Range<Int>, columns: Int) -> some View {
    if let title, !range.isEmpty, model.level == .top {
      Text(title).font(AITheme.font(12)).fontWeight(.semibold).foregroundStyle(AITheme.body)
    }
    LazyVGrid(columns: Array(repeating: GridItem(.fixed(tile), spacing: spacing), count: columns),
              alignment: .leading, spacing: spacing) {
      ForEach(range, id: \.self) { i in
        let c = model.cells[i]
        TimelineTile(cell: c, slot: model.slot(c.cover), selected: i == model.selected, size: tile)
          .id(c.id)
          .onAppear { model.requestThumb(c.cover) }
          .onDisappear { model.tileGone(c.cover) }
          .onTapGesture(count: 2) { _ = model.activate(i) }
          .onTapGesture { model.selected = i }
      }
    }
  }

  private var footer: some View {
    HStack(spacing: 14) {
      Text("Return opens · ⌘Return opens all · Esc goes back")
        .font(AITheme.font(11)).foregroundStyle(AITheme.body)
      Spacer()
      Button("Close", action: close).buttonStyle(.plain).foregroundStyle(AITheme.body)
    }
    .padding(.horizontal, 18).padding(.vertical, 10)
  }
}

private struct TimelineTile: View {
  let cell: TimelineCell
  @ObservedObject var slot: ImageSlot
  let selected: Bool
  let size: CGFloat

  var body: some View {
    VStack(alignment: .leading, spacing: 6) {
      ZStack {
        RoundedRectangle(cornerRadius: 8, style: .continuous).fill(AITheme.hairline)
        if let image = slot.image {
          Image(decorative: image, scale: 2).resizable().aspectRatio(contentMode: .fill)
            .frame(width: size, height: size * 0.75).clipped()
        } else if cell.kind == .undated {
          Image(systemName: "calendar.badge.exclamationmark").font(.system(size: 26)).foregroundStyle(AITheme.body)
        }
        if cell.kind == .trip || cell.kind == .onThisDay {
          VStack {
            Spacer()
            HStack {
              Image(systemName: cell.kind == .trip ? "airplane" : "clock.arrow.circlepath")
                .font(.system(size: 11, weight: .semibold))
                .padding(5).background(Circle().fill(.black.opacity(0.45))).foregroundStyle(.white)
              Spacer()
            }
          }.padding(6)
        }
      }
      .frame(width: size, height: size * 0.75)
      .clipShape(RoundedRectangle(cornerRadius: 8, style: .continuous))
      .overlay(RoundedRectangle(cornerRadius: 8, style: .continuous)
        .stroke(selected ? AITheme.accent : .clear, lineWidth: 3))
      Text(cell.title).font(AITheme.font(13)).fontWeight(.semibold).foregroundStyle(AITheme.title).lineLimit(1)
      Text(cell.subtitle + (cell.kind == .trip || cell.kind == .onThisDay ? " · " + TimelineModel.items(cell.count) : ""))
        .font(AITheme.font(11)).foregroundStyle(AITheme.body).lineLimit(2)
    }
    .frame(width: size, alignment: .leading)
    .contentShape(Rectangle())
    .accessibilityElement(children: .combine)
    .accessibilityAddTraits(selected ? [.isSelected, .isButton] : .isButton)
  }
}

private struct VisualEffect: NSViewRepresentable {
  func makeNSView(context: Context) -> NSVisualEffectView {
    let v = NSVisualEffectView()
    v.material = .popover
    v.blendingMode = .behindWindow
    v.state = .active
    return v
  }
  func updateNSView(_ nsView: NSVisualEffectView, context: Context) {}
}
