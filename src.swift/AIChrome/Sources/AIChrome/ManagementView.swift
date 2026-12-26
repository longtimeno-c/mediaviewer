// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Settings → Local search, once Core is loaded (the chrome brief, "Management
// panel"; docs/design/17 PRs 20, 21, 23, 24): status, Compute (Auto / Core ML / CPU
// only), Precision (the one quality scale; the model stays on Auto), the indexed folders, the index size and Clear, the
// battery rule, and People. The base app embeds this view (MVAIChrome
// -settingsView) under its install / remove rows.
//
// Reads of the index (roots_json, people_json, person_faces_json) and the
// writes that delete rows or regroup faces (root_remove, clear_index, faces
// off, merge, split, reject: they may wait for the indexer to let go) are
// [worker-thread] and run detached; settings and status are [no-block].
// Status is polled at ≤ 4 Hz only while this view is on screen.
import AppKit
import CAiApi
import Photos
import SwiftUI

struct RootRow: Identifiable, Equatable {
  let id: UInt64
  let path: String
  let recursive: Bool
  let enabled: Bool
  let assets: Int64
  let done: Int64
  let bytes: Int64
  let media: UInt32       // MV_AI_MEDIA_*: what its videos are indexed for (0 = the setting)
  // The Photos library root (issue #72): "photos"; its PhotoKit access as the
  // pack sees it; its assets only iCloud has.
  var kind = "folder"
  var access = ""
  var unavailable: Int64 = 0
  // The pack is walking it now (a Rescan, or the scan at start): the row says
  // so and Rescan waits, so a click never looks like it did nothing.
  var scanning = false
  // Cloud files (2026-10-05): evicted iCloud Drive files not yet indexed; the
  // last walk of the folder failed (offline, moved, no access); its last scan.
  var cloudOnly: Int64 = 0
  var unreadable = false
  var lastScan: Int64 = 0
  // Issue #299: left unfinished last session, it waits for Resume (nothing of
  // it is walked or indexed until then; search answers from what it committed).
  var held = false
  // #355: the audio files among `assets` (0 while "Show audio files" is off).
  var audio: Int64 = 0
  // #354: its Documents choice (MV_AI_DOCS_*), and its documents (not among
  // `assets`) and those read.
  var docs: UInt32 = 0
  var documents: Int64 = 0
  var documentsDone: Int64 = 0
  // docs/plans/index-watcher.md: new files are noticed as they land. False
  // when the watch could not start (a drive that refused it): then only the
  // walk every 15 minutes finds them. An older pack sends nothing: true.
  var watching = true
  var isPhotos: Bool { kind == "photos" }
}

struct Person: Identifiable, Equatable {
  let id: UInt64
  var name: String
  var faces: Int
  let coverFace: UInt64     // face_thumb(cover_face), cropped with coverBox
  let coverBox: [Double]
}

struct Face: Identifiable, Equatable {
  let id: UInt64
  let path: String
  let ptsMs: Int64
  let box: [Double]
}

/// What the status poll moves while indexing runs (up to 4 Hz), apart from
/// the model, as SearchStatus is (issue #192): only the rows that show it
/// re-render, not the whole Settings page with its folders and People grid.
@MainActor
final class ManagementStatus: ObservableObject {
  @Published fileprivate(set) var line = StatusLine()
  @Published fileprivate(set) var indexBytes: UInt64 = 0
  /// Evicted files in indexed folders not yet indexed, and the fetch's state.
  @Published fileprivate(set) var cloudLeft: UInt64 = 0
  @Published fileprivate(set) var cloudFetch: UInt32 = 0
  /// "Re-analyse faces" (docs/design/17 "People model"): the face model in use, and
  /// while a re-run goes, how far it is (assets analysed of all) and whether
  /// it is filing the faces into people at the end.
  @Published fileprivate(set) var peopleModel = ""
  @Published fileprivate(set) var rerun: (done: UInt64, total: UInt64)?
  @Published fileprivate(set) var settling = false
  /// #482: the model download's line (fetch_state), nil when there is none.
  @Published fileprivate(set) var fetch: FetchLine?
}

/// Re-renders `content` alone when the status moves.
private struct LiveStatus<Content: View>: View {
  @ObservedObject var live: ManagementStatus
  @ViewBuilder let content: (ManagementStatus) -> Content
  var body: some View { content(live) }
}

@MainActor
final class ManagementModel: ObservableObject {
  let table: AITable
  weak var chrome: MVAIChrome?

  /// The status line and the counters that move with it.
  let live = ManagementStatus()
  @Published private(set) var flags: UInt32 = 0
  /// #355: File types "Show audio files", as the host last sent it.
  @Published var audioFiles = false
  /// #354: File types "Show documents", as the host last sent it.
  @Published var documentFiles = false
  /// #354: Settings "Documents": 0 Off, 1 Words (the default), 2 Words and pages.
  @Published private(set) var docIndex: Int = 1
  /// The pack's PDFium loaded: PDFs can be read on this Mac.
  @Published private(set) var pdfAvailable = true
  @Published private(set) var compute: Int = 0
  @Published private(set) var quality: Int = 0
  /// Settings "Precision": 0 broader … 2 as calibrated … 4 stricter.
  @Published private(set) var precision: Int = 2
  /// #833 Settings "Sensitive content": off by default; 0 Low, 1 Standard, 2 High.
  @Published private(set) var sensitiveOn = false
  @Published private(set) var sensitiveLevel: Int = 1
  /// The loaded model can tell (an older pack's model cannot).
  @Published private(set) var sensitiveAvailable = false
  @Published private(set) var batteryPercent: Int = 30
  @Published private(set) var capBytes: Int64 = 0
  @Published private(set) var facesOn = false
  /// Settings → Photos Library → "Download iCloud videos to index them" (2026-10-05).
  @Published private(set) var icloudVideos = false
  /// Settings → Indexed folders → "Download iCloud Drive files to index them" (2026-10-05).
  @Published private(set) var cloudFiles = false
  /// Settings → Text in pictures → "Read text in photos" (#403, on by default).
  @Published private(set) var readText = true
  /// macOS can read text here (Vision); false leaves the switch off and says why.
  @Published private(set) var textAvailable = true
  /// "icloud" when the pack can fetch evicted iCloud Drive files here.
  @Published private(set) var cloudProvider = ""
  /// Why the last folder action did nothing, said under the list.
  @Published private(set) var rootError = ""
  @Published private(set) var coreMLAvailable = true
  /// Settings "Index videos for" (MV_AI_MEDIA_*: 1 Pictures, 2 Sound, 3 Both).
  @Published private(set) var videoIndex: Int = 1
  /// The Sound piece (ai-audio) is installed and loaded.
  @Published private(set) var audioReady = false
  /// #354 D3: the Documents piece (ai-docs) is loaded: document words also
  /// match by meaning, with this text model.
  @Published private(set) var docsReady = false
  @Published private(set) var docsModel = ""
  /// The sentence under "Index documents for": whether Words also matches by
  /// meaning, or that the Documents piece would add it ("" while Off).
  var docsMeaningHint: String {
    guard docIndex != 0 else { return "" }
    guard docsReady else { return " With the Documents piece, Words also matches by meaning." }
    return docsModel.isEmpty ? " Words also match by meaning." : " Words also match by meaning (\(docsModel))."
  }
  @Published private(set) var models: [(quality: Int, name: String)] = []
  /// #482: the model tiers and the one in force (settings "tiers", "tier").
  @Published private(set) var tiers = TierCatalogue()
  @Published private(set) var roots: [RootRow] = []
  var folderRoots: [RootRow] { roots.filter { !$0.isPhotos } }
  var photosRoot: RootRow? { roots.first { $0.isPhotos } }
  /// The pack has a Photos library source (macOS, issue #72).
  let photosSupported: Bool
  /// PhotoKit's answer, read when Settings shows and after the prompt.
  @Published private(set) var photosAccess: PHAuthorizationStatus = .notDetermined
  @Published private(set) var photosAdding = false
  @Published private(set) var people: [Person] = []
  /// Which people the grid shows (docs/design/17 "People in the open folder"): those
  /// with a face in the open folder, or in it and below (the default).
  /// Everyone shows only when no folder is open (owner, 2026-10-03: not a
  /// choice while one is). `.all` and `.photos` are never chosen here.
  @Published var peopleScope: SearchScope = .tree {
    didSet { if peopleScope != oldValue { reloadPeople() } }
  }
  /// The folder the viewer has open ("" none): the grid's scope folder.
  @Published private(set) var folder = ""
  @Published var confirming: Confirm?
  @Published var message = ""
  /// What the last People action did ("Merged 2 people into Sam."), shown in
  /// the People section itself: the top line is out of sight down there.
  @Published private(set) var peopleNote = ""
  /// Faces filed under nobody that are clear enough to name
  /// (unknown_faces_json "total"); 0 with a pack without the entry.
  @Published private(set) var unknownCount = 0
  /// The last grid merge's undo tokens while its "Undo" shows (~8 s).
  @Published private(set) var mergeUndo: [UInt64]?
  /// Pictures and Movies while no indexed folder covers them, worked out off
  /// the main thread with the roots (never in a view body).
  @Published private(set) var suggestedFolders: [SuggestedFolder] = []

  enum Confirm: Equatable {
    case clearIndex, removeRoot(UInt64), facesOff
  }

  private var timer: Timer?
  private var visible = 0
  /// people_json in flight; another request while it runs is folded into one
  /// more read after it (a face landing posts AI_PEOPLE for every face).
  private var peopleLoading = false
  private var peopleAgain = false
  /// faces_total and people as the last status saw them: a change reloads
  /// the grid even if an AI_PEOPLE event was missed.
  private var faceCounts: (UInt64, UInt32) = (0, 0)
  private var noteGeneration = 0
  /// The last rename's write, so the next one waits for it.
  private var renames: Task<Void, Never>?

  /// Settings → Import and export (docs/design/17 "Sharing an index").
  let transfer: IndexTransferModel
  /// A later MediaViewer window's reader (AITable.readOnly): the view shows
  /// only what works there — People and their photos — and says where the
  /// rest is.
  let readOnly: Bool

  init(table: AITable) {
    self.table = table
    readOnly = table.readOnly
    photosSupported = table.hasPhotos
    photosAccess = PhotosLibrary.status
    transfer = IndexTransferModel(table: table)
    transfer.changed = { [weak self] in
      guard let self else { return }
      self.reloadSettings()
      self.reloadRoots()
      self.reloadPeople()
      self.pollStatus()
    }
    reloadSettings()
    pollStatus()
  }

  var facesReady: Bool { flags & MV_AI_STATUS_FACES_READY != 0 }
  var modelsHeld: Bool { flags & MV_AI_STATUS_MODELS_HELD != 0 }

  func appeared() {
    visible += 1
    guard visible == 1 else { return }
    reloadSettings()
    photosAccess = PhotosLibrary.status  // it may have changed in System Settings
    reloadRoots()
    reloadPeople()
    pollStatus()
    timer = Timer.scheduledTimer(withTimeInterval: 0.25, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated { self?.pollStatus() }
    }
  }

  func disappeared() {
    visible = max(0, visible - 1)
    guard visible == 0 else { return }
    timer?.invalidate()
    timer = nil
  }

  func stop() {
    timer?.invalidate()
    timer = nil
    visible = 0
  }

  /// Events while Settings is not showing are dropped: appeared() reads
  /// everything again. People re-read on every face that landed while hidden
  /// was 70 ms of the pack's lock twice a second at 36 k faces (2026-10-06).
  func statusChanged() {
    guard visible > 0 else { return }
    pollStatus()
  }

  private func pollStatus() {
    guard let s = table.status() else { return }
    let live = self.live
    if s.index_bytes != live.indexBytes { live.indexBytes = s.index_bytes }
    if s.flags != flags {
      let facesChanged = (s.flags ^ flags) & (MV_AI_STATUS_FACES_READY | MV_AI_STATUS_FACES_ON) != 0
      let audioChanged = (s.flags ^ flags) & MV_AI_STATUS_AUDIO_READY != 0
      let docsChanged = (s.flags ^ flags) & MV_AI_STATUS_DOCS_READY != 0
      let tierChanged = (s.flags ^ flags) & (MV_AI_STATUS_TIER_UNCHOSEN | MV_AI_STATUS_FETCHING) != 0
      flags = s.flags
      // The People, Sound or Documents piece came or went (installed, removed,
      // or the opt-in flipped), or a tier was chosen or finished arriving:
      // the view follows now, not at the next start.
      if facesChanged || audioChanged || docsChanged || tierChanged { reloadSettings() }
      if facesChanged { reloadPeople() }
    }
    if s.faces_total != faceCounts.0 || s.people != faceCounts.1 {
      faceCounts = (s.faces_total, s.people)
      if facesReady { reloadPeople() }
    }
    let model = withUnsafeBytes(of: s.people_model_utf8) { raw in
      String(decoding: raw.prefix(while: { $0 != 0 }), as: UTF8.self)
    }
    if model != live.peopleModel { live.peopleModel = model }
    let running = s.flags & MV_AI_STATUS_PEOPLE_RERUN != 0
    let next = running ? (done: s.people_scan_done, total: s.people_scan_total) : nil
    if next?.done != live.rerun?.done || next?.total != live.rerun?.total { live.rerun = next }
    let filing = s.flags & MV_AI_STATUS_PEOPLE_SETTLING != 0
    if filing != live.settling { live.settling = filing }
    let line = StatusLine(s)
    if line != live.line { live.line = line }
    if s.cloud_files_left != live.cloudLeft { live.cloudLeft = s.cloud_files_left }
    if s.cloud_fetch != live.cloudFetch { live.cloudFetch = s.cloud_fetch }
    let fetch = FetchLine.from(s)
    if fetch != live.fetch { live.fetch = fetch }
    transfer.poll()
  }

  func setPaused(_ paused: Bool) {
    _ = table.a.pause?(table.ctx, paused ? 1 : 0)
    pollStatus()
  }

  /// "Index anyway" while paused on battery: until the Mac is next on power.
  func indexAnyway() {
    table.indexAnyway()
    pollStatus()
  }

  // MARK: settings

  func reloadSettings() {
    guard let raw = table.json({ table.a.settings_json?(table.ctx, $0, $1, $2) ?? MV_ERR_INVALID_ARG }),
          let obj = parseJSON(raw) as? [String: Any] else { return }
    compute = Int(int64(obj["compute"]))
    quality = Int(int64(obj["quality"]))
    precision = obj["precision"] == nil ? 2 : min(4, max(0, Int(int64(obj["precision"]))))
    sensitiveOn = obj["sensitive"] as? Bool ?? false
    sensitiveLevel = obj["sensitive_level"] == nil ? 1 : min(2, max(0, Int(int64(obj["sensitive_level"]))))
    sensitiveAvailable = obj["sensitive_available"] as? Bool ?? false
    batteryPercent = Int(int64(obj["pause_on_battery_percent"]))
    capBytes = int64(obj["index_cap_bytes"])
    facesOn = obj["faces"] as? Bool ?? false
    icloudVideos = obj["icloud_videos"] as? Bool ?? false
    cloudFiles = obj["cloud_files"] as? Bool ?? false
    readText = obj["read_text"] as? Bool ?? true
    textAvailable = obj["text_available"] as? Bool ?? true
    cloudProvider = obj["cloud_provider"] as? String ?? ""
    coreMLAvailable = (obj["available"] as? [String: Any])?["coreml"] as? Bool ?? false
    let index = Int(int64(obj["video_index"]))
    videoIndex = index == 0 ? Int(MV_AI_MEDIA_PICTURES) : index
    audioReady = obj["audio_ready"] as? Bool ?? false
    docIndex = obj["doc_index"] == nil ? 1 : min(2, max(0, Int(int64(obj["doc_index"]))))
    pdfAvailable = obj["pdf_available"] as? Bool ?? true
    docsReady = obj["docs_ready"] as? Bool ?? false
    docsModel = obj["docs_model"] as? String ?? ""
    models = (obj["models"] as? [[String: Any]] ?? []).map {
      (quality: Int(int64($0["quality"])), name: $0["name"] as? String ?? "")
    }
    let catalogue = TierCatalogue(settings: obj, raw: raw)
    if catalogue != tiers { tiers = catalogue }
  }

  /// The Models row's sentence: the tier's models, or why to choose one.
  var tierDetail: String {
    guard let tier = tiers.tier(tiers.chosen) else {
      return "Choose the models Local search uses on this Mac. Nothing is downloaded until you do."
    }
    let line = tier.modelsLine
    return line.isEmpty ? tier.forLine : line
  }

  /// The download row's button: Cancel (kept, to resume), Try again, Resume.
  func fetchAction(_ action: FetchLine.Action) {
    switch action {
    case .cancel: table.setSetting("fetch_cancel", "1")
    case .retry, .resume: table.setSetting("fetch_retry", "1")
    case .none: return
    }
    pollStatus()
  }

  func set(_ key: String, _ value: Int64) {
    table.setSetting(key, String(value))
    reloadSettings()
    pollStatus()
  }

  /// Settings "Precision": read by each search as it starts, so the open
  /// search answers again at once; nothing is re-indexed.
  func setPrecision(_ level: Int) {
    let clamped = min(4, max(0, level))
    guard clamped != precision else { return }
    set("precision", Int64(clamped))
    chrome?.precisionChanged()
  }

  /// #833 "Forget my choices": every "This isn't sensitive" and "Blur this
  /// one" goes; the model's own judgement stays.
  func forgetSensitiveMarks() {
    table.setSetting("sensitive_forget", "1")
    reloadSettings()
  }

  /// Settings "Index videos for". Sound and Both need the Sound piece loaded:
  /// the control disables them, and this refuses them as well.
  func setVideoIndex(_ media: Int) {
    guard media == Int(MV_AI_MEDIA_PICTURES) || (audioReady && (media == Int(MV_AI_MEDIA_SOUND) ||
                                                                 media == Int(MV_AI_MEDIA_BOTH))) else {
      return
    }
    set("video_index", Int64(media))
  }

  /// #354: Settings "Documents". Off drops the text of every folder that
  /// follows it; Words reads them again; Words and pages (D2) also pictures
  /// their pages, and leaving it drops those pictures.
  func setDocIndex(_ level: Int) {
    guard (0...2).contains(level), level != docIndex else { return }
    set("doc_index", Int64(level))
    reloadRoots()
  }

  func modelName(_ q: Int) -> String { models.first(where: { $0.quality == q })?.name ?? "" }

  // MARK: roots

  func reloadRoots() {
    guard visible > 0 else { return }  // appeared() reads them
    let t = table
    Task.detached {
      let json = t.json { t.a.roots_json?(t.ctx, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      let rows: [RootRow] = (parseJSON(json) as? [[String: Any]] ?? []).map {
        RootRow(id: UInt64(clamping: int64($0["id"])), path: $0["path"] as? String ?? "",
                recursive: $0["recursive"] as? Bool ?? false, enabled: $0["enabled"] as? Bool ?? true,
                assets: int64($0["assets"]), done: int64($0["done"]), bytes: int64($0["bytes"]),
                media: UInt32(clamping: int64($0["media"])),
                kind: $0["kind"] as? String ?? "folder", access: $0["access"] as? String ?? "",
                unavailable: int64($0["unavailable"]), scanning: $0["scanning"] as? Bool ?? false,
                cloudOnly: int64($0["cloud_only"]),
                unreadable: $0["error"] as? String == "unreadable", lastScan: int64($0["last_scan"]),
                held: $0["held"] as? Bool ?? false, audio: int64($0["audio"]),
                docs: UInt32(clamping: int64($0["docs"])), documents: int64($0["documents"]),
                documentsDone: int64($0["documents_done"]), watching: $0["watching"] as? Bool ?? true)
      }
      let suggested = Self.suggestions(t)
      await MainActor.run {
        if rows != self.roots { self.roots = rows }
        if suggested != self.suggestedFolders { self.suggestedFolders = suggested }
        // docs/design/26: the library is "added" while it is a root of the index.
        PhotosLibrary.setAdded(rows.contains { $0.isPhotos })
      }
    }
  }

  /// Pause / Resume. The write takes the engine's lock, which the indexer
  /// may hold: on a worker, never the main thread (issue #192).
  func setRootEnabled(_ id: UInt64, _ on: Bool) {
    let t = table
    Task.detached {
      _ = t.a.root_set_enabled?(t.ctx, id, on ? 1 : 0)
      await MainActor.run { self.reloadRoots() }
    }
  }

  /// Per folder: Default / Pictures / Sound / Both (root_set_media).
  func setRootMedia(_ id: UInt64, _ media: UInt32) {
    guard table.has(\mv_ai_api.root_set_media), media & MV_AI_MEDIA_SOUND == 0 || audioReady else { return }
    _ = table.a.root_set_media?(table.ctx, id, media)
    reloadRoots()
    pollStatus()
  }

  /// #354, per folder: Default / Off / Words / Words and pages (root_set_documents; an older
  /// pack has none, and the menu is not shown).
  func setRootDocuments(_ id: UInt64, _ docs: UInt32) {
    guard table.has(\mv_ai_api.root_set_documents) else { return }
    _ = table.a.root_set_documents?(table.ctx, id, docs)
    reloadRoots()
    pollStatus()
  }

  func rescan(_ id: UInt64) {
    _ = table.a.root_rescan?(table.ctx, id)
    reloadRoots()
  }

  /// Issue #299: a root held since start (left unfinished last session) goes
  /// on from its last committed frame, as the launch notice's Resume does.
  func resumeHeld(_ id: UInt64) {
    table.setSetting("resume_root", String(id))
    reloadRoots()
    pollStatus()
  }

  func removeRoot(_ id: UInt64) {
    confirming = nil
    // Gone from the list at once; the rows are deleted on a worker.
    roots.removeAll { $0.id == id }
    let t = table
    Task.detached {
      t.call { t.a.root_remove?(t.ctx, id) }
      await MainActor.run {
        self.reloadRoots()
        self.pollStatus()
      }
    }
  }

  /// Always with its subfolders (owner 2026-10-03).
  func addFolder() {
    let panel = NSOpenPanel()
    panel.canChooseDirectories = true
    panel.canChooseFiles = false
    panel.prompt = "Index"
    guard panel.runModal() == .OK, let url = panel.url else { return }
    indexFolder(url.path)
  }

  /// Remembers a folder and its subfolders; says why when that did nothing
  /// (2026-10-05: a silent refusal looked like indexing that never ran).
  func indexFolder(_ path: String) {
    var root: UInt64 = 0
    let st = table.call { table.a.index_folder?(table.ctx, path, 1, &root) ?? MV_ERR_INVALID_ARG }
    switch st {
    case MV_OK: rootError = ""
    case MV_ERR_BUSY: rootError = "An import is running. Try again when it finishes."
    case MV_ERR_INVALID_ARG: rootError = "That isn't a folder on this Mac."
    default: rootError = "That didn't work. Try again, or pick the folder another way."
    }
    reloadRoots()
    pollStatus()
  }

  /// Pictures and Movies in the home folder, while no indexed folder covers
  /// them: offered under the list, never added unasked (2026-10-05).
  struct SuggestedFolder: Identifiable, Equatable, Sendable {
    let name: String
    let path: String
    var id: String { path }
  }

  /// [worker-thread]: a file-system check and a read of the index per folder.
  nonisolated private static func suggestions(_ t: AITable) -> [SuggestedFolder] {
    let fm = FileManager.default
    var out: [SuggestedFolder] = []
    for (name, dir) in [("Pictures", FileManager.SearchPathDirectory.picturesDirectory),
                        ("Movies", FileManager.SearchPathDirectory.moviesDirectory)] {
      guard let url = fm.urls(for: dir, in: .userDomainMask).first,
            fm.fileExists(atPath: url.path) else { continue }
      var state: UInt32 = 0
      guard t.a.folder_coverage?(t.ctx, url.path, &state) == MV_OK, state == 0 else { continue }
      out.append(SuggestedFolder(name: name, path: url.path))
    }
    return out
  }

  /// Settings → Photos Library → Add: the system's prompt (only here, only
  /// from this click), then the pack remembers the library and indexes it.
  func addPhotosLibrary() {
    guard photosSupported, !photosAdding else { return }
    photosAdding = true
    Task { @MainActor in
      let answer = await PhotosLibrary.requestAccess()
      photosAccess = answer
      if answer == .authorized || answer == .limited {
        var root: UInt64 = 0
        let st = table.call { table.a.index_photos_library?(table.ctx, &root) ?? MV_ERR_INVALID_ARG }
        if st != MV_OK { note("The Photos library could not be added.") }
      }
      photosAdding = false
      reloadRoots()
      pollStatus()
    }
  }

  func clearIndex() {
    confirming = nil
    message = "Clearing the search index…"
    let t = table
    Task.detached {
      // It waits for the indexer to stop (seconds): never on the main thread.
      let ok = t.call { t.a.clear_index?(t.ctx) } == MV_OK
      await MainActor.run {
        self.message = ok ? "The search index was cleared. Thumbnails were kept." : "The index could not be cleared."
        self.reloadRoots()
        self.pollStatus()
      }
    }
  }

  // MARK: people (PR 24)

  func setFaces(_ on: Bool) {
    if !on {
      confirming = .facesOff
      return
    }
    _ = table.a.faces_enable?(table.ctx, 1)
    reloadSettings()
    pollStatus()
  }

  func facesOffConfirmed() {
    confirming = nil
    people = []
    message = "Deleting face data…"
    let t = table
    Task.detached {
      let ok = t.call { t.a.faces_enable?(t.ctx, 0) } == MV_OK
      await MainActor.run {
        self.message = ok ? "All face data was deleted." : "Face data could not be deleted."
        self.reloadSettings()
        self.pollStatus()
      }
    }
  }

  /// The viewer opened `dir`: the grid follows it (read again only while
  /// Settings is showing; appeared() reads on its own).
  func folderChanged(_ dir: String) {
    guard dir != folder else { return }
    folder = dir
    // A folder is open: its people, never everyone (a scope from before this
    // rule, or a stray .all, reads as + Subfolders).
    if !dir.isEmpty, peopleScope == .all { peopleScope = .tree }
    if visible > 0 { reloadPeople() }
  }

  /// The grid's scope as the pack takes it: nil / ALL when no folder is open.
  var peopleScopeDir: String? { folder.isEmpty || peopleScope == .all ? nil : folder }
  var peopleScopeValue: UInt32 { peopleScopeDir == nil ? SearchScope.all.rawValue : peopleScope.rawValue }
  /// "Photos" (the open folder's name) for the scope control.
  var folderName: String {
    let leaf = (folder as NSString).lastPathComponent
    return leaf.isEmpty ? folder : leaf
  }

  func reloadPeople() {
    guard visible > 0 else { return }  // appeared() reads them
    guard facesOn else {
      if !people.isEmpty { people = [] }
      if unknownCount != 0 { unknownCount = 0 }
      return
    }
    if peopleLoading {
      peopleAgain = true
      return
    }
    peopleLoading = true
    let t = table
    let dir = peopleScopeDir
    let scope = peopleScopeValue
    Task.detached {
      // A pack from before people_in_json was appended shows everyone.
      let json = t.json { out, cap, needed in
        if let dir, let scoped = t.a.people_in_json {
          return scoped(t.ctx, dir, scope, out, cap, needed)
        }
        return t.a.people_json?(t.ctx, out, cap, needed) ?? MV_ERR_INVALID_ARG
      }
      let list: [Person] = (parseJSON(json) as? [[String: Any]] ?? []).map {
        Person(id: UInt64(clamping: int64($0["id"])), name: $0["name"] as? String ?? "",
               faces: Int(int64($0["faces"])), coverFace: UInt64(clamping: int64($0["cover_face"])),
               coverBox: ($0["cover_box"] as? [NSNumber] ?? []).map { $0.doubleValue })
      }
      // "Unknown faces (N)": the count only (one row asked for).
      let unknown = UnknownPage.parse(t.unknownFacesJSON(offset: 0, limit: 1))?.total ?? 0
      await MainActor.run {
        self.applyPeople(list)
        if self.unknownCount != unknown { self.unknownCount = unknown }
        guard self.peopleAgain else {
          self.peopleLoading = false
          return
        }
        // While faces stream in: at most two reads a second.
        self.peopleAgain = false
        Task { @MainActor in
          try? await Task.sleep(nanoseconds: 500_000_000)
          self.peopleLoading = false
          self.reloadPeople()
        }
      }
    }
  }

  /// The grid's list, as a read of the index returned it (the bench seeds
  /// 200 people through this too).
  func applyPeople(_ list: [Person]) {
    if list != people { people = list }
  }

  /// A line under People that clears itself after a few seconds (a merge's,
  /// with its Undo, after `seconds`).
  func note(_ text: String, seconds: Double = 5, undo: [UInt64]? = nil) {
    noteGeneration &+= 1
    let g = noteGeneration
    peopleNote = text
    mergeUndo = undo
    Task { @MainActor in
      try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
      if self.noteGeneration == g {
        self.peopleNote = ""
        self.mergeUndo = nil
      }
    }
  }

  /// The grid's "Undo" after a merge: each merge put back, the last first.
  func undoGridMerge() {
    guard let tokens = mergeUndo else { return }
    mergeUndo = nil
    Task {
      let ok = await undo(.merge(tokens))
      note(ok ? "Merge undone." : "That merge can no longer be undone.")
    }
  }

  /// A card's "Merge into…": the named people and the most-seen ones, not
  /// everyone. A context menu is built with its card's body, and 2,000
  /// entries on each card made every card cost as much as the whole list.
  /// Anyone else is a drag, or ⌘-click and "Merge into…", away.
  func mergeTargets(for person: Person) -> [Person] {
    var out: [Person] = []
    for (i, p) in people.enumerated() where p.id != person.id {
      guard !p.name.isEmpty || i < ManagementView.peopleShown else { continue }
      out.append(p)
      if out.count >= 60 { break }
    }
    return out
  }

  func displayName(_ p: Person) -> String {
    p.name.isEmpty ? "Unnamed (\(p.faces == 1 ? "1 photo" : "\(p.faces) photos"))" : p.name
  }

  /// The card shows the name now; the row is written on a worker, as merge
  /// and reject are (person_rename takes the engine's lock; issue #192).
  func rename(_ id: UInt64, _ name: String) {
    let cover = people.first(where: { $0.id == id })?.coverFace ?? 0
    if let i = people.firstIndex(where: { $0.id == id }) { people[i].name = name }
    let t = table
    let previous = renames
    // One after another: two quick renames land in the order they were typed.
    renames = Task.detached {
      await previous?.value
      // The cover the user saw while naming becomes one of theirs.
      let ok = (t.personRenameCover(id, name, cover: cover) ?? t.call { t.a.person_rename?(t.ctx, id, name) }) == MV_OK
      if !ok {
        await MainActor.run {
          self.note("The name could not be saved. Try again.")
          self.reloadPeople()
        }
      }
    }
  }

  func merge(into: UInt64, from: UInt64) { merge(into: into, from: [from]) }

  /// Several people are one: their faces move to `into`, which keeps its name
  /// (or takes the first name among them if it has none, as faces_db does).
  /// The grid changes now; the rows are rewritten on a worker.
  func merge(into: UInt64, from ids: [UInt64]) {
    let from = ids.filter { $0 != into }
    guard !from.isEmpty, let i = people.firstIndex(where: { $0.id == into }) else { return }
    let moved = people.filter { from.contains($0.id) }
    // The covers on screen: the faces the user judged by (person_merge_covers).
    let coverInto = people[i].coverFace
    let covers = Dictionary(moved.map { ($0.id, $0.coverFace) }, uniquingKeysWith: { a, _ in a })
    if people[i].name.isEmpty, let named = moved.first(where: { !$0.name.isEmpty }) {
      people[i].name = named.name
    }
    people[i].faces += moved.reduce(0) { $0 + $1.faces }
    let name = people[i].name.isEmpty ? "one person" : people[i].name
    people.removeAll { from.contains($0.id) }
    let text = moved.count == 1 ? "Merged into \(name)." : "Merged \(moved.count + 1) people into \(name)."
    note(text)
    let t = table
    Task.detached {
      var tokens: [UInt64] = []
      let failed = from.map { f -> mv_status in
        if let r = t.personMergeCovers(into: into, from: f, coverInto: coverInto, coverFrom: covers[f] ?? 0) {
          if r.status == MV_OK && r.undo != 0 { tokens.append(r.undo) }
          return r.status
        }
        return t.call { t.a.person_merge?(t.ctx, into, f) }
      }.contains { $0 != MV_OK }
      let undo = tokens
      await MainActor.run {
        if failed {
          self.note("Some faces could not be merged. Try again.")
        } else if !undo.isEmpty && t.canMergeUndo && self.peopleNote == text {
          self.note(text, seconds: 8, undo: undo)
        }
        self.reloadPeople()
      }
    }
  }

  func faces(of person: UInt64) async -> [Face] {
    let t = table
    return await Task.detached {
      let json = t.json { t.a.person_faces_json?(t.ctx, person, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      return (parseJSON(json) as? [[String: Any]] ?? []).map {
        Face(id: UInt64(clamping: int64($0["face"])), path: $0["path"] as? String ?? "",
             ptsMs: ($0["pts_ms"] as? NSNumber)?.int64Value ?? -1,
             box: ($0["box"] as? [NSNumber] ?? []).map { $0.doubleValue })
      }
    }.value
  }

  // ---- correcting people (2026-11-02, docs/design/17 "Correcting people") ----
  // Every call below is [worker-thread]: each runs detached, never here.

  var canAssign: Bool { table.canAssign }
  var canPin: Bool { table.canPin }
  var canUnknown: Bool { table.canUnknown }
  var canSuggest: Bool { table.canSuggest }
  var canMergeCovers: Bool { table.canMergeCovers }
  var canRejectJSON: Bool { table.canRejectJSON }

  /// A person's sheet: person_review_json (doubtful first), or person_faces_json
  /// from an older pack (`detailed` false: no doubt, pins or quality to show).
  func review(of person: UInt64) async -> (faces: [ReviewFace], detailed: Bool) {
    let t = table
    return await Task.detached {
      if let faces = ReviewFace.parseReview(t.personReviewJSON(person)) { return (faces, true) }
      let json = t.json { t.a.person_faces_json?(t.ctx, person, $0, $1, $2) ?? MV_ERR_INVALID_ARG }
      return (ReviewFace.parsePlain(json), false)
    }.value
  }

  /// "Move to…" / "Yes": the faces become `person`'s. False when it failed.
  func assign(_ faces: [UInt64], to person: UInt64, pin: Bool) async -> Bool {
    let t = table
    return await Task.detached { t.facesAssign(faces, to: person, pin: pin) == MV_OK }.value
  }

  /// "Yes, this is <name>" (true) / "Unpin" (false).
  func pin(_ faces: [UInt64], _ pinned: Bool) async -> Bool {
    let t = table
    return await Task.detached { t.facesPin(faces, pinned) == MV_OK }.value
  }

  /// "Not this person", and where the faces went: nil from an older pack
  /// (face_reject one at a time, which says nothing) or when it failed.
  func rejectReporting(_ faces: [UInt64]) async -> RejectOutcome? {
    guard !faces.isEmpty else { return nil }
    let t = table
    return await Task.detached { () -> RejectOutcome? in
      if t.canRejectJSON { return RejectOutcome.parse(t.facesRejectJSON(faces)) }
      for face in faces { t.call { t.a.face_reject?(t.ctx, face) } }
      return nil
    }.value
  }

  /// "Might also be <name>": empty without the entry.
  func suggestions(for person: UInt64, limit: UInt32 = 12) async -> PersonSuggestions {
    let t = table
    return await Task.detached { PersonSuggestions.parse(t.personSuggestJSON(person, limit: limit)) }.value
  }

  /// A page of unknown faces; nil without the entry or when it failed.
  func unknownFaces(offset: Int, limit: Int = 60) async -> UnknownPage? {
    let t = table
    return await Task.detached {
      UnknownPage.parse(t.unknownFacesJSON(offset: UInt32(clamping: offset), limit: UInt32(clamping: limit)))
    }.value
  }

  /// A suggested person merged into this one, with both covers on screen;
  /// the undo token (nil: it failed; 0: merged, nothing to undo with).
  func mergeCovers(into: UInt64, from: UInt64, coverInto: UInt64, coverFrom: UInt64) async -> UInt64? {
    let t = table
    return await Task.detached { () -> UInt64? in
      if let r = t.personMergeCovers(into: into, from: from, coverInto: coverInto, coverFrom: coverFrom) {
        return r.status == MV_OK ? r.undo : nil
      }
      return t.call { t.a.person_merge?(t.ctx, into, from) } == MV_OK ? 0 : nil
    }.value
  }

  /// Puts the last action back. False when any of it failed.
  func undo(_ action: PeopleUndo) async -> Bool {
    let t = table
    let ok = await Task.detached { () -> Bool in
      switch action {
      case .assign(let groups):
        return groups.map { t.facesAssign($0.faces, to: $0.person, pin: $0.pin, undo: true) == MV_OK }
          .allSatisfy { $0 }
      case .merge(let tokens):
        return tokens.reversed().map { t.personMergeUndo($0) == MV_OK }.allSatisfy { $0 }
      case .pin(let faces, let pinned):
        return t.facesPin(faces, pinned) == MV_OK
      }
    }.value
    reloadPeople()
    return ok
  }

  /// A pack built before person_refine was appended has no "Refine faces".
  var canRefine: Bool { table.has(\mv_ai_api.person_refine) }

  /// "Refine faces" (docs/design/17 "People refinement"): the pack re-checks this
  /// person's faces and files the misplaced ones out. Only ever on request.
  /// How many left the person; nil when it could not run.
  func refine(_ person: UInt64) async -> UInt32? {
    guard canRefine else { return nil }
    let t = table
    let removed: UInt32? = await Task.detached {
      var n: UInt32 = 0
      return t.call { t.a.person_refine?(t.ctx, person, &n) } == MV_OK ? n : nil
    }.value
    reloadPeople()
    return removed
  }

  /// Refine in detail: a look, then Apply (person_refine_json).
  var canRefineDetail: Bool { table.canRefineDetail }

  /// person_refine_json: with `dry` a look (nothing changes), else the real
  /// run, which reloads the grid. Nil when it could not run.
  func refineDetail(_ person: UInt64, dry: Bool) async -> RefineAnswer? {
    let t = table
    let answer = await Task.detached { RefineAnswer.parse(t.personRefineJSON(person, dry: dry)) }.value
    if !dry { reloadPeople() }
    return answer
  }

  /// Merge duplicates in detail: a look, then Apply (people_dedupe_json).
  var canDedupeDetail: Bool { table.canDedupeDetail }

  /// people_dedupe_json: with `dry` a look (nothing changes), else the real
  /// run, which reloads the grid. Nil when it could not run.
  func dedupeDetail(dry: Bool) async -> DedupePlan? {
    let t = table
    let plan = await Task.detached { DedupePlan.parse(t.peopleDedupeJSON(dry: dry)) }.value
    if !dry { reloadPeople() }
    return plan
  }

  /// A pack built before people_dedupe was appended has no "Merge duplicates".
  var canDedupe: Bool { table.has(\mv_ai_api.people_dedupe) }

  /// "Merge duplicates" (docs/design/17 "Merge duplicates"): the pack re-checks
  /// every face, then merges people who are the same person. Only ever on
  /// request. People merged away and faces moved; nil when it could not run.
  func mergeDuplicates() async -> (merged: UInt32, moved: UInt32)? {
    guard canDedupe else { return nil }
    let t = table
    let result: (UInt32, UInt32)? = await Task.detached {
      var merged: UInt32 = 0, moved: UInt32 = 0
      return t.call { t.a.people_dedupe?(t.ctx, &merged, &moved) } == MV_OK ? (merged, moved) : nil
    }.value
    reloadPeople()
    return result.map { (merged: $0.0, moved: $0.1) }
  }

  /// A pack built before people_reanalyse was appended has no re-run.
  var canReanalyse: Bool { table.has(\mv_ai_api.people_reanalyse) }

  /// "Re-analyse faces": every photo and clip through the People pass again
  /// with the face model the pack has now. The user's people carry over;
  /// progress arrives in the status poll.
  func reanalyse() {
    guard canReanalyse else { return }
    let t = table
    Task.detached {
      let ok = t.call { t.a.people_reanalyse?(t.ctx) } == MV_OK
      await MainActor.run {
        if !ok { self.note("Faces could not be re-analysed. Try again.") }
        self.pollStatus()
      }
    }
  }

  /// "Not this person" for each face, then one reload.
  func reject(_ faces: [UInt64]) {
    guard !faces.isEmpty else { return }
    let t = table
    Task.detached {
      for face in faces { t.call { t.a.face_reject?(t.ctx, face) } }
      await MainActor.run { self.reloadPeople() }
    }
  }

  func split(_ faces: [UInt64]) {
    guard !faces.isEmpty else { return }
    let t = table
    Task.detached {
      var person: UInt64 = 0
      t.call { faces.withUnsafeBufferPointer { t.a.face_split?(t.ctx, $0.baseAddress, UInt32($0.count), &person) } }
      await MainActor.run { self.reloadPeople() }
    }
  }

  /// A person's photos, in the gallery (Settings closes as it opens). The
  /// search takes a moment: the card says so, and says if nothing came back.
  @Published private(set) var opening: UInt64?

  func showPhotos(of person: Person) {
    guard let chrome, opening == nil else { return }
    opening = person.id
    let name = person.name.isEmpty ? "this person" : person.name
    chrome.showPerson(id: person.id, name: person.name, scope: peopleScope, folder: folder) { [weak self] outcome in
      guard let self else { return }
      self.opening = nil
      switch outcome {
      case .opened: break
      case .nothing: self.note("No photos of \(name) are indexed yet.")
      case .failed: self.note("Photos of \(name) could not be opened. Try again.")
      }
    }
  }
}

/// Settings "Precision": a five-step slider, Broader … Stricter, the middle
/// the calibrated rule. The arrow keys step it (the slider's own keyboard).
struct PrecisionControl: View {
  let level: Int
  let changed: (Int) -> Void

  private static let names = ["Broadest", "Broader", "Balanced", "Stricter", "Strictest"]

  var body: some View {
    HStack(spacing: 8) {
      Text("Broader").font(AITheme.font(11)).foregroundStyle(AITheme.body)
      Slider(value: Binding(get: { Double(level) }, set: { changed(Int($0.rounded())) }),
             in: 0...4, step: 1) {
        Text("Precision")
      }
      .labelsHidden()
      .accessibilityValue(Self.names[min(4, max(0, level))])
      Text("Stricter").font(AITheme.font(11)).foregroundStyle(AITheme.body)
    }
  }
}

struct ManagementView: View {
  @ObservedObject var model: ManagementModel
  @Environment(\.accessibilityReduceMotion) private var reduceMotion
  @State private var openPerson: Person?
  /// "Show all … people": every person, in a sheet whose grid is lazy.
  @State private var allPeople = false

  var body: some View {
    if model.readOnly {
      readerBody
    } else {
      fullBody
    }
  }

  /// In a later window: nothing that changes the index or a setting (indexing,
  /// pause, compute, precision, folders, Clear, export / import, the People
  /// switch, re-analyse, naming and merging). People's grid stays, to open a
  /// person's photos.
  static let readerNote = "Indexing and Local search settings are in the first MediaViewer window you opened. "
    + "Search works here too, and new results appear within a few seconds."

  private var readerBody: some View {
    VStack(alignment: .leading, spacing: 10) {
      HStack(alignment: .firstTextBaseline, spacing: 8) {
        Image(systemName: "info.circle").foregroundStyle(AITheme.body)
        Text(Self.readerNote)
          .font(AITheme.font(13)).foregroundStyle(AITheme.body)
          .fixedSize(horizontal: false, vertical: true)
      }
      .padding(12)
      .frame(maxWidth: .infinity, alignment: .leading)
      .background(RoundedRectangle(cornerRadius: AITheme.radius(8)).fill(AITheme.surface))
      .overlay(RoundedRectangle(cornerRadius: AITheme.radius(8)).stroke(AITheme.hairline, lineWidth: 1))
      if model.facesOn && model.facesReady {
        section("People") {
          PeopleGrid(model: model, open: { _ in }, limit: Self.peopleShown, showAll: { allPeople = true })
        }
      }
    }
    .frame(maxWidth: .infinity, alignment: .leading)
    .onAppear { model.appeared() }
    .onDisappear { model.disappeared() }
    .sheet(isPresented: $allPeople) {
      AllPeopleSheet(model: model) { allPeople = false }
    }
  }

  private var fullBody: some View {
    VStack(alignment: .leading, spacing: 10) {
      if model.modelsHeld {
        VStack(alignment: .leading, spacing: 8) {
          Text("Search and indexing have not started, so the models stay unloaded. Folders and these settings are saved.")
            .font(AITheme.font(12)).foregroundStyle(AITheme.body)
            .fixedSize(horizontal: false, vertical: true)
          Button("Start indexing") { model.set("start", 1) }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(RoundedRectangle(cornerRadius: AITheme.radius(8)).fill(AITheme.surface))
        .overlay(RoundedRectangle(cornerRadius: AITheme.radius(8)).stroke(AITheme.hairline, lineWidth: 1))
      }
      if !model.modelsHeld {
        LiveStatus(live: model.live) { live in
          StatusPill(line: live.line, onIndexAnyway: { model.indexAnyway() }) { model.setPaused($0) }
          if !live.line.sound.isEmpty && live.line.stages.isEmpty {
            // "Sound: 12 of 40 clips · Speech: 8 of 40" once it is done; while a
            // pass runs, the pill's stages say it.
            Label(live.line.sound, systemImage: "speaker.wave.2")
              .font(AITheme.font(12)).foregroundStyle(AITheme.body)
              .contentTransition(.numericText())
          }
        }
      }
      if !model.message.isEmpty {
        Text(model.message).font(AITheme.font(12)).foregroundStyle(AITheme.body)
      }
      // #482: the model tier, and its download while it arrives.
      if !model.tiers.isEmpty {
        section("Models") {
          row("Models — \(model.tiers.chosenTitle)", detail: model.tierDetail) {
            Button("Change…") { model.chrome?.showTierPickerFromSettings() }
          }
          LiveStatus(live: model.live) { live in
            if let fetch = live.fetch { fetchRow(fetch) }
          }
        }
      }
      section("Compute") {
        row("Where search runs",
            detail: "Auto uses Core ML (the Neural Engine and GPU) when it is faster than the CPU, and falls back on its own. Changing it does not re-index.") {
          Picker("Compute", selection: Binding(get: { model.compute }, set: { model.set("compute", Int64($0)) })) {
            Text("Auto").tag(Int(MV_AI_COMPUTE_AUTO.rawValue))
            Text("Core ML").tag(Int(MV_AI_COMPUTE_COREML.rawValue)).disabled(!model.coreMLAvailable)
            Text("CPU only").tag(Int(MV_AI_COMPUTE_CPU_ONLY.rawValue))
          }
          .pickerStyle(.menu).frame(width: 160)
        }
        // No "Search quality" picker (owner, 2026-09-28: one scale, not
        // two): the engine's Auto picks the larger model where Core ML runs
        // it quickly, the smaller one on CPU only. A Fast or High chosen
        // before stays as it was, said here with a way back to Auto; nothing
        // rewrites it behind the person's back.
        if model.flags & MV_AI_STATUS_SMALL_FALLBACK != 0 && model.quality == Int(MV_AI_QUALITY_AUTO.rawValue) {
          // Auto runs the small model where Core ML failed the large one here
          // (2026-10-05); trying again forgets that and re-indexes if it passes.
          LiveStatus(live: model.live) { live in
            row("Search model",
                detail: "Using the smaller model: the larger one failed on Core ML on this Mac"
                  + (live.line.help.isEmpty ? "." : " (\(live.line.help)).")
                  + " Trying again prepares it in the background, which can take several minutes, "
                  + "and re-indexes your library with it if it works.") {
              Button("Try the larger model again") { model.set("retry_large", 1) }
            }
          }
        }
        if model.quality != Int(MV_AI_QUALITY_AUTO.rawValue) {
          row("Search model", detail: legacyQualityDetail) {
            Button("Use Auto") { model.set("quality", Int64(MV_AI_QUALITY_AUTO.rawValue)) }
          }
        }
      }
      section("Search") {
        row("Precision",
            detail: "How closely a result must match what you type. Stricter shows only close matches and says “nothing found” rather than a near miss (a plane for “helicopter”); Broader shows more, including looser matches.") {
          PrecisionControl(level: model.precision) { model.setPrecision($0) }
            .frame(width: 240)
        }
      }
      // #833: off until turned on here; no offer or prompt anywhere else
      // (owner call 2026-12-14). Wording counts nothing and names nothing.
      section("Sensitive content") {
        row("Blur sensitive pictures",
            detail: model.sensitiveAvailable
              ? "Blurs thumbnails of pictures that look like nudity or sexual content, and asks before showing one. Decided on this Mac from what Local search already knows; nothing leaves it. It can be wrong both ways: right-click a picture to change it. Finder previews are blurred too, but Finder may keep a picture it had already shown."
              : "Needs the search model's latest version: update it above.") {
          Toggle("Blur sensitive pictures",
                 isOn: Binding(get: { model.sensitiveOn }, set: { model.set("sensitive", $0 ? 1 : 0) }))
            .toggleStyle(.switch)
            .labelsHidden()
            .disabled(!model.sensitiveAvailable && !model.sensitiveOn)
        }
        if model.sensitiveOn {
          row("Sensitivity",
              detail: "High blurs more, including some swimwear and art; Low blurs only what is clearly explicit.") {
            Picker("Sensitivity", selection: Binding(get: { model.sensitiveLevel },
                                                     set: { model.set("sensitive_level", Int64($0)) })) {
              Text("Low").tag(0)
              Text("Standard").tag(1)
              Text("High").tag(2)
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .frame(width: 240)
          }
          row("Your choices",
              detail: "Pictures you marked “This isn't sensitive” or “Blur this one”.") {
            Button("Forget my choices") { model.forgetSensitiveMarks() }
          }
        }
      }
      section("Videos") {
        row("Index videos for",
            detail: model.audioReady
              ? "Pictures finds what a clip shows. Sound also finds what it sounds like (“dog barking”) and what is said. Each folder can differ, from its menu below."
              : "Pictures finds what a clip shows. To find videos by sound and speech, install Sound above.") {
          // Not a .segmented Picker: macOS ignores .disabled on its items, so
          // Sound and Both stayed clickable before the piece was in (owner
          // report, 2026-09-27). NSSegmentedControl disables per segment.
          VideoIndexControl(selection: model.videoIndex, audioReady: model.audioReady) {
            model.setVideoIndex($0)
          }
          .frame(width: 240)
          .help(model.audioReady ? "" : "Sound and Both need the Sound piece: install it above.")
        }
      }
      // #354: documents, by their words, while they are shown.
      section("Documents") {
        if model.documentFiles {
          row("Index documents for",
              detail: "Words finds PDFs and Word documents by the words in them, and opens one on the page that matched. Words and pages also finds pages by what they look like (a receipt, a floor plan, a slide): the first pages of each, and any page that is mostly a picture. Each folder can differ, from its menu below. An index of documents holds their text on this Mac; it never leaves it."
                + (model.pdfAvailable ? "" : " PDFs need the latest Core: update it above. Word documents are read meanwhile.")
                + model.docsMeaningHint) {
            Picker("Index documents for", selection: Binding(get: { model.docIndex },
                                                             set: { model.setDocIndex($0) })) {
              Text("Off").tag(0)
              Text("Words").tag(1)
              Text("Words and pages").tag(2)
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .frame(width: 300)
          }
        } else {
          row("PDF and Word documents",
              detail: "Not searched. Turn on Show documents in Settings → File types to search them.") {
            EmptyView()
          }
        }
      }
      // #355: audio files, by their tags and cover art, while they are shown.
      section("Audio files") {
        row("MP3, M4A and M4P",
            detail: model.audioFiles
              ? "Found by their tags (title, artist, album) and cover art."
              : "Not searched. Turn on Show audio files in Settings → File types to search them.") {
          EmptyView()
        }
      }
      section("Text in pictures") {
        row("Read text in photos",
            detail: model.textAvailable
              ? "Finds photos and video moments by the words in them: a sign, a shirt, a page. macOS reads them on this Mac; nothing leaves it."
              : "macOS cannot read text on this Mac, so photos are not searched by the words in them.") {
          Toggle("Read text in photos",
                 isOn: Binding(get: { model.readText && model.textAvailable },
                               set: { model.set("read_text", $0 ? 1 : 0) }))
            .toggleStyle(.switch)
            .labelsHidden()
            .disabled(!model.textAvailable)
        }
      }
      if model.photosSupported {
        section("Photos Library") { photosSection }
      }
      section("Indexed folders") {
        if model.folderRoots.isEmpty {
          Text("No folders yet. Open a folder and press ⌘F to index it, or add one here.")
            .font(AITheme.font(12)).foregroundStyle(AITheme.body)
            .padding(12)
        }
        ForEach(model.folderRoots) { root in
          rootRow(root)
            .transition(.opacity.combined(with: .move(edge: .top)))
          Rectangle().fill(AITheme.hairline).frame(height: 1)
        }
        HStack {
          Button("Add a folder…") { model.addFolder() }
            .help("Index a folder and every folder inside it.")
          ForEach(model.suggestedFolders) { folder in
            // "Add Pictures folder", not "Index Pictures": the same verb as
            // "Add a folder…" beside it, and plainly a folder, not a kind of file.
            Button("Add \(folder.name) folder") { model.indexFolder(folder.path) }
              .help("Your \(folder.name) folder isn't indexed yet. Adds \(folder.path) and its subfolders.")
          }
          Spacer()
        }
        .font(AITheme.font(12))
        .padding(12)
        if !model.rootError.isEmpty {
          Text(model.rootError)
            .font(AITheme.font(11)).foregroundStyle(AITheme.accent)
            .padding(.horizontal, 12).padding(.bottom, 8)
        }
        if model.cloudProvider == "icloud" {
          LiveStatus(live: model.live) { live in
            if live.cloudLeft > 0 || model.cloudFiles {
              Divider().padding(.horizontal, 12)
              row("Download iCloud Drive files to index them", detail: cloudDetail(live)) {
                Toggle("Download iCloud Drive files to index them",
                       isOn: Binding(get: { model.cloudFiles }, set: { model.set("cloud_files", $0 ? 1 : 0) }))
                  .toggleStyle(.switch)
                  .labelsHidden()
              }
            }
          }
        }
      }
      section("Index") {
        LiveStatus(live: model.live) { live in
          row("Search index",
              detail: "\(bytesText(live.indexBytes)) on disk" +
                (model.capBytes > 0 ? " of at most \(bytesText(UInt64(model.capBytes)))" : "") +
                ". Your thumbnails are kept when it is cleared.") {
            Picker("Index size limit", selection: Binding(get: { model.capBytes }, set: { model.set("index_cap_bytes", $0) })) {
              ForEach([Int64(2), 5, 10, 20, 50], id: \.self) { gb in
                Text("\(gb) GB").tag(gb * 1_000_000_000)
              }
            }
            .pickerStyle(.menu).frame(width: 110)
            Button("Clear index…") { model.confirming = .clearIndex }
          }
        }
        if model.confirming == .clearIndex {
          confirmRow("Delete every indexed moment? Folders stay remembered and will be indexed again.",
                     action: "Clear index", destructive: true) { model.clearIndex() }
        }
        row("On battery",
            detail: "Indexing pauses on battery below this charge and resumes on power. "
                    + "“Index anyway” beside the status carries on until the Mac is next on power.") {
          Picker("Pause on battery", selection: Binding(get: { model.batteryPercent },
                                                        set: { model.set("pause_on_battery_percent", Int64($0)) })) {
            Text("Always pause").tag(100)
            Text("Below 50 %").tag(50)
            Text("Below 30 %").tag(30)
            Text("Below 20 %").tag(20)
            Text("Never pause").tag(0)
          }
          .pickerStyle(.menu).frame(width: 160)
        }
      }
      if model.transfer.available {
        section("Import and export") {
          IndexTransferSection(model: model.transfer, roots: model.folderRoots,
                               peopleOn: model.facesOn && model.facesReady, docsOn: model.documentFiles)
        }
      }
      section("Phone access") {
        Text("Your phone searches this index once you publish it. Phone access is in Settings, under its own heading.")
          .font(AITheme.font(12)).foregroundStyle(AITheme.body)
          .fixedSize(horizontal: false, vertical: true)
          .padding(12)
      }
      section("People") {
        row("Find people in your photos",
            detail: "Face data stays on this computer unless you include People in an index export, and can be deleted at any time. Off by default.") {
          Toggle("Find people in your photos", isOn: Binding(get: { model.facesOn }, set: { model.setFaces($0) }))
            .toggleStyle(.switch)
        }
        if model.confirming == .facesOff {
          confirmRow("Turn off people search? Every face, crop and name is deleted now.",
                     action: "Delete face data", destructive: true) { model.facesOffConfirmed() }
        }
        if model.facesOn && model.modelsHeld {
          Text("Faces already in the index stay put. They show here once you start indexing.")
            .font(AITheme.font(12)).foregroundStyle(AITheme.body)
            .padding(.horizontal, 12).padding(.bottom, 10)
        } else if model.facesOn && !model.facesReady {
          Text("Install People above to find faces. Until then nothing about faces is computed.")
            .font(AITheme.font(12)).foregroundStyle(AITheme.body)
            .padding(.horizontal, 12).padding(.bottom, 10)
        }
        if model.facesOn && model.facesReady && model.canReanalyse {
          LiveStatus(live: model.live) { reanalyseRow($0) }
        }
        if model.facesOn && model.facesReady {
          PeopleGrid(model: model, open: { openPerson = $0 }, limit: Self.peopleShown,
                     showAll: { allPeople = true })
        }
      }
    }
    .frame(maxWidth: .infinity, alignment: .leading)
    .animation(reduceMotion ? nil : .spring(response: 0.32, dampingFraction: 0.86), value: model.roots)
    .animation(reduceMotion ? nil : .spring(response: 0.32, dampingFraction: 0.86), value: model.confirming)
    .onAppear { model.appeared() }
    .onDisappear { model.disappeared() }
    .sheet(item: $openPerson) { person in
      PersonSheet(model: model, person: person) { openPerson = nil }
    }
    .sheet(isPresented: $allPeople) {
      AllPeopleSheet(model: model) { allPeople = false }
    }
  }

  /// People on the Settings page itself: four rows at its usual width. The
  /// rest are a "Show all" away (PeopleGrid.limit).
  static let peopleShown = 24

  struct MediaChoice: Identifiable {
    let value: UInt32
    let label: String
    var id: UInt32 { value }
  }
  static let mediaChoices = [
    MediaChoice(value: MV_AI_MEDIA_DEFAULT, label: "Default"),
    MediaChoice(value: MV_AI_MEDIA_PICTURES, label: "Pictures"),
    MediaChoice(value: MV_AI_MEDIA_SOUND, label: "Sound"),
    MediaChoice(value: MV_AI_MEDIA_BOTH, label: "Both"),
  ]

  // #354: a folder's Documents choice; Words and pages is slice D2's.
  static let docsChoices = [
    MediaChoice(value: MV_AI_DOCS_DEFAULT, label: "Default"),
    MediaChoice(value: MV_AI_DOCS_OFF, label: "Off"),
    MediaChoice(value: MV_AI_DOCS_WORDS, label: "Words"),
    MediaChoice(value: MV_AI_DOCS_PAGES, label: "Words and pages"),
  ]

  static func docsLabel(_ docs: UInt32) -> String {
    switch docs {
    case MV_AI_DOCS_OFF: return "Documents: Off"
    case MV_AI_DOCS_WORDS: return "Documents: Words"
    case MV_AI_DOCS_PAGES: return "Documents: Words and pages"
    default: return "Documents: Default"
    }
  }

  static func mediaLabel(_ media: UInt32) -> String {
    switch media {
    case MV_AI_MEDIA_PICTURES: return "Videos: Pictures"
    case MV_AI_MEDIA_SOUND: return "Videos: Sound"
    case MV_AI_MEDIA_BOTH: return "Videos: Both"
    default: return "Videos: Default"
    }
  }

  /// A Fast or High set before the choice left Settings.
  private var legacyQualityDetail: String {
    let high = model.quality == Int(MV_AI_QUALITY_HIGH.rawValue)
    let name = model.modelName(model.quality)
    return "Set to \(high ? "High" : "Fast")" + (name.isEmpty ? "" : " (\(name))") + " earlier. "
      + "Auto chooses the model for this Mac and re-indexes in the background if it changes; "
      + "the old index answers until the new one is ready."
  }

  // MARK: the Photos library (issue #72)

  private var photosDenied: Bool { model.photosAccess == .denied || model.photosAccess == .restricted }

  @ViewBuilder
  private var photosSection: some View {
    if let root = model.photosRoot {
      photosRow(root)
      Divider().padding(.horizontal, 12)
      row("Download iCloud videos to index them",
          detail: "Videos that only iCloud has are found by their poster alone. With this on, MediaViewer downloads "
            + "them a couple at a time, indexes what they show and say, then deletes each download. Only on power "
            + "and an unmetered network, with 10 GB free. Photos are not downloaded: Photos keeps a preview of each "
            + "on this Mac, and that is what is indexed. Your library is never changed. Off by default.") {
        Toggle("Download iCloud videos to index them",
               isOn: Binding(get: { model.icloudVideos }, set: { model.set("icloud_videos", $0 ? 1 : 0) }))
          .toggleStyle(.switch)
          .labelsHidden()
      }
    } else if !PhotosLibrary.declared {
      row("Search your Photos library",
          detail: "This version of MediaViewer cannot ask for access to Photos. Update MediaViewer to search your Photos library.") {
        EmptyView()
      }
    } else if photosDenied {
      row("Search your Photos library",
          detail: model.photosAccess == .restricted
            ? "Access to Photos is restricted on this Mac (Screen Time or a profile)."
            : "MediaViewer is not allowed to read your Photos library. Turn it on in System Settings → Privacy & Security → Photos, then come back here.") {
        if model.photosAccess == .denied {
          Button("Open Privacy Settings") { PhotosLibrary.openPrivacySettings() }
        }
      }
    } else {
      row("Search your Photos library",
          detail: "Find photos and videos in the Photos app, iCloud Photos included, by describing them. "
            + "Only what is already on this Mac is read: nothing is downloaded, nothing is sent anywhere, "
            + "and your library is never changed.") {
        Button(model.photosAdding ? "Adding…" : "Add Photos Library") { model.addPhotosLibrary() }
          .disabled(model.photosAdding)
          .help(model.photosAccess == .notDetermined
                ? "macOS asks once whether MediaViewer may read your Photos library."
                : "Index your Photos library in the background.")
      }
    }
  }

  private func photosRow(_ root: RootRow) -> some View {
    // Access as the pack last saw it, or as PhotoKit says now (a change in
    // System Settings shows before the next scan).
    let off = photosDenied || root.access == "denied" || root.access == "restricted"
    // "done" is what was read and embedded; an iCloud-only asset is handled
    // too (nothing on this Mac to read), so the bar counts both.
    let indexed = max(0, root.done)
    let handled = indexed + max(0, root.unavailable)
    return VStack(alignment: .leading, spacing: 0) {
      HStack(spacing: 12) {
        VStack(alignment: .leading, spacing: 4) {
          HStack(spacing: 6) {
            Image(systemName: "photo.on.rectangle.angled").foregroundStyle(AITheme.body)
            Text("Photos Library").font(AITheme.font(13)).foregroundStyle(AITheme.title)
            if root.access == "limited" {
              Text("selected photos only").font(AITheme.font(11)).foregroundStyle(AITheme.body)
            }
          }
          ProgressView(value: root.assets == 0 ? 0 : min(1, Double(handled) / Double(root.assets)))
            .progressViewStyle(.linear)
            .tint(root.enabled && !off ? .accentColor : .secondary)
          HStack(spacing: 0) {
            Text("\(countText(UInt64(indexed))) of \(countText(UInt64(max(0, root.assets)))) indexed")
            if root.unavailable > 0 {
              Text(" · \(countText(UInt64(root.unavailable))) only in iCloud")
                .help("Optimize Mac Storage keeps these originals in iCloud. They are indexed once Photos has them "
                      + "here (MediaViewer checks each of them when it starts). An iCloud-only video is found by its "
                      + "poster, or fully once \u{201C}Download iCloud videos to index them\u{201D} is on.")
            }
            Text(root.enabled ? (root.held ? " · paused since last time" : "") : " · paused")
          }
          .font(AITheme.font(11)).foregroundStyle(AITheme.body)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        if root.enabled && root.held {
          Button("Resume") { model.resumeHeld(root.id) }
            .disabled(off)
            .help("Indexing stopped part-way last time. Resume goes on from where it stopped.")
        } else {
          Button(root.enabled ? "Pause" : "Resume") { model.setRootEnabled(root.id, !root.enabled) }
            .disabled(off)
        }
        Menu {
          ForEach(Self.mediaChoices) { choice in
            Button {
              model.setRootMedia(root.id, choice.value)
            } label: {
              if root.media == choice.value { Label(choice.label, systemImage: "checkmark") } else { Text(choice.label) }
            }
            .disabled(choice.value & MV_AI_MEDIA_SOUND != 0 && !model.audioReady)
          }
        } label: {
          Text(Self.mediaLabel(root.media))
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .help("What the library's videos are indexed for")
        Button(root.scanning ? "Checking…" : "Rescan") { model.rescan(root.id) }.disabled(off || root.scanning)
        if model.confirming == .removeRoot(root.id) {
          Button("Remove from index", role: .destructive) { model.removeRoot(root.id) }
          Button("Cancel") { model.confirming = nil }.keyboardShortcut(.cancelAction)
        } else {
          Button("Remove…") { model.confirming = .removeRoot(root.id) }
            .help("Stop searching your Photos library and delete its rows from the index. Your library is not touched.")
        }
      }
      if off {
        HStack(spacing: 8) {
          Image(systemName: "exclamationmark.triangle").foregroundStyle(.orange)
          Text("MediaViewer can no longer read your Photos library. What was indexed can still be found, "
               + "but nothing new is added until access is back.")
            .fixedSize(horizontal: false, vertical: true)
          Spacer(minLength: 0)
          Button("Open Privacy Settings") { PhotosLibrary.openPrivacySettings() }
        }
        .font(AITheme.font(11)).foregroundStyle(AITheme.body)
        .padding(.top, 8)
      }
    }
    .font(AITheme.font(12))
    .padding(12)
  }

  /// The iCloud Drive row's words: how many wait, what the switch does, and
  /// why the fetch is waiting when it is.
  private func cloudDetail(_ live: ManagementStatus) -> String {
    let left = live.cloudLeft == 0 ? "Every iCloud Drive file in your folders is indexed."
      : live.cloudLeft == 1 ? "1 file in your folders is only in iCloud Drive, so it is not searchable yet."
      : "\(countText(live.cloudLeft)) files in your folders are only in iCloud Drive, so they are not searchable yet."
    let how = " With this on, MediaViewer downloads a couple at a time, only on power and an unmetered network, "
      + "indexes them, then removes the download again. Off by default."
    guard model.cloudFiles else { return left + how }
    let wait: String
    switch live.cloudFetch {
    case MV_AI_ICLOUD_WAIT_NETWORK.rawValue: wait = " Waiting for an unmetered network."
    case MV_AI_ICLOUD_WAIT_POWER.rawValue: wait = " Waiting for power."
    case MV_AI_ICLOUD_LOW_DISK.rawValue: wait = " Waiting: less than 10 GB free."
    case MV_AI_ICLOUD_PAUSED.rawValue: wait = " Waiting: indexing is paused."
    case MV_AI_ICLOUD_RETRY_LATER.rawValue: wait = " iCloud did not send some files; they are tried again next launch."
    default: wait = ""
    }
    return left + how + wait
  }

  /// A folder row's state line: honest about a folder that could not be read,
  /// one with nothing to index, and files only iCloud Drive has.
  private func rootState(_ root: RootRow) -> String {
    if root.unreadable { return "Couldn't read this folder: it may be offline, moved or renamed. Its index is kept." }
    if root.assets == 0 && root.documents == 0 && root.lastScan != 0 && !root.scanning {
      return "No photos or videos found here"
    }
    if root.assets == 0 && root.documents > 0 {
      // #354: a folder of documents alone.
      let n = UInt64(root.documents)
      return "\(countText(UInt64(max(0, root.documentsDone)))) of \(countText(n)) \(n == 1 ? "document" : "documents") read"
    }
    let local = max(0, root.assets - root.cloudOnly)
    var text = "\(countText(UInt64(max(0, root.done)))) of \(countText(UInt64(local))) · \(bytesText(UInt64(max(0, root.bytes))))"
    if root.cloudOnly > 0 { text += " · \(countText(UInt64(root.cloudOnly))) only in iCloud Drive" }
    if root.audio > 0 { text += root.audio == 1 ? " · 1 audio file" : " · \(countText(UInt64(root.audio))) audio files" }
    if root.documents > 0 {
      let n = UInt64(root.documents)
      text += n == 1 ? " · 1 document" : " · \(countText(n)) documents"
      if root.documentsDone < root.documents { text += " (\(countText(UInt64(max(0, root.documentsDone)))) read)" }
    }
    if root.kind != "photos" && root.enabled && !root.held && !root.watching {
      text += " · new files found every 15 minutes"
    }
    return text
  }

  private func rootRow(_ root: RootRow) -> some View {
    HStack(spacing: 12) {
      VStack(alignment: .leading, spacing: 4) {
        HStack(spacing: 6) {
          Image(systemName: "folder").foregroundStyle(AITheme.body)
          Text(root.path).font(AITheme.font(13)).foregroundStyle(AITheme.title)
            .lineLimit(1).truncationMode(.middle)
          if root.recursive {
            Text("and subfolders").font(AITheme.font(11)).foregroundStyle(AITheme.body)
          }
        }
        ProgressView(value: root.assets - root.cloudOnly <= 0 ? 0
                       : min(1, Double(root.done) / Double(root.assets - root.cloudOnly)))
          .progressViewStyle(.linear)
          .tint(root.enabled ? .accentColor : .secondary)
        Text(rootState(root) + (root.enabled ? (root.held ? " · paused since last time"
                                                : root.scanning ? " · checking for changes…" : "") : " · paused"))
          .font(AITheme.font(11)).foregroundStyle(root.unreadable ? AITheme.accent : AITheme.body)
      }
      .frame(maxWidth: .infinity, alignment: .leading)
      if root.enabled && root.held {
        Button("Resume") { model.resumeHeld(root.id) }
          .help("Indexing stopped part-way last time. Resume goes on from where it stopped.")
      } else {
        Button(root.enabled ? "Pause" : "Resume") { model.setRootEnabled(root.id, !root.enabled) }
      }
      Menu {
        ForEach(Self.mediaChoices) { choice in
          Button {
            model.setRootMedia(root.id, choice.value)
          } label: {
            if root.media == choice.value { Label(choice.label, systemImage: "checkmark") } else { Text(choice.label) }
          }
          .disabled(choice.value & MV_AI_MEDIA_SOUND != 0 && !model.audioReady)
        }
      } label: {
        Text(Self.mediaLabel(root.media))
      }
      .menuStyle(.borderlessButton)
      .fixedSize()
      .help("What this folder's videos are indexed for")
      if model.documentFiles && model.table.has(\mv_ai_api.root_set_documents) {
        Menu {
          ForEach(Self.docsChoices) { choice in
            Button {
              model.setRootDocuments(root.id, choice.value)
            } label: {
              if root.docs == choice.value {
                Label(choice.label, systemImage: "checkmark")
              } else {
                Text(choice.label)
              }
            }
          }
        } label: {
          Text(Self.docsLabel(root.docs))
        }
        .menuStyle(.borderlessButton)
        .fixedSize()
        .help("Whether this folder's PDFs and Word documents are searched by their words, and by what their pages look like")
      }
      Button(root.scanning ? "Checking…" : "Rescan") { model.rescan(root.id) }
        .disabled(!root.enabled || root.scanning)
      if model.confirming == .removeRoot(root.id) {
        Button("Remove from index", role: .destructive) { model.removeRoot(root.id) }
        Button("Cancel") { model.confirming = nil }.keyboardShortcut(.cancelAction)
      } else {
        Button("Remove…") { model.confirming = .removeRoot(root.id) }
          .help("Forget this folder and delete its rows from the index. Your files are not touched.")
      }
    }
    .font(AITheme.font(12))
    .padding(12)
  }

  /// "Re-analyse faces": the model in use, a button, and while it runs how
  /// far it is. The people named, merged and split carry over.
  @ViewBuilder private func reanalyseRow(_ live: ManagementStatus) -> some View {
    if live.settling {
      progressRow("Filing faces into people…", fraction: nil)
    } else if let r = live.rerun {
      progressRow("Re-analysing faces… \(r.done.formatted()) of \(r.total.formatted())",
                  fraction: r.total > 0 ? Double(r.done) / Double(r.total) : nil)
    } else {
      row("Re-analyse faces",
          detail: "Looks at every photo and video again\(live.peopleModel.isEmpty ? "" : " with \(live.peopleModel)"), then files the faces into the people you have. Names, merges and splits are kept.") {
        Button("Re-analyse") { model.reanalyse() }
      }
    }
  }

  /// "Downloading models… 1.2 of 3.4 GB (5 of 12 files)" with its bar and
  /// button; the waits and faults as one line.
  private func fetchRow(_ fetch: FetchLine) -> some View {
    VStack(alignment: .leading, spacing: 6) {
      HStack(spacing: 10) {
        Text(fetch.text).font(AITheme.font(12)).foregroundStyle(AITheme.title)
          .fixedSize(horizontal: false, vertical: true)
          .frame(maxWidth: .infinity, alignment: .leading)
        switch fetch.action {
        case .cancel: Button("Cancel") { model.fetchAction(.cancel) }
        case .retry: Button("Try again") { model.fetchAction(.retry) }
        case .resume: Button("Resume") { model.fetchAction(.resume) }
        case .none: EmptyView()
        }
      }
      if let fraction = fetch.fraction {
        ProgressView(value: fraction).progressViewStyle(.linear)
      }
    }
    .padding(.horizontal, 12).padding(.vertical, 10)
  }

  private func progressRow(_ text: String, fraction: Double?) -> some View {
    VStack(alignment: .leading, spacing: 6) {
      Text(text).font(AITheme.font(12)).foregroundStyle(AITheme.title)
      if let fraction {
        ProgressView(value: fraction).progressViewStyle(.linear)
      } else {
        ProgressView().progressViewStyle(.linear)
      }
    }
    .padding(.horizontal, 12).padding(.vertical, 10)
  }

  private func section<Content: View>(_ title: String, @ViewBuilder _ content: () -> Content) -> some View {
    VStack(alignment: .leading, spacing: 0) {
      Text(title).font(AITheme.font(15)).fontWeight(.semibold).foregroundStyle(AITheme.title)
        .padding(.top, 8).padding(.bottom, 6)
      VStack(alignment: .leading, spacing: 0) { content() }
        .background(RoundedRectangle(cornerRadius: AITheme.radius(8)).fill(AITheme.surface))
        .overlay(RoundedRectangle(cornerRadius: AITheme.radius(8)).stroke(AITheme.hairline, lineWidth: 1))
    }
  }

  private func row<Content: View>(_ title: String, detail: String,
                                  @ViewBuilder _ content: () -> Content) -> some View {
    HStack(spacing: 20) {
      VStack(alignment: .leading, spacing: 3) {
        Text(title).font(AITheme.font(14)).foregroundStyle(AITheme.title)
        Text(detail).font(AITheme.font(12)).foregroundStyle(AITheme.body)
          .fixedSize(horizontal: false, vertical: true)
      }
      .frame(maxWidth: .infinity, alignment: .leading)
      content().labelsHidden()
    }
    .padding(12)
  }

  private func confirmRow(_ text: String, action: String, destructive: Bool,
                          perform: @escaping () -> Void) -> some View {
    HStack(spacing: 10) {
      Text(text).font(AITheme.font(12)).foregroundStyle(AITheme.title)
        .fixedSize(horizontal: false, vertical: true)
        .frame(maxWidth: .infinity, alignment: .leading)
      Button(action, role: destructive ? .destructive : nil, action: perform)
      Button("Cancel") { model.confirming = nil }.keyboardShortcut(.cancelAction)
    }
    .padding(12)
    .background(AITheme.accent.opacity(0.08))
    .transition(.opacity)
  }
}

/// Settings "Index videos for": Pictures · Sound · Both. An NSSegmentedControl
/// so Sound and Both are really disabled until the Sound piece is loaded
/// (setEnabled(_:forSegment:)); a click the control lets through is still
/// checked against `audioReady` before it reaches `choose`.
struct VideoIndexControl: NSViewRepresentable {
  let selection: Int      // MV_AI_MEDIA_PICTURES / _SOUND / _BOTH
  let audioReady: Bool
  let choose: (Int) -> Void

  fileprivate static let values = [Int(MV_AI_MEDIA_PICTURES), Int(MV_AI_MEDIA_SOUND), Int(MV_AI_MEDIA_BOTH)]

  func makeCoordinator() -> Coordinator { Coordinator(self) }

  func makeNSView(context: Context) -> NSSegmentedControl {
    let control = NSSegmentedControl(labels: ["Pictures", "Sound", "Both"], trackingMode: .selectOne,
                                     target: context.coordinator, action: #selector(Coordinator.changed(_:)))
    control.segmentDistribution = .fillEqually
    control.setAccessibilityLabel("Index videos for")
    return control
  }

  func updateNSView(_ control: NSSegmentedControl, context: Context) {
    context.coordinator.parent = self
    for i in 1..<Self.values.count { control.setEnabled(audioReady, forSegment: i) }
    control.selectedSegment = Self.values.firstIndex(of: selection) ?? 0
  }

  @MainActor
  final class Coordinator: NSObject {
    var parent: VideoIndexControl
    init(_ parent: VideoIndexControl) { self.parent = parent }

    @objc func changed(_ sender: NSSegmentedControl) {
      let i = sender.selectedSegment
      guard i >= 0, i < VideoIndexControl.values.count, i == 0 || parent.audioReady else {
        sender.selectedSegment = VideoIndexControl.values.firstIndex(of: parent.selection) ?? 0
        return
      }
      parent.choose(VideoIndexControl.values[i])
    }
  }
}
