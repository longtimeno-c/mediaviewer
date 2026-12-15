// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// AI.bundle's principal class (docs/design/17 "UI and commands"; the chrome brief):
// the host (src/shell/addons_mac.mm) instantiates it with NSBundle and talks to
// it by message send only. It owns the search panel, the Settings management
// view, and everything they read from the pack through mv.ai.1.
//
// From the host:  -attachWithTable:host:, -deliverEvent:status:identifier:payload:,
//                 -shutdown (the selectors Import's chrome answers too), and the
//                 optional -runCommand:, -folderChanged:, -itemChanged:, -settingsView.
// To the host:    selectors on the host object (MvAddonHostMac): openList:,
//                 closeList, viewerState, seekTo:, setMarkers:, viewerWindow,
//                 placeTerms:, installLocalSearchPieces: (#482).
// The chrome never calls a host dispatcher from native code, and nothing here
// logs a path, a query, or a name (rule 6).
import AppKit
import CAiApi
import SwiftUI

@objc(MVAIChrome)
public final class MVAIChrome: NSObject {
  private var table: AITable?
  private var host: NSObject?
  private var search: SearchModel?
  private var manage: ManagementModel?
  private var panel: SearchPanelController?
  /// #814: the All photos read in flight (⌘⇧T again while it reads starts no second one).
  private var allPhotosSeq = 0
  /// #832 S2: Clear out's model, its summary window and the panel over the canvas.
  private var clearOut: ClearOutModel?
  private var clearOutWindow: ClearOutWindowController?
  private var clearOutHUD: ClearOutHUD?
  private var settingsHost: NSView?
  private var folder = ""
  private var showAudio = false  // #355: File types "Show audio files"
  private var showDocuments = false  // #354: File types "Show documents"
  /// People → a person, opened in the gallery: its own search, apart from
  /// the panel's.
  private var personSearch: SearchModel?
  /// The model whose results the viewer lists now: its clip matches are the
  /// scrub markers and N / Shift+N.
  private weak var lister: SearchModel?
  /// #482: the model tier picker, and whether this process offered it yet.
  private var tierPicker: TierPickerController?
  @MainActor private static var tiersOffered = false

  @objc public override init() { super.init() }

  @objc(attachWithTable:host:)
  public func attach(table: NSValue, host: NSObject) {
    guard let raw = table.pointerValue else { return }
    self.table = AITable(raw.assumingMemoryBound(to: mv_ai_api.self))
    self.host = host
    // #482: no tier chosen yet: the picker, once the host has finished attaching.
    DispatchQueue.main.async { [weak self] in
      MainActor.assumeIsolated { self?.offerTiersIfUnchosen() }
    }
  }

  /// The picker over the viewer, once per process start, while the pack says
  /// no tier is chosen (MV_AI_STATUS_TIER_UNCHOSEN). A later window's reader
  /// chooses nothing. Offered only once it opens: an older pack's settings
  /// can have no tiers until its models load, and the next status tries again (#509).
  @MainActor private func offerTiersIfUnchosen() {
    guard !Self.tiersOffered, let table, !table.readOnly, let s = table.status(),
          s.flags & MV_AI_STATUS_TIER_UNCHOSEN != 0 else { return }
    showTierPicker(over: settingsHost?.window ?? viewerWindow())
    if tierPicker?.isOpen == true { Self.tiersOffered = true }
  }

  /// "Choose your Local search models": Settings' Change… and the first-run offer.
  @MainActor func showTierPicker(over parent: NSWindow?) {
    guard let table, !table.readOnly, let read = table.tierCatalogue() else { return }
    let catalogue = read.catalogue
    let picker = tierPicker ?? TierPickerController()
    tierPicker = picker
    picker.show(over: parent, catalogue: catalogue, installed: read.installed,
                documentFiles: read.documentFiles) { [weak self] tier, ids in
      self?.chooseTier(tier, pieces: ids, current: catalogue.chosen)
    }
  }

  /// Download / Switch: the tier (the pack fetches its models and, for a
  /// switch, re-indexes while the old index answers), then the pieces.
  @MainActor private func chooseTier(_ tier: String, pieces: [String], current: String) {
    guard let table, !table.readOnly else { return }
    if tier != current { table.setTier(tier) }
    // Ticking People is the People opt-in too, not only its piece.
    if pieces.contains("ai-faces") { table.setSetting("faces", "1") }
    if !pieces.isEmpty { hostInstallPieces(pieces) }
    manage?.reloadSettings()
    manage?.statusChanged()
    search?.pollStatus()
  }

  /// Settings' Change…: over the window Settings is in.
  @MainActor func showTierPickerFromSettings() {
    showTierPicker(over: settingsHost?.window ?? viewerWindow())
  }

  @MainActor private func searchModel() -> SearchModel? {
    if let search { return search }
    guard let table else { return nil }
    let m = SearchModel(table: table)
    m.chrome = self
    m.audioFilesChanged(showAudio)
    m.documentFilesChanged(showDocuments)
    if !folder.isEmpty { m.folderChanged(folder) }
    search = m
    return m
  }

  @MainActor private func managementModel() -> ManagementModel? {
    if let manage { return manage }
    guard let table else { return nil }
    let m = ManagementModel(table: table)
    m.chrome = self
    m.audioFiles = showAudio
    m.documentFiles = showDocuments
    if !folder.isEmpty { m.folderChanged(folder) }
    manage = m
    return m
  }

  @MainActor private func clearOutModel() -> ClearOutModel? {
    if let clearOut { return clearOut }
    guard let table, !table.readOnly, table.canClearOut else { return nil }
    let m = ClearOutModel(table: table)
    m.chrome = self
    clearOut = m
    return m
  }

  @MainActor private func clearOutWindowController() -> ClearOutWindowController? {
    if let clearOutWindow { return clearOutWindow }
    guard let m = clearOutModel() else { return nil }
    let w = ClearOutWindowController(model: m)
    clearOutWindow = w
    return w
  }

  @MainActor private func panelController() -> SearchPanelController? {
    if let panel { return panel }
    guard let model = searchModel() else { return nil }
    let p = SearchPanelController(model: model)
    panel = p
    return p
  }

  // MARK: from the host

  @objc(deliverEvent:status:identifier:payload:)
  public func deliver(event: UInt32, status: UInt32, identifier: UInt64, payload: Int64) {
    MainActor.assumeIsolated {
      switch event {
      case MV_ADDON_EVENT_AI_SEARCH_DONE.rawValue:
        // To its owner only: a model releases an answer it does not own.
        if let p = personSearch, p.owns(identifier) {
          p.searchDone(identifier, status: status, count: payload)
        } else {
          search?.searchDone(identifier, status: status, count: payload)
        }
      case MV_ADDON_EVENT_AI_STATUS.rawValue:
        search?.pollStatus()
        manage?.statusChanged()
        offerTiersIfUnchosen()
      case MV_ADDON_EVENT_AI_ROOTS.rawValue:
        search?.refreshCoverage()
        manage?.reloadRoots()
      case MV_ADDON_EVENT_AI_COMPUTE.rawValue:
        manage?.reloadSettings()
        manage?.statusChanged()
      case MV_ADDON_EVENT_AI_PEOPLE.rawValue:
        manage?.reloadPeople()
      default:
        break  // Import's kinds (1-7) never reach this chrome
      }
    }
  }

  @objc(runCommand:)
  public func runCommand(_ name: String) -> Bool {
    MainActor.assumeIsolated {
      switch name {
      case "search_open":
        guard let p = panelController() else { return false }
        search?.refreshPlaces()
        p.show(over: viewerWindow())
        return true
      case "search_similar":
        let v = viewerState()
        let path = v["path"] as? String ?? ""
        guard !path.isEmpty, let m = searchModel(), let p = panelController() else { return false }
        m.findSimilar(path: path, isVideo: v["video"] as? Bool ?? false,
                      positionMs: int64(v["position_ms"]))
        p.show(over: viewerWindow())
        return true
      case "search_this_person":
        // The person whose face is largest in the still, or the clip's frame.
        let v = viewerState()
        let path = v["path"] as? String ?? ""
        guard !path.isEmpty, let m = searchModel(), m.canFindThisPerson, let p = panelController() else { return false }
        m.findThisPerson(path: path, isVideo: v["video"] as? Bool ?? false,
                         positionMs: int64(v["position_ms"]))
        p.show(over: viewerWindow())
        return true
      case "timeline_open":
        // #814: ⌘⇧T, All photos in the Gallery, grouped by date, its Memories above
        // (AllPhotos.swift). Search steps aside.
        guard let table, table.a.timeline_items_json != nil else { return false }  // an older pack
        panel?.hide()
        openAllPhotos(table)
        return true
      case "search_next_match", "search_prev_match":
        let v = viewerState()
        guard v["video"] as? Bool == true, let m = lister ?? searchModel() else { return false }
        return m.stepMatch(forward: name == "search_next_match", path: v["path"] as? String ?? "",
                           positionMs: int64(v["position_ms"]))
      // #832 S2: Clear out… and, while its review is on the canvas
      // (mode::review), the review's keys. clearout_leave is the host's Esc.
      case "clearout_open":
        guard let m = clearOutModel(), let w = clearOutWindowController() else { return false }
        if m.reviewing { m.leave(closeList: true) }
        m.folderChanged(folder)
        m.opened()
        w.show(over: viewerWindow())
        return true
      case "clearout_bin", "clearout_keep", "clearout_skip":
        guard let m = clearOut, m.reviewing else { return false }
        m.decide(String(name.dropFirst("clearout_".count)))
        return true
      case "clearout_undo":
        guard let m = clearOut, m.reviewing else { return false }
        m.undo()
        return true
      case "clearout_keep_like":
        guard let m = clearOut, m.reviewing else { return false }
        m.keepAllLikeThis()
        return true
      case "clearout_leave":
        guard let m = clearOut, m.reviewing else { return false }
        m.leave(closeList: false)
        return true
      // The command bar pill's "Index anyway" while it waits on battery.
      case "index_anyway":
        guard let table, !table.readOnly else { return false }
        table.indexAnyway()
        search?.pollStatus()
        manage?.statusChanged()
        return true
      default:
        return false
      }
    }
  }

  @objc(folderChanged:)
  public func folderChanged(_ dir: String) {
    MainActor.assumeIsolated {
      folder = dir
      if let search {
        search.folderChanged(dir)
      } else if let table, !dir.isEmpty {
        // Before the panel was ever opened: still let a covered root queue its delta.
        _ = table.a.note_folder_opened?(table.ctx, dir)
      }
      manage?.folderChanged(dir)
      clearOut?.folderChanged(dir)
    }
  }

  /// #355: File types "Show audio files", on attach and on each change. The
  /// pack indexes and searches audio files only while it is on; a reader (a
  /// later window) only follows the first window's choice.
  @objc(showAudioChanged:)
  public func showAudioChanged(_ on: Bool) {
    MainActor.assumeIsolated {
      showAudio = on
      if let table, !table.readOnly { table.setSetting("audio_files", on ? "1" : "0") }
      search?.audioFilesChanged(on)
      personSearch?.audioFilesChanged(on)
      manage?.audioFiles = on
    }
  }

  /// #354: File types "Show documents", on attach and on each change. The pack
  /// indexes and searches PDF and DOCX only while it is on.
  @objc(showDocumentsChanged:)
  public func showDocumentsChanged(_ on: Bool) {
    MainActor.assumeIsolated {
      showDocuments = on
      if let table, !table.readOnly { table.setSetting("document_files", on ? "1" : "0") }
      search?.documentFilesChanged(on)
      personSearch?.documentFilesChanged(on)
      manage?.documentFiles = on
    }
  }

  @objc(itemChanged:)
  public func itemChanged(_ path: String) {
    MainActor.assumeIsolated {
      guard let m = lister ?? search else { return }  // no search yet: no markers
      let v = path.isEmpty ? [:] : viewerState()
      m.itemChanged(path, isVideo: v["video"] as? Bool ?? false)
    }
  }

  /// Settings → Local search: the management view. Kept, so the base Settings
  /// can re-embed the same view. It answers its height for a width
  /// (-fittingHeightForWidth:) and says when that changes (SettingsHostView).
  @objc public func settingsView() -> NSView {
    MainActor.assumeIsolated {
      if let settingsHost { return settingsHost }
      guard let m = managementModel() else { return NSView() }
      let host = SettingsHostView(ManagementView(model: m))
      settingsHost = host
      return host
    }
  }

  /// Before the host unloads the pack. Closes the table: a detached read
  /// still running fails instead of calling into an unloaded library, and
  /// this waits (at most 2 s) for the calls already inside the pack.
  @objc public func shutdown() {
    _ = close(wait: 2)
  }

  /// Quit: the same, without waiting for a read still inside the pack (a
  /// roots or people read can take seconds on a large index). True when none
  /// was in flight; false tells the host to leave the pack running for the
  /// process exit rather than free it under that read.
  @objc public func shutdownForQuit() -> Bool {
    close(wait: 0)
  }

  private func close(wait: TimeInterval) -> Bool {
    guard Thread.isMainThread else {
      return DispatchQueue.main.sync { self.close(wait: wait) }
    }
    return MainActor.assumeIsolated {
      panel?.close()
      panel = nil
      allPhotosSeq += 1  // a read still in flight opens nothing
      tierPicker?.close()
      tierPicker = nil
      if clearOut?.reviewing == true, let host {
        let end = NSSelectorFromString("endClearoutReview")
        if host.responds(to: end) { _ = host.perform(end) }
      }
      clearOutHUD?.hide()
      clearOutHUD = nil
      clearOutWindow?.hide()
      clearOutWindow = nil
      clearOut = nil
      search?.disappeared()
      search?.releaseAll()
      search = nil
      manage?.stop()
      manage = nil
      settingsHost = nil
      personSearch?.releaseAll()
      personSearch = nil
      lister = nil
      hostSetMarkers(path: "", ms: [], current: -1)
      let idle = table?.close(timeout: wait) ?? true
      table = nil
      host = nil
      return idle
    }
  }

  // MARK: to the host (selectors on MvAddonHostMac)

  func viewerState() -> [String: Any] {
    let sel = NSSelectorFromString("viewerState")
    guard let host, host.responds(to: sel),
          let v = host.perform(sel)?.takeUnretainedValue() as? [String: Any] else { return [:] }
    return v
  }

  /// #441: mv_slots_place_terms's bits for `query` (PlaceTerms); 0 from a
  /// host without placeTerms:, which searches as before.
  func hostPlaceTerms(_ query: String) -> UInt32 {
    let sel = NSSelectorFromString("placeTerms:")
    guard let host, host.responds(to: sel),
          let n = host.perform(sel, with: query as NSString)?.takeUnretainedValue() as? NSNumber else { return 0 }
    return n.uint32Value
  }

  func viewerWindow() -> NSWindow? {
    let sel = NSSelectorFromString("viewerWindow")
    guard let host, host.responds(to: sel) else { return NSApp.mainWindow }
    return host.perform(sel)?.takeUnretainedValue() as? NSWindow
  }

  @MainActor func hostOpenList(_ request: NSDictionary, from model: SearchModel) -> Bool {
    let sel = NSSelectorFromString("openList:")
    guard let host, host.responds(to: sel),
          let ok = host.perform(sel, with: request)?.takeUnretainedValue() as? NSNumber,
          ok.boolValue else { return false }
    panel?.hide()
    lister = model
    return true
  }

  /// #814: All photos, read off the main thread, then opened as a dated list in the
  /// gallery. No search owns it: no markers.
  @MainActor private func openAllPhotos(_ table: AITable) {
    allPhotosSeq += 1
    let seq = allPhotosSeq
    let today = AllPhotos.todayKey()
    let owner = WeakChrome(self)
    Task.detached(priority: .userInitiated) {
      let request = AllPhotos.read(table, today: today)
      await MainActor.run {
        guard let self = owner.chrome, self.allPhotosSeq == seq else { return }
        guard let request else {
          NSSound.beep()
          return
        }
        self.hostOpenAllPhotos(request)
      }
    }
  }

  @MainActor private func hostOpenAllPhotos(_ r: AllPhotosRequest) {
    let request: NSDictionary = [
      "title": AllPhotos.title,
      "paths": r.paths,
      "select": NSNumber(value: 0),
      "gallery": NSNumber(value: true),
      "dated": NSNumber(value: !r.days.isEmpty),
      "days": r.days.map { NSNumber(value: $0) },
      "group": NSNumber(value: AllPhotos.group),
      "memories": r.memories,
    ]
    let sel = NSSelectorFromString("openList:")
    guard let host, host.responds(to: sel),
          let ok = host.perform(sel, with: request)?.takeUnretainedValue() as? NSNumber,
          ok.boolValue else { return }
    lister = nil
    hostSetMarkers(path: "", ms: [], current: -1)
  }

  // MARK: Clear out (#832 S2)

  /// The pile as the viewer's list, in review mode (its keys live).
  @MainActor func clearOutOpenList(title: String, keys: [String], select: Int) -> Bool {
    let sel = NSSelectorFromString("openList:")
    guard let host, host.responds(to: sel), !keys.isEmpty else { return false }
    let request: NSDictionary = [
      "title": title,
      "paths": keys,
      "moments": keys.map { _ in NSNumber(value: -1) },
      "select": NSNumber(value: min(max(select, 0), keys.count - 1)),
      "gallery": NSNumber(value: false),
      "review": NSNumber(value: true),
    ]
    guard let ok = host.perform(sel, with: request)?.takeUnretainedValue() as? NSNumber, ok.boolValue else {
      return false
    }
    panel?.hide()
    lister = nil
    return true
  }

  /// The next item of the review's list on the canvas.
  @MainActor func clearOutSelect(_ index: Int) {
    let sel = NSSelectorFromString("selectListIndex:")
    guard let host, host.responds(to: sel) else { return }
    _ = host.perform(sel, with: NSNumber(value: index))
  }

  @MainActor func clearOutReviewStarted() {
    clearOutWindow?.hide()
    if clearOutHUD == nil, let m = clearOut { clearOutHUD = ClearOutHUD(model: m) }
    clearOutHUD?.show(over: viewerWindow())
    viewerWindow()?.makeKeyAndOrderFront(nil)
  }

  /// Esc (the host left review mode already), Done, or the pile's end: back
  /// to the summary. Done and the end also leave the list for the folder.
  @MainActor func clearOutReviewEnded(closeList: Bool) {
    clearOutHUD?.hide()
    if let host {
      let end = NSSelectorFromString("endClearoutReview")
      if host.responds(to: end) { _ = host.perform(end) }
      let close = NSSelectorFromString("closeList")
      if closeList, host.responds(to: close) { _ = host.perform(close) }
    }
    clearOutWindow?.show(over: viewerWindow())
  }

  func hostSetMarkers(path: String, ms: [Int64], current: Int) {
    let sel = NSSelectorFromString("setMarkers:")
    guard let host, host.responds(to: sel) else { return }
    let request: NSDictionary = [
      "path": path,
      "ms": ms.map { NSNumber(value: $0) },
      "current": NSNumber(value: current),
    ]
    _ = host.perform(sel, with: request)
  }

  /// #482: the picker's pieces, to the host's install queue (Settings →
  /// Local search shows them installing). A host from before #482 has no
  /// such selector: the pieces are then installed from Settings by hand.
  func hostInstallPieces(_ ids: [String]) {
    let sel = NSSelectorFromString("installLocalSearchPieces:")
    guard let host, host.responds(to: sel) else { return }
    _ = host.perform(sel, with: ids as NSArray)
  }

  func hostSeek(_ ms: Int64) {
    let sel = NSSelectorFromString("seekTo:")
    guard let host, host.responds(to: sel) else { return }
    _ = host.perform(sel, with: NSNumber(value: ms))
  }

  /// Settings → Precision changed: the panel's open search answers again.
  @MainActor func precisionChanged() { search?.precisionChanged() }

  /// People → a person: their photos in the gallery as a result list; the
  /// host closes Settings as it opens (owner report, 2026-09-27: it used to
  /// open the search panel over Settings). `scope` over `folder` is the
  /// grid's own (its "People in"), so the list is the photos the card
  /// counted. `done` hears how it went.
  @MainActor func showPerson(id: UInt64, name: String, scope: SearchScope = .all, folder: String = "",
                             done: @escaping (SearchModel.PersonOpen) -> Void) {
    guard let table else {
      done(.failed)
      return
    }
    let m: SearchModel
    if let personSearch {
      m = personSearch
    } else {
      m = SearchModel(table: table)
      m.chrome = self
      m.audioFilesChanged(showAudio)
    m.documentFilesChanged(showDocuments)
      personSearch = m
    }
    if !folder.isEmpty { m.folderChanged(folder) }
    m.openPerson(id: id, name: name, scope: folder.isEmpty ? .all : scope, done: done)
  }
}
