// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 S2: Clear out, on the Mac. The pile summary (a window), then one item at
// a time on the viewer's own canvas: the AI chrome opens the pile as a result
// list with "review": true, which puts the host's key router in mode::review
// (X / ← bin, K / → keep, ↓ / S skip, ⌘Z undo, ⇧K keep all like this, Esc
// leave; all rebindable). The keys come back here as runCommand names. A small
// panel over the canvas shows the reasons as chips and the progress.
//
// A bin is only staged in the pack's clearout.db until the final summary's
// "Move to the Trash" (S3), after a confirmation: files go to the Trash, a
// paired server's to its folder's trash (the pack, through the host), Photos
// items to Recently Deleted through PhotoKit, which asks again itself. "Put
// back" returns the last move's files. Every clearout_json call runs off the
// main thread (a summary judges the whole index).
import AppKit
import AVFoundation
import CAiApi
import Foundation
import SwiftUI

// MARK: what the pack answers

struct ClearOutPile: Identifiable, Equatable {
  let id: String
  let count: Int64
  let bytes: Int64
  let sample: [String]
  var demoted = false  // S8: the person keeps most of this pile here
}

/// S8: how often each pile was binned or kept on this device (never sent).
struct ClearOutRate: Identifiable, Equatable {
  let id: String
  let bins: Int64
  let keeps: Int64
  let demoted: Bool
  var decided: Int64 { bins + keeps }
  var binPercent: Int { decided > 0 ? Int((Double(bins) * 100 / Double(decided)).rounded()) : 0 }
}

struct ClearOutSummary: Equatable {
  var piles: [ClearOutPile] = []
  var protectedCount: Int64 = 0
  var staged: Int64 = 0
  var stagedBytes: Int64 = 0
  var looks = false
}

struct ClearOutItem: Identifiable, Equatable {
  let id: Int64
  let key: String
  let kind: String
  let bytes: Int64
  let width: Int64
  let height: Int64
  let ms: Int64
  let when: Int64
  let screen: String
  let reasons: [String]
  var piles: [String] = []

  /// S8: the pile a decision on it counts toward: its own, never Likely junk.
  func tallyPile(in pile: String) -> String {
    pile != "likely_junk" ? pile : (piles.first { $0 != "likely_junk" } ?? "")
  }
}

struct ClearOutStaged: Identifiable, Equatable {
  var id: String { key }
  let key: String
  let pile: String
  let place: String
  let bytes: Int64
  let gone: Bool
  let changed: Bool
  let protectedBy: [String]
}

struct ClearOutRules: Equatable {
  struct PileRule: Hashable { let place: String; let pile: String }
  var piles: [PileRule] = []
  var like: [String] = []
  var rates: [ClearOutRate] = []  // S8: the piles answered at least once
}

/// The names the review shows: one place, so the Mac and the words in
/// docs/design/17 agree. Unknown ids show as they are (a newer pack).
enum ClearOutText {
  static let demoted = "You keep most of these, so this pile is hidden unless asked for and never makes Likely junk."

  static func showDemoted(_ n: Int) -> String {
    n == 1 ? "Show 1 pile you keep most of" : "Show \(n) piles you keep most of"
  }

  static func rate(_ r: ClearOutRate) -> String {
    let base = "\(pile(r.id)): binned \(r.binPercent)% of \(r.decided)"
    return r.demoted ? base + " (hidden)" : base
  }

  static func pile(_ id: String) -> String {
    switch id {
    case "likely_junk": return "Likely junk"
    case "old_screenshots": return "Screenshots older than a year"
    case "recent_screenshots": return "Recent screenshots"
    case "screen_recordings": return "Screen recordings"
    case "downloaded_clips": return "Downloaded clips"
    case "short_clips": return "Clips under 3 seconds"
    case "still_silent_clips": return "Silent, still clips"
    case "black_shots": return "Black, blank and pocket shots"
    case "saved_from_apps": return "Saved from messages and apps"
    case "memes_and_apps": return "Memes and app screens"
    case "rejected": return "Things you rejected"
    case "old_documents": return "Old receipts and documents"
    default: return id
    }
  }

  static func why(_ id: String) -> String {
    switch id {
    case "likely_junk": return "Several strong signs at once: the surest of every pile."
    case "old_screenshots": return "Screenshots you took more than a year ago."
    case "recent_screenshots": return "Screenshots from the last year, past their first month."
    case "screen_recordings": return "Recordings of a phone or computer screen."
    case "downloaded_clips": return "Clips saved from TikTok, Reels, Shorts and the like."
    case "short_clips": return "Clips under 3 seconds, often started by accident."
    case "still_silent_clips": return "Clips where nothing moves and nothing can be heard."
    case "black_shots": return "Nearly black or blank pictures, and shots from a pocket."
    case "saved_from_apps": return "Pictures saved from WhatsApp, Telegram and other apps."
    case "memes_and_apps": return "Memes, chats and app screens with no camera behind them."
    case "rejected": return "Things you marked as rejected."
    case "old_documents": return "Receipts, tickets and documents over 7 years old. Never picked for you."
    default: return ""
    }
  }

  static func reason(_ id: String, screen: String) -> String {
    switch id {
    case "screenshot": return "Screenshot"
    case "screenshot_name": return "Named as a screenshot"
    case "screen_size": return screen.isEmpty ? "Screen size" : "At \(screen) size"
    case "png": return "PNG"
    case "no_camera": return "No camera"
    case "screen_recording": return "Screen recording"
    case "screen_recording_name": return "Named as a recording"
    case "short": return "Very short"
    case "vertical": return "Vertical"
    case "reencoded": return "Re-encoded"
    case "downloaded_name": return "Downloader's name"
    case "app_handle": return "An app's handle"
    case "black": return "Nearly black"
    case "blank": return "Blank"
    case "pocket": return "Looks like a pocket"
    case "still": return "Nothing moves"
    case "silent": return "No sound"
    case "accidental": return "Started by accident"
    case "looks_screen": return "Looks like a screen"
    case "blurry": return "Blurry"
    case "messaging_name": return "Saved from a chat app"
    case "messaging_size": return "A chat app's size"
    case "no_date": return "No date taken"
    case "looks_app": return "Looks like an app"
    case "looks_chat": return "Looks like a chat"
    case "looks_meme": return "Looks like a meme"
    case "text": return "Mostly text"
    case "over_a_year": return "Over a year old"
    case "rejected": return "Rejected"
    case "document": return "A document"
    case "app_name": return "An app's name"
    default: return id.replacingOccurrences(of: "_", with: " ")
    }
  }

  static func protection(_ id: String) -> String {
    switch id {
    case "favourite": return "now a favourite"
    case "rated": return "now rated"
    case "labelled": return "now labelled"
    case "in_album": return "now in an album"
    case "named_person": return "has someone you named"
    case "identity": return "looks like an ID"
    case "document": return "looks like a document"
    case "edited": return "now edited"
    case "too_young": return "under a month old"
    case "kept": return "kept since"
    case "pile_kept", "like_kept": return "kept by a rule since"
    case "not_read": return "not read yet"
    default: return id.replacingOccurrences(of: "_", with: " ")
    }
  }

  /// "2 years old", "5 months old": the item's date, for the chips.
  static func age(_ when: Int64, now: Date = Date()) -> String? {
    guard when > 0 else { return nil }
    let days = Int((now.timeIntervalSince1970 - Double(when)) / 86_400)
    if days >= 730 { return "\(days / 365) years old" }
    if days >= 365 { return "1 year old" }
    if days >= 60 { return "\(days / 30) months old" }
    return nil
  }

  /// What happens to staged items in a place when S3 moves them.
  static func placeLine(_ place: String) -> String {
    if PhotosLibrary.isKey(place) || place == PhotosLibrary.rootKey {
      return "Photos: moved to Recently Deleted after the system asks. Recoverable there for 30 days."
    }
    if place.hasPrefix("remote:") {
      return "On a paired computer: moved to that folder's trash there. Put back returns them."
    }
    return "\(place): moved to the Trash. Put back here, or Finder's Put Back, returns them."
  }

  /// Why an item stayed where it was after Move to the Trash.
  static func kept(_ why: String) -> String {
    switch why {
    case "no_trash": return "on a drive with no Trash (never deleted outright)"
    case "changed": return "changed since you reviewed it"
    case "protected": return "protected now"
    case "gone": return "already gone"
    case "not_staged": return "no longer staged"
    case "photos_declined": return "Photos did not delete them"
    default: return "could not be moved"
    }
  }
}

// MARK: the model

@MainActor
final class ClearOutModel: ObservableObject {
  enum Screen: Equatable { case summary, staged }

  let table: AITable
  weak var chrome: MVAIChrome?

  @Published private(set) var screen: Screen = .summary
  @Published private(set) var summary = ClearOutSummary()
  @Published private(set) var loading = false
  @Published private(set) var failed = false
  @Published var scopeFolder = false
  @Published private(set) var folder = ""
  @Published private(set) var staged: [ClearOutStaged] = []
  @Published private(set) var rules = ClearOutRules()
  /// Piles skipped in this window ("Skip this pile"): hidden until it reopens.
  @Published private(set) var skippedPiles: Set<String> = []
  @Published var showDemoted = false  // S8: the piles kept most of, hidden until asked for

  // The review in progress (the panel over the canvas observes these).
  @Published private(set) var reviewing = false
  @Published private(set) var pile = ""
  @Published private(set) var items: [ClearOutItem] = []
  @Published private(set) var index = 0
  @Published private(set) var total = 0
  @Published private(set) var decided = 0
  @Published private(set) var binnedBytes: Int64 = 0
  @Published private(set) var busy = false
  // The final summary's move, and the last move's Put back (S3).
  @Published private(set) var committing = false
  @Published private(set) var outcome: String?
  @Published private(set) var lastRunFiles = 0
  @Published private(set) var lastRunPhotos = 0

  /// One review window, one session: "skip" asks again only in a later one.
  private(set) var session = UUID().uuidString
  /// What this window decided, newest last, so ⌘Z moves back to it.
  /// What this pile's review decided, newest last, so ⌘Z moves back to it.
  /// `rule` is the "keep all like this" rule the keep came with ("" none).
  private var steps: [(key: String, decision: String, bytes: Int64, rule: String)] = []
  /// One per review: a pack answer for a review that ended is dropped.
  private var reviewGen = 0
  /// The review asked the viewer for `index`; until the viewer shows it, the
  /// review's own index is the item on the canvas.
  private var selectPending = false
  /// Every item of the pile is decided: the last stays on the canvas, so ⌘Z
  /// still works, until Done or Esc.
  @Published private(set) var finished = false
  private var generation = 0

  init(table: AITable) { self.table = table }

  // MARK: talking to the pack (never on the main thread)

  nonisolated private static func ask(_ t: AITable, _ request: [String: Any]) -> [String: Any]? {
    guard let data = try? JSONSerialization.data(withJSONObject: request),
          let text = String(data: data, encoding: .utf8) else { return nil }
    let answer = parseJSON(t.clearOutJSON(text)) as? [String: Any]
    return answer?["error"] == nil ? answer : nil
  }

  private func request(_ op: String, _ extra: [String: Any] = [:]) -> [String: Any] {
    var r: [String: Any] = ["do": op, "session": session]
    if scopeFolder && !folder.isEmpty { r["dir"] = folder }
    for (k, v) in extra { r[k] = v }
    return r
  }

  private func call(_ op: String, _ extra: [String: Any] = [:]) async -> [String: Any]? {
    let t = table, r = request(op, extra)
    return await Task.detached { Self.ask(t, r) }.value
  }

  // MARK: the summary

  func folderChanged(_ dir: String) {
    folder = dir
    if dir.isEmpty { scopeFolder = false }
  }

  func opened() {
    loadLastRun()
    session = UUID().uuidString
    steps.removeAll()
    skippedPiles.removeAll()
    showDemoted = false
    screen = .summary
    refresh()
  }

  func refresh() {
    generation += 1
    let g = generation
    loading = true
    Task {
      let s = await call("summary")
      let r = await call("rules")
      let rt = await call("rates")
      guard g == generation else { return }
      loading = false
      failed = s == nil
      if let s { summary = Self.summary(s) }
      if let r { rules = Self.rules(r) }
      if let rt { rules.rates = Self.rates(rt) }
    }
  }

  nonisolated static func summary(_ j: [String: Any]) -> ClearOutSummary {
    var s = ClearOutSummary()
    s.piles = (j["piles"] as? [[String: Any]] ?? []).map {
      ClearOutPile(id: $0["id"] as? String ?? "", count: int64($0["count"]), bytes: int64($0["bytes"]),
                   sample: $0["sample"] as? [String] ?? [], demoted: $0["demoted"] as? Bool ?? false)
    }.filter { $0.count > 0 }
    s.protectedCount = int64(j["protected"])
    s.staged = int64(j["staged"])
    s.stagedBytes = int64(j["staged_bytes"])
    s.looks = j["looks"] as? Bool ?? false
    return s
  }

  nonisolated static func rules(_ j: [String: Any]) -> ClearOutRules {
    var r = ClearOutRules()
    r.piles = (j["piles"] as? [[String: Any]] ?? []).map {
      ClearOutRules.PileRule(place: $0["place"] as? String ?? "", pile: $0["pile"] as? String ?? "")
    }
    r.like = j["like"] as? [String] ?? []
    return r
  }

  nonisolated static func rates(_ j: [String: Any]) -> [ClearOutRate] {
    (j["piles"] as? [[String: Any]] ?? []).map {
      ClearOutRate(id: $0["id"] as? String ?? "", bins: int64($0["bins"]), keeps: int64($0["keeps"]),
                   demoted: $0["demoted"] as? Bool ?? false)
    }.filter { $0.decided > 0 }
  }

  /// The piles not skipped, the ones the person keeps most of last (S8).
  var shownPiles: [ClearOutPile] { Self.shown(summary.piles, skipped: skippedPiles, demoted: showDemoted) }
  var hiddenDemoted: Int { summary.piles.filter { $0.demoted && !skippedPiles.contains($0.id) }.count }

  /// The piles not skipped; those the person keeps most of (S8, #832 §4 "not
  /// shown by default") only when asked for, and then last.
  nonisolated static func shown(_ piles: [ClearOutPile], skipped: Set<String>, demoted: Bool) -> [ClearOutPile] {
    let shown = piles.filter { !skipped.contains($0.id) }
    return shown.filter { !$0.demoted } + (demoted ? shown.filter { $0.demoted } : [])
  }

  func resetRates() {
    Task {
      _ = await call("rates_reset")
      refresh()
    }
  }

  func skipPile(_ id: String) { skippedPiles.insert(id) }

  func removeRule(_ rule: ClearOutRules.PileRule) {
    Task {
      _ = await call("keep_pile", ["place": rule.place, "pile": rule.pile, "keep": false])
      refresh()
    }
  }

  func removeLike(_ key: String) {
    Task {
      _ = await call("keep_like", ["key": key, "keep": false])
      refresh()
    }
  }

  // MARK: the review

  func review(_ pileID: String) {
    guard !busy else { return }
    busy = true
    Task {
      let j = await call("pile", ["pile": pileID, "limit": 500])
      busy = false
      let list = Self.items(j)
      guard !list.isEmpty else {
        refresh()
        return
      }
      reviewGen += 1
      pile = pileID
      items = list
      total = Int(int64(j?["total"]))
      index = 0
      decided = 0
      binnedBytes = 0
      finished = false
      selectPending = false
      steps.removeAll()
      guard chrome?.clearOutOpenList(title: "Clear out: \(ClearOutText.pile(pileID))", keys: list.map(\.key),
                                      select: 0) == true else { return }
      reviewing = true
      chrome?.clearOutReviewStarted()
    }
  }

  nonisolated static func items(_ j: [String: Any]?) -> [ClearOutItem] {
    (j?["items"] as? [[String: Any]] ?? []).map {
      ClearOutItem(id: int64($0["id"]), key: $0["key"] as? String ?? "", kind: $0["kind"] as? String ?? "",
                   bytes: int64($0["bytes"]), width: int64($0["w"]), height: int64($0["h"]),
                   ms: int64($0["ms"]), when: int64($0["when"]), screen: $0["screen"] as? String ?? "",
                   reasons: $0["reasons"] as? [String] ?? [], piles: $0["piles"] as? [String] ?? [])
    }
  }

  var current: ClearOutItem? { items.indices.contains(index) ? items[index] : nil }

  /// The item on the canvas: the viewer's own (a filmstrip click moves it),
  /// unless the review's own step there has not landed yet. False when the
  /// viewer shows nothing of this pile: the list was left another way, and
  /// nothing is decided for an item that is not on screen.
  private func syncIndex() -> Bool {
    let state = chrome?.viewerState() ?? [:]
    guard state["list_open"] as? Bool ?? false else { return false }
    let path = state["path"] as? String ?? ""
    if let c = current, c.key == path {
      selectPending = false
      return true
    }
    guard let i = items.firstIndex(where: { $0.key == path }) else { return false }
    if !selectPending { index = i }
    return true
  }

  /// A review still live after an await: the same one, not left meanwhile.
  private func live(_ gen: Int) -> Bool { reviewing && gen == reviewGen }

  /// X / ← (bin), K / → (keep), ↓ / S (skip).
  func decide(_ decision: String) {
    guard reviewing, !busy else { return }
    guard syncIndex() else {
      leave(closeList: false)
      return
    }
    guard !finished, let item = current else {
      NSSound.beep()
      return
    }
    let gen = reviewGen
    busy = true
    Task {
      let ok = await call("decide", ["key": item.key, "decision": decision, "pile": pile,
                                         "tally_pile": item.tallyPile(in: pile)]) != nil
      busy = false
      guard live(gen) else { return }
      guard ok else {
        NSSound.beep()
        return
      }
      steps.append((item.key, decision, item.bytes, ""))
      decided += 1
      if decision == "bin" { binnedBytes += item.bytes }
      advance()
    }
  }

  private func advance() {
    if index + 1 < items.count {
      index += 1
      selectPending = true
      chrome?.clearOutSelect(index)
    } else {
      finished = true
    }
  }

  /// ⌘Z: any number of times within this pile, back to the item it undid
  /// (and a "keep all like this" rule the keep came with is taken back too).
  func undo() {
    guard reviewing, !busy else { return }
    guard let step = steps.last else {
      NSSound.beep()
      return
    }
    let gen = reviewGen
    busy = true
    Task {
      let j = await call("undo")
      if step.rule == "pile" {
        _ = await call("keep_pile", ["key": step.key, "pile": pile, "keep": false])
      } else if step.rule == "like" {
        _ = await call("keep_like", ["key": step.key, "keep": false])
      }
      busy = false
      guard live(gen) else { return }
      guard let key = j?["key"] as? String else {
        NSSound.beep()
        return
      }
      if let last = steps.lastIndex(where: { $0.key == key }) {
        let undone = steps.remove(at: last)
        decided = max(0, decided - 1)
        if undone.decision == "bin" { binnedBytes = max(0, binnedBytes - undone.bytes) }
      }
      finished = false
      if let i = items.firstIndex(where: { $0.key == key }) {
        index = i
        selectPending = true
        chrome?.clearOutSelect(i)
      }
    }
  }

  /// ⇧K: "Keep all like this", in this pile's place or by its look.
  func keepAllLikeThis() {
    guard reviewing, !busy else { return }
    guard syncIndex() else {
      leave(closeList: false)
      return
    }
    guard !finished, let item = current else {
      NSSound.beep()
      return
    }
    let alert = NSAlert()
    alert.messageText = "Keep all like this?"
    alert.informativeText = "This pile: \(ClearOutText.pile(pile)) is never suggested again in this place.\n"
      + "Ones like this: anything that looks like this one is not suggested."
      + (summary.looks ? "" : "\nOnes like this needs Local search's picture model; it waits until that is installed.")
    alert.addButton(withTitle: "Keep this pile here")
    alert.addButton(withTitle: "Keep ones like this")
    alert.addButton(withTitle: "Cancel")
    let answer = alert.runModal()
    guard answer != .alertThirdButtonReturn, live(reviewGen) else { return }
    let byPile = answer == .alertFirstButtonReturn
    let gen = reviewGen
    busy = true
    Task {
      let rule = byPile ? await call("keep_pile", ["key": item.key, "pile": pile])
                        : await call("keep_like", ["key": item.key])
      // The keep only with its rule: a refused rule leaves the item undecided.
      let kept = rule == nil ? nil : await call("decide", ["key": item.key, "decision": "keep", "pile": pile,
                                                                "tally_pile": item.tallyPile(in: pile)])
      guard rule != nil, kept != nil else {
        busy = false
        NSSound.beep()
        return
      }
      if live(gen) {
        steps.append((item.key, "keep", item.bytes, byPile ? "pile" : "like"))
        decided += 1
      }
      // What the rule now keeps leaves the review: read the pile again.
      let j = await call("pile", ["pile": pile, "limit": 500])
      busy = false
      guard live(gen) else { return }
      let list = Self.items(j)
      guard !list.isEmpty else {
        finished = true
        return
      }
      items = list
      total = decided + Int(int64(j?["total"]))
      index = 0
      selectPending = false
      guard chrome?.clearOutOpenList(title: "Clear out: \(ClearOutText.pile(pile))", keys: list.map(\.key),
                                     select: 0) == true else {
        leave(closeList: false)
        return
      }
    }
  }

  /// Esc (the host already left mode::review), the list closed another way,
  /// the panel's Done: decisions are saved as they are made; the summary again.
  func leave(closeList: Bool) {
    guard reviewing else { return }
    reviewing = false
    reviewGen += 1
    finished = false
    items = []
    chrome?.clearOutReviewEnded(closeList: closeList)
    refresh()
  }

  // MARK: the final summary

  func openStaged() {
    screen = .staged
    Task {
      let j = await call("staged")
      staged = (j?["items"] as? [[String: Any]] ?? []).map {
        ClearOutStaged(key: $0["key"] as? String ?? "", pile: $0["pile"] as? String ?? "",
                       place: $0["place"] as? String ?? "", bytes: int64($0["bytes"]),
                       gone: $0["gone"] as? Bool ?? false, changed: $0["changed"] as? Bool ?? false,
                       protectedBy: $0["protected"] as? [String] ?? [])
      }
    }
  }

  func backToSummary() {
    screen = .summary
    refresh()
  }

  /// Untick: the item is no longer staged (it is suggested again later).
  func unstage(_ key: String) {
    Task {
      guard await call("forget", ["keys": [key]]) != nil else { return }
      staged.removeAll { $0.key == key }
    }
  }

  /// What Move to the Trash takes: neither gone, changed since, nor protected now.
  var movable: [ClearOutStaged] { staged.filter { !$0.gone && !$0.changed && $0.protectedBy.isEmpty } }

  // MARK: Move to the Trash, and Put back (S3)

  func commit() {
    guard !busy, !committing else { return }
    let items = movable
    guard !items.isEmpty else { return }
    let photos = items.filter { PhotosLibrary.isKey($0.key) }.count
    let server = items.filter { $0.key.hasPrefix("remote:") }.count
    let files = items.count - photos - server
    let bytes = items.reduce(Int64(0)) { $0 + $1.bytes }
    let alert = NSAlert()
    alert.messageText = "Move \(countText(UInt64(items.count))) items (\(bytesText(UInt64(bytes)))) to the Trash?"
    var lines: [String] = []
    if files > 0 { lines.append("\(countText(UInt64(files))) files go to the Trash. Put back returns them.") }
    if server > 0 {
      lines.append("\(countText(UInt64(server))) on a paired computer go to that folder's trash there.")
    }
    if photos > 0 {
      lines.append("\(countText(UInt64(photos))) from Photos go to Recently Deleted for 30 days, on every device "
                   + "with iCloud Photos. Photos asks you first.")
    }
    alert.informativeText = lines.joined(separator: "\n")
    alert.addButton(withTitle: "Move to the Trash")
    alert.addButton(withTitle: "Cancel")
    guard alert.runModal() == .alertFirstButtonReturn else { return }
    committing = true
    outcome = nil
    let size = Dictionary(items.map { ($0.key, $0.bytes) }, uniquingKeysWith: { a, _ in a })
    Task {
      var run: Int64 = 0
      var moved = 0
      var movedBytes: Int64 = 0
      var kept: [String: Int] = [:]
      var photoKeys: [String] = []
      // In chunks, so a long move shows its progress and a slow server holds no summary up.
      let keys = items.map(\.key)
      for start in stride(from: 0, to: keys.count, by: 25) {
        let chunk = Array(keys[start..<min(start + 25, keys.count)])
        var extra: [String: Any] = ["keys": chunk]
        if run > 0 { extra["run"] = run }
        guard let j = await call("commit", extra) else {
          kept["failed", default: 0] += chunk.count
          continue
        }
        run = int64(j["run"])
        for it in j["items"] as? [[String: Any]] ?? [] {
          let key = it["key"] as? String ?? ""
          if it["photos"] as? Bool == true {
            photoKeys.append(key)
          } else if it["ok"] as? Bool == true {
            moved += 1
            movedBytes += size[key] ?? 0
          } else {
            kept[it["why"] as? String ?? "failed", default: 0] += 1
          }
        }
        outcome = "Moved \(countText(UInt64(moved))) of \(countText(UInt64(items.count)))…"
      }
      if !photoKeys.isEmpty {
        // The backups' clear-out journal first (S4): a backup that reads Photos' history while
        // the system asks already knows these were deleted on purpose.
        for _ in 0..<3 where await call("photos_journal", ["keys": photoKeys]) == nil {
          try? await Task.sleep(nanoseconds: 500_000_000)
        }
        let deleted = await PhotosLibrary.deleteForClearOut(photoKeys)
        // Declined in the system's prompt (or out of reach): out of the journal again.
        let declined = Array(Set(photoKeys).subtracting(deleted))
        if !declined.isEmpty { _ = await call("photos_journal", ["keys": declined, "withdraw": true]) }
        if !deleted.isEmpty, run > 0 {
          // Deleted already: recorded for the backups' journal (S4), tried again if the pack is busy.
          for _ in 0..<3 where await call("photos_binned", ["run": run, "keys": deleted]) == nil {
            try? await Task.sleep(nanoseconds: 500_000_000)
          }
          moved += deleted.count
          movedBytes += deleted.reduce(Int64(0)) { $0 + (size[$1] ?? 0) }
        }
        if deleted.count < photoKeys.count { kept["photos_declined", default: 0] += photoKeys.count - deleted.count }
      }
      committing = false
      var text = "Moved \(countText(UInt64(moved))) items, \(bytesText(UInt64(movedBytes))) freed when emptied."
      for (why, n) in kept.sorted(by: { $0.key < $1.key }) {
        text += " \(countText(UInt64(n))) stayed: \(ClearOutText.kept(why))."
      }
      outcome = text
      openStaged()
      loadLastRun()
    }
  }

  func loadLastRun() {
    Task {
      let j = await call("last_run")
      let items = j?["items"] as? [[String: Any]] ?? []
      lastRunFiles = items.filter { ($0["place"] as? String) != "photos" && ($0["put_back"] as? Bool) != true }.count
      lastRunPhotos = items.filter { ($0["place"] as? String) == "photos" }.count
    }
  }

  /// The last move's files back where they were, never over a file there now.
  func putBack() {
    guard !committing, lastRunFiles > 0 else { return }
    committing = true
    Task {
      let j = await call("put_back")
      committing = false
      let items = j?["items"] as? [[String: Any]] ?? []
      let back = items.filter { $0["ok"] as? Bool == true }.count
      let taken = items.filter { $0["why"] as? String == "taken" }.count
      let gone = items.filter { $0["why"] as? String == "gone" }.count
      var text = "Put back \(countText(UInt64(back))) items."
      if taken > 0 { text += " \(countText(UInt64(taken))) stayed in the Trash: a file of that name is there now." }
      if gone > 0 { text += " \(countText(UInt64(gone))) were no longer in the Trash." }
      let failed = items.count - back - taken - gone
      if failed > 0 { text += " \(countText(UInt64(failed))) could not be put back: use Finder's Put Back." }
      if j == nil { text = "Clear out could not put them back." }
      outcome = text
      loadLastRun()
      refresh()
    }
  }
}

// MARK: the summary window

@MainActor
final class ClearOutWindowController: NSObject, NSWindowDelegate {
  let model: ClearOutModel
  private let window: NSWindow

  init(model: ClearOutModel) {
    self.model = model
    window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 720, height: 640),
                      styleMask: [.titled, .closable, .resizable, .miniaturizable, .fullSizeContentView],
                      backing: .buffered, defer: true)
    super.init()
    window.title = "Clear out"
    window.titlebarAppearsTransparent = true
    window.isReleasedWhenClosed = false
    window.minSize = NSSize(width: 560, height: 420)
    window.delegate = self
    window.contentView = NSHostingView(rootView: AIThemeRoot { ClearOutView(model: model) })
    window.setFrameAutosaveName("MediaViewerClearOut")
  }

  var isVisible: Bool { window.isVisible }

  func show(over parent: NSWindow?) {
    if !window.isVisible, let parent {
      let f = parent.frame
      window.setFrameOrigin(NSPoint(x: f.midX - window.frame.width / 2, y: f.midY - window.frame.height / 2))
    }
    window.makeKeyAndOrderFront(nil)
  }

  func hide() { window.orderOut(nil) }
}

struct ClearOutView: View {
  @ObservedObject var model: ClearOutModel

  var body: some View {
    Group {
      switch model.screen {
      case .summary: ClearOutSummaryView(model: model)
      case .staged: ClearOutStagedView(model: model)
      }
    }
    .frame(minWidth: 560, minHeight: 420)
    .background(AITheme.canvas)
  }
}

struct ClearOutSummaryView: View {
  @ObservedObject var model: ClearOutModel

  var body: some View {
    VStack(alignment: .leading, spacing: 0) {
      header
      Divider()
      ScrollView {
        LazyVStack(alignment: .leading, spacing: 12) {
          if model.failed {
            note("Clear out could not read the index. Try again when indexing is done.")
          } else if model.shownPiles.isEmpty && model.hiddenDemoted == 0 && !model.loading {
            note("Nothing to clear out here. Protected items are never suggested.")
          }
          ForEach(model.shownPiles) { pile in PileRow(model: model, pile: pile) }
          if model.hiddenDemoted > 0 {
            Toggle(ClearOutText.showDemoted(model.hiddenDemoted), isOn: $model.showDemoted)
              .toggleStyle(.checkbox).font(.callout)
          }
          if model.summary.protectedCount > 0 {
            Text("\(countText(UInt64(model.summary.protectedCount))) more are protected and never shown: "
                 + "favourites, albums, edits, ratings, labels, people you named, IDs and recent documents.")
              .font(.callout).foregroundStyle(AITheme.body)
          }
          RulesList(model: model)
        }
        .padding(20)
      }
      Divider()
      footer
    }
  }

  private var header: some View {
    HStack(alignment: .firstTextBaseline) {
      VStack(alignment: .leading, spacing: 4) {
        Text("Clear out").font(.title2.weight(.semibold)).foregroundStyle(AITheme.title)
        Text("Review likely junk one at a time. Nothing moves until you confirm the final summary.")
          .font(.callout).foregroundStyle(AITheme.body)
      }
      Spacer()
      if !model.folder.isEmpty {
        Picker("", selection: $model.scopeFolder) {
          Text("Everything indexed").tag(false)
          Text("This folder").tag(true)
        }
        .pickerStyle(.segmented)
        .fixedSize()
        .onChange(of: model.scopeFolder) { _ in model.refresh() }
      }
      if model.loading { ProgressView().controlSize(.small) }
    }
    .padding(.horizontal, 20).padding(.top, 28).padding(.bottom, 14)
  }

  private var footer: some View {
    HStack {
      Text(model.summary.staged > 0
           ? "\(countText(UInt64(model.summary.staged))) staged · \(bytesText(UInt64(model.summary.stagedBytes)))"
           : "Nothing staged yet")
        .font(.callout).foregroundStyle(AITheme.body)
      Spacer()
      ClearOutAfterMove(model: model)
      Button("Final summary…") { model.openStaged() }
        .disabled(model.summary.staged == 0)
        .keyboardShortcut(.defaultAction)
    }
    .padding(.horizontal, 20).padding(.vertical, 12)
  }

  private func note(_ text: String) -> some View {
    Text(text).font(.callout).foregroundStyle(AITheme.body).padding(.vertical, 8)
  }
}

struct PileRow: View {
  @ObservedObject var model: ClearOutModel
  let pile: ClearOutPile

  var body: some View {
    VStack(alignment: .leading, spacing: 8) {
      HStack(alignment: .firstTextBaseline) {
        Text(ClearOutText.pile(pile.id)).font(.headline).foregroundStyle(AITheme.title)
        Text("\(countText(UInt64(pile.count))) · \(bytesText(UInt64(pile.bytes)))")
          .font(.callout.monospacedDigit()).foregroundStyle(AITheme.body)
        Spacer()
        Button("Skip this pile") { model.skipPile(pile.id) }.buttonStyle(.borderless)
        Button("Review") { model.review(pile.id) }.disabled(model.busy)
      }
      Text(ClearOutText.why(pile.id)).font(.callout).foregroundStyle(AITheme.body)
      if pile.demoted {
        Text(ClearOutText.demoted).font(.callout).foregroundStyle(AITheme.body)
      }
      HStack(spacing: 6) {
        ForEach(pile.sample, id: \.self) { key in
          ClearOutThumb(key: key, side: 72)
        }
      }
    }
    .padding(14)
    .background(RoundedRectangle(cornerRadius: 10).fill(AITheme.surface))
    .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(AITheme.hairline))
    .accessibilityElement(children: .contain)
    .accessibilityLabel("\(ClearOutText.pile(pile.id)), \(pile.count) items")
  }
}

/// "Keep all like this" rules, each undoable (#832 §2.5).
struct RulesList: View {
  @ObservedObject var model: ClearOutModel

  var body: some View {
    if !model.rules.rates.isEmpty {
      VStack(alignment: .leading, spacing: 6) {
        HStack {
          Text("Your answers").font(.headline).foregroundStyle(AITheme.title)
          Spacer()
          Button("Start again") { model.resetRates() }.buttonStyle(.borderless)
        }
        .padding(.top, 8)
        ForEach(model.rules.rates) { rate in
          Text(ClearOutText.rate(rate)).font(.callout).foregroundStyle(AITheme.body)
        }
        Text("Kept on this Mac only, to put the piles you keep most of last.")
          .font(.caption).foregroundStyle(AITheme.body)
      }
    }
    if !model.rules.piles.isEmpty || !model.rules.like.isEmpty {
      VStack(alignment: .leading, spacing: 6) {
        Text("Kept by your rules").font(.headline).foregroundStyle(AITheme.title).padding(.top, 8)
        ForEach(model.rules.piles, id: \.self) { rule in
          HStack {
            Text("\(ClearOutText.pile(rule.pile)) in \(rule.place == PhotosLibrary.rootKey ? "Photos" : rule.place)")
              .font(.callout).lineLimit(1).truncationMode(.middle)
            Spacer()
            Button("Remove") { model.removeRule(rule) }.buttonStyle(.borderless)
          }
        }
        if !model.rules.like.isEmpty {
          HStack(spacing: 6) {
            Text("Ones like these:").font(.callout)
            ForEach(model.rules.like, id: \.self) { key in
              ClearOutThumb(key: key, side: 40)
                .contextMenu { Button("Stop keeping ones like this") { model.removeLike(key) } }
            }
          }
        }
      }
    }
  }
}

struct ClearOutStagedView: View {
  @ObservedObject var model: ClearOutModel
  private let columns = [GridItem(.adaptive(minimum: 104), spacing: 8)]

  var body: some View {
    VStack(alignment: .leading, spacing: 0) {
      HStack {
        Button { model.backToSummary() } label: { Label("Piles", systemImage: "chevron.left") }
          .buttonStyle(.borderless)
        Spacer()
      }
      .padding(.horizontal, 20).padding(.top, 28)
      Text("Final summary").font(.title2.weight(.semibold)).foregroundStyle(AITheme.title)
        .padding(.horizontal, 20).padding(.top, 6)
      Text("Untick anything you want to keep.").font(.callout).foregroundStyle(AITheme.body)
        .padding(.horizontal, 20).padding(.bottom, 10)
      Divider()
      ScrollView {
        VStack(alignment: .leading, spacing: 14) {
          ForEach(places, id: \.self) { place in
            let rows = model.staged.filter { $0.place == place }
            VStack(alignment: .leading, spacing: 6) {
              Text(ClearOutText.placeLine(place)).font(.callout).foregroundStyle(AITheme.body)
              Text("\(rows.count) items · \(bytesText(UInt64(rows.reduce(0) { $0 + $1.bytes })))")
                .font(.callout.monospacedDigit()).foregroundStyle(AITheme.title)
              LazyVGrid(columns: columns, spacing: 8) {
                ForEach(rows) { item in StagedTile(model: model, item: item) }
              }
            }
          }
        }
        .padding(20)
      }
      Divider()
      HStack {
        Text(model.outcome ?? "Nothing leaves its place until you move it.")
          .font(.callout).foregroundStyle(AITheme.body).lineLimit(3)
        Spacer()
        ClearOutAfterMove(model: model)
        if model.committing { ProgressView().controlSize(.small) }
        Button("Move \(countText(UInt64(model.movable.count))) items to the Trash") { model.commit() }
          .disabled(model.movable.isEmpty || model.committing || model.busy)
          .keyboardShortcut(.defaultAction)
      }
      .padding(.horizontal, 20).padding(.vertical, 12)
    }
  }

  private var places: [String] {
    var seen = Set<String>()
    return model.staged.map(\.place).filter { seen.insert($0).inserted }
  }
}

/// After a move: Put back the last one's files; Photos' are in Recently Deleted.
struct ClearOutAfterMove: View {
  @ObservedObject var model: ClearOutModel

  var body: some View {
    HStack(spacing: 8) {
      if model.lastRunPhotos > 0 {
        Button("Open Photos") { PhotosLibrary.openPhotos() }
          .help("Items from Photos are in Recently Deleted for 30 days: Recover them there.")
      }
      if model.lastRunFiles > 0 {
        Button("Put back last clear-out (\(countText(UInt64(model.lastRunFiles))))") { model.putBack() }
          .disabled(model.committing)
      }
    }
  }
}

struct StagedTile: View {
  @ObservedObject var model: ClearOutModel
  let item: ClearOutStaged

  var body: some View {
    let blocked = item.gone || item.changed || !item.protectedBy.isEmpty
    VStack(spacing: 4) {
      ZStack(alignment: .topTrailing) {
        ClearOutThumb(key: item.key, side: 104).opacity(blocked ? 0.45 : 1)
        Button { model.unstage(item.key) } label: {
          Image(systemName: "checkmark.circle.fill").font(.title3)
            .symbolRenderingMode(.palette).foregroundStyle(.white, AITheme.accent)
        }
        .buttonStyle(.plain).padding(4)
        .help("Untick: keep this one")
        .accessibilityLabel("Staged; untick to keep")
      }
      if blocked {
        Text(item.gone ? "gone" : item.changed ? "changed since" : ClearOutText.protection(item.protectedBy[0]))
          .font(.caption2).foregroundStyle(AITheme.body).lineLimit(1)
      }
    }
  }
}

// MARK: thumbnails

/// A pile's sample or a staged item: ImageIO for a still, PhotoKit for the
/// library, a frame for a clip; decoded off the main thread into the shared cache.
struct ClearOutThumb: View {
  let key: String
  let side: CGFloat
  @State private var image: CGImage?

  var body: some View {
    ZStack {
      RoundedRectangle(cornerRadius: 6).fill(AITheme.hairline.opacity(0.4))
      if let image {
        Image(decorative: image, scale: 1).resizable().scaledToFill()
      }
    }
    .frame(width: side, height: side)
    .clipShape(RoundedRectangle(cornerRadius: 6))
    .task(id: key) {
      let px = Int(side * 2)
      let cacheKey = "clearout|\(px)|\(key)"
      if let hit = ImageCache.shared.get(cacheKey) {
        image = hit
        return
      }
      await ThumbGate.shared.acquire()
      let made = await Task.detached { Self.load(key, px) }.value
      await ThumbGate.shared.release()
      if let made {
        ImageCache.shared.put(cacheKey, made)
        image = made
      }
    }
  }

  /// [worker-thread]
  nonisolated static func load(_ key: String, _ px: Int) -> CGImage? {
    if PhotosLibrary.isKey(key) { return PhotosLibrary.image(key: key, maxPixel: px) }
    if let still = ImageLoad.decode(path: key, maxPixel: px) { return still }
    let generator = AVAssetImageGenerator(asset: AVURLAsset(url: URL(fileURLWithPath: key)))
    generator.appliesPreferredTrackTransform = true
    generator.maximumSize = CGSize(width: px, height: px)
    return try? generator.copyCGImage(at: CMTime(value: 0, timescale: 600), actualTime: nil)
  }
}

// MARK: the panel over the canvas

/// The reasons as chips, the progress and the buttons, over the viewer while
/// a review is on it. Never key: the keys stay with the canvas's router.
@MainActor
final class ClearOutHUD {
  private let panel: NSPanel
  private weak var parent: NSWindow?
  private var observer: NSObjectProtocol?

  init(model: ClearOutModel) {
    panel = NSPanel(contentRect: NSRect(x: 0, y: 0, width: 640, height: 112),
                    styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: true)
    panel.isOpaque = false
    panel.backgroundColor = .clear
    panel.hasShadow = true
    panel.becomesKeyOnlyIfNeeded = true
    panel.isReleasedWhenClosed = false
    panel.hidesOnDeactivate = true
    panel.collectionBehavior = [.fullScreenAuxiliary, .moveToActiveSpace]
    panel.setAccessibilityTitle("Clear out review")
    let hosting = NSHostingView(rootView: AIThemeRoot { ClearOutHUDView(model: model) })
    hosting.sizingOptions = []
    panel.contentView = hosting
  }

  func show(over window: NSWindow?) {
    guard let window else { return }
    if parent !== window {
      parent?.removeChildWindow(panel)
      if let observer { NotificationCenter.default.removeObserver(observer) }
      parent = window
      window.addChildWindow(panel, ordered: .above)
      observer = NotificationCenter.default.addObserver(forName: NSWindow.didResizeNotification, object: window,
                                                        queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.place() }
      }
    }
    place()
    panel.orderFront(nil)
  }

  private func place() {
    guard let parent else { return }
    let f = parent.frame
    let w = min(640, f.width - 40)
    panel.setFrame(NSRect(x: f.midX - w / 2, y: f.minY + 96, width: w, height: 112), display: true)
  }

  func hide() {
    parent?.removeChildWindow(panel)
    if let observer { NotificationCenter.default.removeObserver(observer) }
    observer = nil
    parent = nil
    panel.orderOut(nil)
  }
}

struct ClearOutHUDView: View {
  @ObservedObject var model: ClearOutModel

  var body: some View {
    VStack(alignment: .leading, spacing: 8) {
      HStack(spacing: 6) {
        ForEach(chips, id: \.self) { chip in
          Text(chip).font(.caption.weight(.medium))
            .padding(.horizontal, 8).padding(.vertical, 3)
            .background(Capsule().fill(AITheme.accent.opacity(0.18)))
            .foregroundStyle(AITheme.title)
        }
        Spacer(minLength: 0)
      }
      .accessibilityElement(children: .combine)
      Text(progress).font(.callout.monospacedDigit()).foregroundStyle(AITheme.body)
      HStack(spacing: 8) {
        hudButton("Bin", "X") { model.decide("bin") }
        hudButton("Keep", "K") { model.decide("keep") }
        hudButton("Skip", "S") { model.decide("skip") }
        hudButton("Undo", "⌘Z") { model.undo() }
        hudButton("Keep all like this", "⇧K") { model.keepAllLikeThis() }
        Spacer()
        Button("Done") { model.leave(closeList: true) }.help("Esc")
      }
      .disabled(model.busy)
    }
    .padding(14)
    .background(RoundedRectangle(cornerRadius: 12).fill(.regularMaterial))
    .overlay(RoundedRectangle(cornerRadius: 12).strokeBorder(AITheme.hairline))
  }

  private func hudButton(_ title: String, _ key: String, _ action: @escaping () -> Void) -> some View {
    Button(action: action) {
      HStack(spacing: 4) {
        Text(title)
        Text(key).font(.caption).foregroundStyle(AITheme.body)
      }
    }
    .help("\(title) (\(key))")
  }

  private var chips: [String] {
    guard let item = model.current else { return [] }
    var out = item.reasons.prefix(5).map { ClearOutText.reason($0, screen: item.screen) }
    if let age = ClearOutText.age(item.when), !item.reasons.contains("over_a_year") { out.append(age) }
    return out
  }

  private var progress: String {
    let n = min(model.index + 1, max(model.items.count, 1))
    let of = max(model.total, model.items.count)
    if model.finished {
      return "All of \(ClearOutText.pile(model.pile)) decided. Done (Esc) to go back, or ⌘Z to change the last."
    }
    var line = "\(countText(UInt64(n))) of \(countText(UInt64(of))) in \(ClearOutText.pile(model.pile))"
    if model.binnedBytes > 0 { line += " · \(bytesText(UInt64(model.binnedBytes))) to free so far" }
    return line
  }
}
