// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #813 (docs/design/06 "Geotagging from a GPX track"): File > Geotag from GPX
// Track… (Cmd+Shift+G). Pick a .gpx track log; the marked files (or the
// folder's) are matched to it by capture time and previewed -- how many are
// matched, unmatched and already located, with the place of each group -- and
// one Write puts the coordinates in through the metadata writer. Undo takes the
// write back. Every call goes through mv_chrome_geotag_* to the core's session
// (src/abi/geotag_session.h), which blocks: always off the main actor.
//
// Keyboard: Cmd+O chooses the track, Tab walks the fields, Return writes (the
// default button), Cmd+Z undoes a write, Esc closes.
import AppKit
import MVChromeBridge
import SwiftUI
import UniformTypeIdentifiers

extension MVChromeHost {
  /// main_mac.mm's openGeotag: the sheet over `window` for `files` ("24 marked").
  @MainActor @objc(presentGeotagWithFiles:scope:in:)
  public static func presentGeotag(files: [String], scope: String, in window: NSWindow?) {
    guard let window else { return }
    let panel = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 640, height: 560),
                         styleMask: [.titled, .resizable], backing: .buffered, defer: true)
    panel.title = "Geotag from GPX Track"
    let close = { [weak window, weak panel] in
      guard let panel else { return }
      window?.endSheet(panel)
    }
    let root = ThemedRoot(content: GeotagSheet(files: files, scope: scope, done: close))
    panel.contentViewController = NSHostingController(rootView: root)
    window.beginSheet(panel)
  }
}

/// One file's line in the preview.
struct GeotagFile: Identifiable {
  let id: Int
  let name: String
  let state: String
  let when: String
  let zone: String
  let place: String
  let at: String
  let gap: Int

  var words: String {
    switch state {
    case "matched": return place.isEmpty ? at : "\(place)  \(at)"
    case "replace": return "replaces its position: \(place.isEmpty ? at : place)"
    case "located": return "already located (skipped)"
    case "no_time": return "no capture time"
    case "outside": return "outside the track"
    case "gap": return "in a gap in the track (\(GeotagFile.minutes(gap)) from a fix)"
    default: return "cannot be read"
    }
  }

  static func minutes(_ seconds: Int) -> String {
    seconds < 90 ? "\(seconds) s" : seconds < 5400 ? "\(seconds / 60) min" : "\(seconds / 3600) h"
  }
}

struct GeotagGroup: Identifiable {
  let id: Int
  let place: String
  let count: Int
  let from: String
  let to: String
}

/// The core's JSON answers, parsed once off the main actor.
struct GeotagAnswer: @unchecked Sendable {
  let doc: [String: Any]
  var error: String { doc["error"] as? String ?? "No answer" }
  func int(_ key: String) -> Int { (doc[key] as? NSNumber)?.intValue ?? 0 }
  func str(_ key: String) -> String { doc[key] as? String ?? "" }
  func bool(_ key: String) -> Bool { doc[key] as? Bool ?? false }

  static func run(_ op: Int32, _ request: [String: Any]) async -> GeotagAnswer {
    let text: String = {
      guard let data = try? JSONSerialization.data(withJSONObject: request) else { return "{}" }
      return String(data: data, encoding: .utf8) ?? "{}"
    }()
    return await Task.detached(priority: .userInitiated) { () -> GeotagAnswer in
      let n = text.withCString { mv_chrome_geotag_run(op, $0) }
      guard n >= 0 else { return GeotagAnswer(doc: [:]) }
      var buf = [CChar](repeating: 0, count: Int(n) + 1)
      let got = buf.withUnsafeMutableBufferPointer { mv_chrome_geotag_answer($0.baseAddress, Int32($0.count)) }
      guard got >= 0 else { return GeotagAnswer(doc: [:]) }
      let doc = (try? JSONSerialization.jsonObject(with: Data(String(cString: buf).utf8))) as? [String: Any] ?? [:]
      return GeotagAnswer(doc: doc)
    }.value
  }
}

@MainActor
final class GeotagModel: ObservableObject {
  let files: [String]
  @Published var gpx = ""
  @Published var offset = ""
  /// Minutes east of UTC for stamps that state no zone; nil: this Mac's at the track's start.
  @Published var zone: Int?
  @Published var gapMinutes = 5
  @Published var overwrite = false

  @Published var busy = false
  @Published var progress = ""
  @Published var message = ""
  @Published var preview: GeotagAnswer?
  @Published var rows: [GeotagFile] = []
  @Published var groups: [GeotagGroup] = []
  @Published var result = ""
  @Published var canUndo = false

  private var generation = 0
  private var ticker: Timer?

  /// A write or an undo is running: nothing may restart the preview, whose cancel would stop it.
  @Published var writing = false

  init(files: [String]) {
    self.files = files
    canUndo = mv_chrome_geotag_can_undo()  // a write from an earlier sheet
  }

  var request: [String: Any] {
    var r: [String: Any] = ["gpx": gpx, "files": files, "offset": offset, "max_gap_s": gapMinutes * 60,
                            "overwrite": overwrite]
    if let zone { r["zone_min"] = zone }
    return r
  }

  var toWrite: Int { preview?.int("matched") ?? 0 }

  func chooseTrack() {
    let open = NSOpenPanel()
    open.title = "Choose a GPX Track Log"
    open.prompt = "Choose"
    open.allowsMultipleSelection = false
    open.canChooseDirectories = false
    if let gpxType = UTType(filenameExtension: "gpx") { open.allowedContentTypes = [gpxType, .xml] }
    guard open.runModal() == .OK, let url = open.url else { return }
    gpx = url.path
    refresh()
  }

  /// Previews again after a change; the newest request wins. `keepNotes`: what the last action
  /// said stays up, instead of going with the preview it is about.
  func refresh(keepNotes: Bool = false) {
    guard !gpx.isEmpty, !writing else { return }
    generation += 1
    let mine = generation
    if !keepNotes { result = "" }
    mv_chrome_geotag_cancel()  // a preview still reading is not wanted any more
    busy = true
    startTicker()
    let req = request
    Task {
      let a = await GeotagAnswer.run(0, req)
      guard mine == generation else { return }
      busy = false
      stopTicker()
      if a.error.isEmpty {
        if !keepNotes { message = "" }
        apply(a)
      } else if a.error != "Cancelled" {
        message = a.error
        preview = nil
        rows = []
        groups = []
      }
    }
  }

  private func apply(_ a: GeotagAnswer) {
    preview = a
    let list = a.doc["files"] as? [[String: Any]] ?? []
    rows = list.enumerated().map { i, f in
      let at = f["at"] as? [String: Any] ?? [:]
      let lat = (at["lat"] as? NSNumber)?.doubleValue
      let lon = (at["lon"] as? NSNumber)?.doubleValue
      return GeotagFile(id: i, name: f["name"] as? String ?? "", state: f["state"] as? String ?? "",
                        when: f["when"] as? String ?? "", zone: f["zone"] as? String ?? "",
                        place: f["place"] as? String ?? "",
                        at: lat.map { String(format: "%.5f, %.5f", $0, lon ?? 0) } ?? "",
                        gap: (f["gap_s"] as? NSNumber)?.intValue ?? 0)
    }
    let g = a.doc["groups"] as? [[String: Any]] ?? []
    groups = g.enumerated().map { i, x in
      GeotagGroup(id: i, place: x["place"] as? String ?? "", count: (x["count"] as? NSNumber)?.intValue ?? 0,
                  from: x["from"] as? String ?? "", to: x["to"] as? String ?? "")
    }
    canUndo = a.bool("can_undo")
  }

  func setOffset(fromFile index: Int, place: String) {
    guard !gpx.isEmpty, !writing, files.indices.contains(index) else { return }
    var req = request
    req["file"] = files[index]
    req["point"] = place
    busy = true
    Task {
      let a = await GeotagAnswer.run(1, req)
      busy = false
      if a.error.isEmpty {
        offset = a.str("offset")
        message = "\(a.str("name")): the track passed \(a.int("distance_m")) m from there at \(a.str("track_utc")) UTC; its clock said \(a.str("photo_utc")) UTC (\(a.str("zone")))."
        refresh(keepNotes: true)
      } else {
        message = a.error
      }
    }
  }

  func write() {
    guard toWrite > 0, !busy else { return }
    busy = true
    writing = true
    startTicker()
    let req = request
    Task {
      let a = await GeotagAnswer.run(2, req)
      busy = false
      writing = false
      stopTicker()
      let failed = a.doc["failed"] as? [[String: Any]] ?? []
      if !a.error.isEmpty && a.int("written") == 0 {
        message = a.error
      } else {
        result = "Wrote the location of \(a.int("written")) file\(a.int("written") == 1 ? "" : "s")."
        message = failed.isEmpty ? (a.error.isEmpty ? "" : a.error)
          : "\(failed.count) not written: " + failed.prefix(3).map { "\($0["name"] as? String ?? "") (\($0["why"] as? String ?? ""))" }.joined(separator: "; ")
        canUndo = a.bool("can_undo")
      }
      refresh(keepNotes: true)
    }
  }

  func undo() {
    guard canUndo, !busy else { return }
    busy = true
    writing = true
    Task {
      let a = await GeotagAnswer.run(3, [:])
      busy = false
      writing = false
      canUndo = false
      let failed = a.doc["failed"] as? [[String: Any]] ?? []
      result = a.error.isEmpty ? "Undone: \(a.int("undone")) file\(a.int("undone") == 1 ? "" : "s") back as they were." : ""
      message = a.error.isEmpty ? (failed.isEmpty ? "" : "\(failed.count) could not be undone: \(failed.first?["why"] as? String ?? "")") : a.error
      refresh(keepNotes: true)
    }
  }

  func close() {
    mv_chrome_geotag_cancel()
    stopTicker()
  }

  private func startTicker() {
    stopTicker()
    ticker = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in
      var done: Int32 = 0, total: Int32 = 0
      mv_chrome_geotag_progress(&done, &total)
      Task { @MainActor in self?.progress = total > 0 ? "\(done) of \(total)" : "" }
    }
  }

  private func stopTicker() {
    ticker?.invalidate()
    ticker = nil
    progress = ""
  }
}

struct GeotagSheet: View {
  @StateObject private var model: GeotagModel
  @State private var fromPhoto = false
  @State private var photoIndex = 0
  @State private var photoPlace = ""
  @State private var showFiles = false
  let scope: String
  let done: () -> Void

  init(files: [String], scope: String, done: @escaping () -> Void) {
    _model = StateObject(wrappedValue: GeotagModel(files: files))
    self.scope = scope
    self.done = done
  }

  /// Zones a camera may have been set to, in quarter hours from UTC-12 to UTC+14.
  private static let zones: [Int] = stride(from: -12 * 60, through: 14 * 60, by: 15).filter { $0 % 60 == 0 || $0 % 30 == 0 || [345, 525, 765, -585].contains($0) }

  private static func zoneName(_ m: Int) -> String {
    if m == 0 { return "UTC" }
    let a = abs(m)
    return String(format: "UTC%@%02d:%02d", m < 0 ? "-" : "+", a / 60, a % 60)
  }

  var body: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(12)) {
      HStack {
        Text("Geotag from GPX Track").font(MVTheme.font(20)).foregroundStyle(MVTheme.title)
        Text(scope).font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
        Spacer()
        if model.busy {
          ProgressView().controlSize(.small)
          Text(model.progress).font(MVTheme.font(11)).foregroundStyle(MVTheme.body).monospacedDigit()
        }
      }
      trackRow
      settings.disabled(model.writing)
      Divider()
      previewView
      if !model.message.isEmpty {
        HStack(alignment: .firstTextBaseline, spacing: MVTheme.space(6)) {
          Image(systemName: "exclamationmark.triangle.fill").font(.system(size: 11))
          Text(model.message).font(MVTheme.font(12)).fixedSize(horizontal: false, vertical: true)
        }
        .foregroundStyle(MVTheme.accent)
      }
      HStack {
        if model.canUndo {
          Button("Undo Geotag") { model.undo() }
            .keyboardShortcut("z", modifiers: .command)
            .help("Put the files back as they were before the write")
        }
        Spacer()
        Button(model.result.isEmpty ? "Cancel" : "Done") {
          model.close()
          done()
        }
        .keyboardShortcut(.cancelAction)
        Button(model.toWrite > 0 ? "Write \(model.toWrite) Location\(model.toWrite == 1 ? "" : "s")" : "Write") {
          model.write()
        }
        .keyboardShortcut(.defaultAction)
        .disabled(model.toWrite == 0 || model.busy)
      }
    }
    .padding(MVTheme.space(20))
    .frame(minWidth: 600, minHeight: 480)
  }

  private var trackRow: some View {
    HStack(spacing: MVTheme.space(8)) {
      Text("Track").font(MVTheme.font(12)).foregroundStyle(MVTheme.body).frame(width: 120, alignment: .leading)
      Text(model.gpx.isEmpty ? "No track log chosen" : (model.gpx as NSString).lastPathComponent)
        .font(MVTheme.font(13)).foregroundStyle(MVTheme.title).lineLimit(1).truncationMode(.middle)
        .help(model.gpx)
      Spacer()
      Button("Choose…") { model.chooseTrack() }
        .keyboardShortcut("o", modifiers: .command)
        .disabled(model.writing)
    }
  }

  private var settings: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(8)) {
      HStack(spacing: MVTheme.space(8)) {
        Text("Camera clock offset").font(MVTheme.font(12)).foregroundStyle(MVTheme.body).frame(width: 120, alignment: .leading)
        TextField("+0:00:00", text: $model.offset)
          .textFieldStyle(.roundedBorder).frame(width: 110)
          .onSubmit { model.refresh() }
          .help("Added to the camera's time: +1:30 if its clock was 1 min 30 s slow, -1h if an hour fast")
        Button(fromPhoto ? "Hide" : "Set from a Photo…") { fromPhoto.toggle() }
          .disabled(model.gpx.isEmpty)
        Spacer()
      }
      if fromPhoto { fromPhotoView }
      HStack(spacing: MVTheme.space(8)) {
        Text("Camera time zone").font(MVTheme.font(12)).foregroundStyle(MVTheme.body).frame(width: 120, alignment: .leading)
        Picker("", selection: Binding(get: { model.zone ?? Int.min }, set: { model.zone = $0 == Int.min ? nil : $0; model.refresh() })) {
          Text(defaultZoneLabel).tag(Int.min)
          ForEach(Self.zones, id: \.self) { Text(Self.zoneName($0)).tag($0) }
        }
        .labelsHidden().frame(width: 190)
        Text(zoneNote).font(MVTheme.font(11)).foregroundStyle(MVTheme.body).lineLimit(2)
          .fixedSize(horizontal: false, vertical: true)
          .frame(maxWidth: .infinity, alignment: .leading)
      }
      HStack(spacing: MVTheme.space(8)) {
        Text("Furthest from a fix").font(MVTheme.font(12)).foregroundStyle(MVTheme.body).frame(width: 120, alignment: .leading)
        Picker("", selection: Binding(get: { model.gapMinutes }, set: { model.gapMinutes = $0; model.refresh() })) {
          ForEach([1, 2, 5, 10, 15, 30, 60, 120], id: \.self) { Text("\($0) min").tag($0) }
        }
        .labelsHidden().frame(width: 100)
        Toggle("Replace positions files already have", isOn: Binding(get: { model.overwrite }, set: { model.overwrite = $0; model.refresh() }))
          .font(MVTheme.font(12))
        Spacer()
      }
    }
  }

  private var defaultZoneLabel: String {
    let z = model.preview?.str("zone") ?? ""
    return z.isEmpty ? "This Mac's zone" : "This Mac's (\(z))"
  }

  private var zoneNote: String {
    guard let p = model.preview, let zones = p.doc["zones"] as? [String: Any] else {
      return "For times that state no zone. GPX times are UTC."
    }
    let f = (zones["file"] as? NSNumber)?.intValue ?? 0
    let c = (zones["clip"] as? NSNumber)?.intValue ?? 0
    let a = (zones["assumed"] as? NSNumber)?.intValue ?? 0
    var parts: [String] = []
    if a > 0 { parts.append("\(a) use \(p.str("zone"))") }
    if f > 0 { parts.append("\(f) state their own zone") }
    if c > 0 { parts.append("\(c) clip\(c == 1 ? "" : "s") in UTC") }
    return parts.isEmpty ? "GPX times are UTC." : parts.joined(separator: ", ")
  }

  private var fromPhotoView: some View {
    VStack(alignment: .leading, spacing: MVTheme.space(6)) {
      Text("Pick one photo and say where it was taken; the offset is when the track passed there, less the photo's time.")
        .font(MVTheme.font(11)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      HStack(spacing: MVTheme.space(8)) {
        Picker("Photo", selection: $photoIndex) {
          ForEach(Array(model.files.prefix(2000).enumerated()), id: \.offset) { i, f in
            Text((f as NSString).lastPathComponent).tag(i)
          }
        }
        .frame(width: 220)
        TextField("Where (e.g. 38.7979, -9.3907); blank: its own position", text: $photoPlace)
          .textFieldStyle(.roundedBorder)
          .onSubmit { model.setOffset(fromFile: photoIndex, place: photoPlace) }
        Button("Use") { model.setOffset(fromFile: photoIndex, place: photoPlace) }
          .disabled(model.busy)
      }
    }
    .padding(.leading, 128)
  }

  @ViewBuilder private var previewView: some View {
    if model.gpx.isEmpty {
      Text("Choose the track log your GPS or phone recorded (⌘O). Nothing is written until you press Write.")
        .font(MVTheme.font(12)).foregroundStyle(MVTheme.body).fixedSize(horizontal: false, vertical: true)
      Spacer(minLength: 0)
    } else if let p = model.preview {
      VStack(alignment: .leading, spacing: MVTheme.space(8)) {
        if let t = p.doc["track"] as? [String: Any] {
          let points = (t["points"] as? NSNumber)?.intValue ?? 0
          Text(points == 0 ? "The track log has no timed points."
               : "Track: \(points) points, \(t["start_local"] as? String ?? "") to \(t["end_local"] as? String ?? "") (\(p.str("zone")))")
            .font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
        }
        if !model.result.isEmpty {
          Text(model.result).font(MVTheme.font(14)).foregroundStyle(MVTheme.title)
        }
        HStack(spacing: MVTheme.space(16)) {
          count(p.int("matched"), p.int("replace") > 0 ? "to write (\(p.int("replace")) replaced)" : "to write")
          count(p.int("unmatched"), "unmatched")
          count(p.int("located"), "already located, skipped")
          if p.int("unreadable") > 0 { count(p.int("unreadable"), "unreadable") }
        }
        if !model.groups.isEmpty {
          ScrollView {
            VStack(alignment: .leading, spacing: MVTheme.space(4)) {
              ForEach(model.groups) { g in
                HStack {
                  Text(g.place.isEmpty ? (p.bool("places") ? "No place name" : "Coordinates only (Places add-on not installed)") : g.place)
                    .font(MVTheme.font(13)).foregroundStyle(MVTheme.title).lineLimit(1)
                  Spacer()
                  Text("\(g.count) file\(g.count == 1 ? "" : "s"), \(g.from) – \(String(g.to.suffix(8)))")
                    .font(MVTheme.font(11)).foregroundStyle(MVTheme.body).monospacedDigit()
                }
              }
            }
          }
          .frame(maxHeight: 120)
        }
        DisclosureGroup("Files", isExpanded: $showFiles) {
          List(model.rows) { r in
            HStack {
              Text(r.name).font(MVTheme.font(12)).lineLimit(1).frame(width: 180, alignment: .leading)
              Text(r.when.isEmpty ? "" : "\(r.when) \(r.zone)").font(MVTheme.font(11)).foregroundStyle(MVTheme.body)
                .monospacedDigit().frame(width: 190, alignment: .leading)
              Text(r.words).font(MVTheme.font(11)).foregroundStyle(r.state == "matched" || r.state == "replace" ? MVTheme.title : MVTheme.body)
                .lineLimit(1)
            }
          }
          .frame(minHeight: 120)
        }
        .font(MVTheme.font(12))
      }
    } else {
      Spacer(minLength: 0)
    }
  }

  private func count(_ n: Int, _ label: String) -> some View {
    HStack(alignment: .firstTextBaseline, spacing: MVTheme.space(4)) {
      Text("\(n)").font(MVTheme.font(18)).foregroundStyle(MVTheme.title).monospacedDigit()
      Text(label).font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
    }
  }
}
