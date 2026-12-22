// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 18's filmstrip/gallery follow-up (docs/design/12 2026-09-17): the SwiftUI-side
// state both views read. Owns nothing MvLabApp doesn't already own on the
// C++ side (folder_model, browse_index) — this only mirrors item
// count/selection/names (cheap, polled) and caches decoded thumbnails as they
// arrive (pushed, via mv_chrome_set_thumb_ready_callback), the same
// "publish state, consumer observes" shape the rest of this bridge uses
// rather than a synchronous/blocking query.
//
// Scroll-lag design (found on real hardware, 2026-09-19): the first version
// kept every thumbnail in one @Published dictionary that every cell observed,
// so each arriving thumbnail (and each selection change) re-rendered every
// visible cell, each of which also made a C call to fetch its name, and the
// image was read and decoded on the main thread. Now:
//   * each thumbnail lives in its own ThumbSlot -- an arrival re-renders one cell;
//   * the selection lives outside the store (CurrentItem, CellHighlight), so an
//     arrow key re-renders two cells, not the grid (issue #179);
//   * names are cached, refreshed only when the host's listing generation moves;
//   * slots are keyed by the host's thumbnail key (path + size + mtime), not by
//     name: every camera card holds an IMG_0001.JPG (issue #177);
//   * the JPEG is decoded off the main thread (ImageIO) before it reaches a slot;
//   * decoded images are bounded (LRU), and thumbnails around the selection are
//     requested ahead of the scroll so cells are already filled when they appear.
import AppKit
import Combine
import ImageIO
import MVChromeBridge

/// One thumbnail. Cells observe their own slot, never the whole store.
@MainActor
final class ThumbSlot: ObservableObject {
  @Published fileprivate(set) var image: CGImage?
}

/// One folder tile (docs/design/10 PR 26). Like ThumbSlot, tiles observe their own
/// card, so a cover arriving re-renders one tile, not the grid.
@MainActor
final class FolderCard: ObservableObject {
  @Published fileprivate(set) var mediaCount: Int = 0
  @Published fileprivate(set) var subfolderCount: Int = 0
  /// A photo was found in a descendant, not in this folder itself.
  @Published fileprivate(set) var photosInside = false
  /// The bounded look stopped before it could say the branch has no photos.
  @Published fileprivate(set) var searchStopped = false
  @Published fileprivate(set) var cover: CGImage?
  /// The big tile's two small photos (one big, two small), after `cover`.
  @Published fileprivate(set) var smallCovers: [CGImage?] = [nil, nil]
  @Published fileprivate(set) var loaded = false
  /// The folder holds files that are not media (an installer, a PDF).
  @Published fileprivate(set) var otherFiles = false

  var status: String {
    FolderWords.status(loaded: loaded, searchStopped: searchStopped, media: mediaCount,
                       subfolders: subfolderCount, photosInside: photosInside, otherFiles: otherFiles)
  }
}

/// One of the open folder's other files (docs/design/10 "Other files"): neither
/// media nor a folder. The gallery lists them under the photos; the viewer
/// never opens them, their own app does.
struct OtherFile: Identifiable, Equatable {
  let path: String
  let name: String
  let size: Int64
  let modified: Date
  var id: String { path }
}

/// The selection, apart from the listing (issue #179). Arrow keys move only
/// this, so the grid and the strip, which observe the listing, are not rebuilt
/// on every step; what follows the selection (the scroll position, the command
/// bar's file name) observes this small object instead.
@MainActor
final class CurrentItem: ObservableObject {
  @Published fileprivate(set) var index: Int = -1
}

/// One cell's highlight (issue #179). A cell observes its own, so a step of the
/// selection redraws the cell it left and the cell it reached, nothing else.
@MainActor
final class CellHighlight: ObservableObject {
  @Published fileprivate(set) var isCurrent = false
  /// Issue #413: inside the gallery's shift-click range.
  @Published fileprivate(set) var inRange = false
}

struct Crumb: Identifiable, Equatable {
  let index: Int
  let name: String
  let path: String
  var id: Int { index }
}

@MainActor
final class FolderStore: ObservableObject {
  static let shared = FolderStore()

  @Published private(set) var itemCount: Int = 0
  /// Not published by this store: see CurrentItem.
  let current = CurrentItem()
  var currentIndex: Int { current.index }
  /// Issue #412: the current item is a Photos library item ("photos:<id>",
  /// docs/design/26), which ⌘E opens in Photos rather than showing in Finder.
  var currentIsPhotosItem: Bool {
    let i = current.index
    return i >= 0 && i < thumbKeys.count && thumbKeys[i].hasPrefix("photos:")
  }
  /// Item names by index; replaced wholesale when the host relists.
  @Published private(set) var names: [String] = []
  /// `names.indices` and `folders.indices` as arrays, rebuilt when those
  /// change rather than on every pass of the gallery's body.
  private(set) var itemIndices: [Int] = []
  private(set) var folderIndices: [Int] = []
  /// Parallel to `names`: each item's thumbnail key (mv_chrome_item_thumb_key),
  /// what slots are keyed by. Re-read with the names, and when the host
  /// rewrites a file in place (its thumb generation).
  @Published private(set) var thumbKeys: [String] = []
  /// Parallel to `names`: which items are clips, for the gallery's play badge.
  @Published private(set) var clips: [Bool] = []
  /// Names of marked items (docs/design/16 marks), rebuilt only when the host's marks
  /// generation or listing changes.
  @Published private(set) var markedNames: Set<String> = []
  @Published private(set) var markedCount: Int = 0
  /// Gallery cell edge in points (docs/design/16 `+`/`-`: 24 pt steps, 80-344, start 152).
  @Published private(set) var galleryCellSize: CGFloat = 152
  /// Child folders of the open folder, as full paths (natural order).
  @Published private(set) var folders: [String] = []
  /// The open folder's other files, re-read with the folder tiles.
  @Published private(set) var otherFiles: [OtherFile] = []
  /// Each tile's name from the host, by path (set with `folders`, before it).
  private var folderNames: [String: String] = [:]
  /// Breadcrumb from the highest folder reached down to the one on screen.
  @Published private(set) var crumbs: [Crumb] = []
  @Published private(set) var canGoUp = false
  /// docs/design/16 "Folder navigation": Back / Forward (shell/browse_history.h).
  @Published private(set) var canGoBack = false
  @Published private(set) var canGoForward = false
  /// The host's Back / Forward count when this listing arrived: the gallery puts
  /// the scroll back only for a listing a Back or Forward opened.
  private(set) var historyGeneration: UInt64 = 0
  private(set) var arrivedByHistory = false
  /// Moves when a drop, paste or New Folder lands (tile counts go stale).
  private var dropGeneration: UInt64 = 0
  /// Folder tiles on screen, so a drop that lands refreshes only their counts.
  private var visibleFolders = Set<Int>()
  /// Folders whose failed summary was asked for once more.
  private var retriedCards = Set<String>()
  /// The gallery's keyboard position while on a folder tile; -1 = on the images.
  @Published private(set) var folderCursor: Int = -1
  /// `/` on the folder row. Nil when idle; empty while the query is open and
  /// nothing has been typed.
  @Published private(set) var folderQuery: String?
  /// The updater's step, for the command bar (docs/design/13): 0 idle, 1 checking,
  /// 2 downloading, 3 staged and waiting ("Update ready — restart").
  @Published private(set) var updatePhase: Int32 = 0
  /// The version being downloaded or staged; nil until Sparkle names one.
  @Published private(set) var updateVersion: String?
  /// #620: the staged update's signed "What's new"; nil when it carries none.
  @Published private(set) var updateNotes: String?
  /// Milestone H: a search result list is open instead of a folder; its title
  /// (the query, or "Similar to …") replaces the breadcrumb. Nil for a folder.
  @Published private(set) var listTitle: String?
  /// #814 (GalleryGroups.swift): each item's capture day (yyyymmdd, 0 none), parallel
  /// to `names`; the Group setting (0 None, 1 Days, 2 Months, 3 Years); whether the
  /// listing is in date order and whether the control shows; a dated list's memories.
  /// Re-read when the host's days generation moves (mv_chrome_item_days_generation).
  @Published private(set) var days: [Int32] = []
  @Published private(set) var galleryGroup: Int32 = 0
  @Published private(set) var dated = false
  @Published private(set) var groupable = false
  @Published private(set) var memories: [GalleryMemory] = []
  private(set) var daysGeneration: UInt64 = .max

  private var cards: [String: FolderCard] = [:]
  /// By index, made as cells appear; at most one is current.
  private var highlights: [Int: CellHighlight] = [:]
  private var requestedCards: Set<String> = []
  private var slots: [String: ThumbSlot] = [:]
  // Keys asked for and not yet failed/evicted, so scrolling back and forth
  // doesn't re-request a thumbnail that is in flight or already decoded.
  // Keyed by thumbnail key, not index: a relist can shift which item sits at
  // an index; and not by name, which another folder repeats
  // (mv_chrome_bridge.h's thumb-ready callback is keyed the same way). Only
  // keys of the listing on screen stay in here, so a late result for a folder
  // just left finds nothing to fill.
  private var requested: Set<String> = []
  // Another computer's tiles that failed and were asked for once more (a dropped link, or the
  // remote library's 10 s pause after a failed connect, fails every queued tile at once).
  private var retriedThumbs = Set<String>()
  // Issue #835: per key, the C requests not yet answered, and the cells showing it now (the
  // filmstrip's and the gallery's). A remote tile whose last cell goes is called off.
  private var thumbsInFlight: [String: Int] = [:]
  private var thumbCellsShown: [String: Int] = [:]
  // Decode order, oldest first, for eviction.
  private var decoded: [String] = []
  private let maxDecoded = 300
  /// The host's listing generation the names above were read at (file search
  /// tags its filter with it).
  private(set) var listingGeneration: UInt64 = .max
  private var marksGeneration: UInt64 = .max
  /// Issue #413: the gallery's shift-click range, by listing index, in the
  /// order the grid shows it. The host holds it as paths (what copy, F7/F8,
  /// Delete, copy path and Share act on) and clears it on any other
  /// selection; its generation tells this store.
  @Published private(set) var range: [Int] = []
  private var rangeGeneration: UInt64 = .max
  private var thumbGeneration: UInt64 = .max

  private static let decodeQueue = DispatchQueue(
    label: "mediaviewer.thumb-decode", qos: .userInitiated, attributes: .concurrent)

  private init() {
    // The drop targets learn which files a drag from this window carries.
    let drop = DropState.shared
    FileDragSource.shared.began = { [weak drop] paths in drop?.ownDragBegan(paths) }
    FileDragSource.shared.ended = { [weak drop] in drop?.ownDragEnded() }
    // main_mac.mm's g_thumb_ready_callback is always called on the main
    // thread (mv_chrome_bridge.h's contract).
    mv_chrome_set_thumb_ready_callback(thumbReadyTrampoline)
    mv_chrome_set_folder_summary_callback(folderSummaryTrampoline)
    mv_chrome_set_folder_cover_callback(folderCoverTrampoline)
    // itemCount/currentIndex are plain integer reads (mv_chrome_bridge.h). The
    // listing, cursor and marks all move on the main thread, so this polls
    // when the main run loop has run (issue #178, ChromePulse), not on a timer.
    ChromePulse.shared.add { [weak self] in
      self?.poll()
      return false
    }
  }

  private func poll() {
    let count = Int(mv_chrome_item_count())
    let index = Int(mv_chrome_current_index())
    let generation = mv_chrome_listing_generation()

    let back = mv_chrome_can_go_back()
    if back != canGoBack { canGoBack = back }
    let forward = mv_chrome_can_go_forward()
    if forward != canGoForward { canGoForward = forward }
    let drops = mv_chrome_drop_generation()
    if drops != dropGeneration {
      dropGeneration = drops
      refreshVisibleFolderCards()
    }
    let listingChanged = generation != listingGeneration || count != names.count
    var listing: Listing?
    if listingChanged {
      listingGeneration = generation
      let history = mv_chrome_history_generation()
      arrivedByHistory = history != historyGeneration
      historyGeneration = history
      reloadListTitle()
      let fresh = readListing()
      listing = fresh
      clips = fresh.clips
      let listed = fresh.names.count
      if itemIndices.count != listed { itemIndices = Array(0..<listed) }
      // Highlights past the end belong to cells that are gone.
      if highlights.keys.contains(where: { $0 >= listed }) {
        highlights = highlights.filter { $0.key < listed }
      }
      names = fresh.names
      reloadFolders()
      // File search closes on another folder and re-filters new names.
      FileSearchStore.shared.listingChanged(self)
    }
    let daysGen = mv_chrome_item_days_generation()
    if listingChanged || daysGen != daysGeneration {
      daysGeneration = daysGen
      reloadDays()
    }
    let thumbs = mv_chrome_thumb_generation()
    if listingChanged || thumbs != thumbGeneration {
      thumbGeneration = thumbs
      reloadThumbKeys((listing ?? readListing()).keys)
    }
    let cursor = Int(mv_chrome_folder_cursor())
    if cursor != folderCursor { folderCursor = cursor }
    // On the stack: this runs on every pass of the main run loop.
    let query: String? = withUnsafeTemporaryAllocation(of: CChar.self, capacity: 512) { ptr in
      guard let base = ptr.baseAddress, mv_chrome_folder_query(base, Int32(ptr.count)) else { return nil }
      return String(cString: base)
    }
    if query != folderQuery { folderQuery = query }
    let rangeGen = mv_chrome_gallery_range_generation()
    if rangeGen != rangeGeneration {
      rangeGeneration = rangeGen
      if mv_chrome_gallery_range_count() == 0, !range.isEmpty { setRangeHighlights([]) }
    }
    let marks = mv_chrome_marks_generation()
    if listingChanged || marks != marksGeneration {
      marksGeneration = marks
      reloadMarks()
    }
    if count != itemCount { itemCount = count }
    let phase = mv_chrome_update_phase()
    if phase != updatePhase {
      updatePhase = phase
      var buf = [CChar](repeating: 0, count: 64)
      let named = buf.withUnsafeMutableBufferPointer { ptr -> Bool in
        guard let base = ptr.baseAddress else { return false }
        return mv_chrome_update_version(base, Int32(ptr.count))
      }
      updateVersion = named ? String(cString: buf) : nil
      // 400 bytes of notes, NUL and room to spare.
      var notes = [CChar](repeating: 0, count: 512)
      let noted = notes.withUnsafeMutableBufferPointer { ptr -> Bool in
        guard let base = ptr.baseAddress else { return false }
        return mv_chrome_update_notes(base, Int32(ptr.count))
      }
      updateNotes = noted ? String(cString: notes) : nil
    }
    if index != current.index {
      highlights[current.index]?.isCurrent = false
      highlights[index]?.isCurrent = true
      current.index = index
      prefetch(around: index)
    } else if listingChanged {
      // A new listing at the same index (a result list over a folder whose
      // first item was selected) still wants its neighbours warm.
      prefetch(around: index)
    }
  }

  private func reloadListTitle() {
    var keyBuf = [CChar](repeating: 0, count: 4096)
    _ = keyBuf.withUnsafeMutableBufferPointer { mv_chrome_remote_open_key($0.baseAddress, Int32($0.count)) }
    let remote = String(cString: keyBuf)
    if remote != remoteFolder { remoteFolder = remote }
    let title: String? = mv_chrome_list_open() ? Self.bridgeString { mv_chrome_list_title($0, $1) } : nil
    guard title != listTitle else { return }
    listTitle = title
  }

  /// Keys are content identity, so a relist of the same folder keeps every
  /// thumbnail it already has, while another folder, a result list or a file
  /// rewritten in place gets fresh slots. Thumbnails of keys no longer listed
  /// are dropped, along with their pending requests.
  private func reloadThumbKeys(_ fresh: [String]) {
    if fresh != thumbKeys { thumbKeys = fresh }
    let keep = Set(fresh)
    slots = slots.filter { keep.contains($0.key) }
    requested.formIntersection(keep)
    retriedThumbs.formIntersection(keep)
    thumbsInFlight = thumbsInFlight.filter { keep.contains($0.key) }
    thumbCellsShown = thumbCellsShown.filter { keep.contains($0.key) }
    decoded.removeAll { !keep.contains($0) }
  }

  nonisolated private static func bridgeString(_ call: (UnsafeMutablePointer<CChar>?, Int32) -> Int32) -> String {
    let need = Int(call(nil, 0))
    guard need > 0 else { return "" }
    var buf = [CChar](repeating: 0, count: need + 1)
    _ = buf.withUnsafeMutableBufferPointer { call($0.baseAddress, Int32($0.count)) }
    return String(cString: buf)
  }

  func closeList() { mv_chrome_close_list() }

  /// #814: the gallery's Group control.
  func setGalleryGroup(_ group: Int32) {
    mv_chrome_set_gallery_group(group)
    let now = mv_chrome_gallery_group()
    if now != galleryGroup { galleryGroup = now }  // drawn now, not on the next poll
  }

  private func reloadDays() {
    let group = mv_chrome_gallery_group()
    if group != galleryGroup { galleryGroup = group }
    let isDated = mv_chrome_gallery_dated()
    if isDated != dated { dated = isDated }
    let canGroup = mv_chrome_gallery_groupable()
    if canGroup != groupable { groupable = canGroup }
    // A folder's days are filled only while it is dated; the host keeps them per
    // listing, so this is one copy of what it already has.
    var fresh: [Int32] = []
    let need = Int(mv_chrome_item_days(nil, 0))
    if need > 0 {
      fresh = [Int32](repeating: 0, count: need)
      let got = fresh.withUnsafeMutableBufferPointer { mv_chrome_item_days($0.baseAddress, Int32($0.count)) }
      if Int(got) != need { fresh = [] }
    }
    if fresh != days { days = fresh }
    let json = isDated ? Self.bridgeString { mv_chrome_list_memories_json($0, $1) } : ""
    let cards = GalleryDates.memories(json: json, count: names.count)
    if cards != memories { memories = cards }
  }

  private struct Listing {
    var names: [String] = []
    var clips: [Bool] = []
    var keys: [String] = []
  }

  // Kept across relists: it only grows to the largest listing seen.
  private var listingBuffer = [UInt8](repeating: 0, count: 64 * 1024)

  /// Issue #226: names, clip flags and thumbnail keys of the whole listing in
  /// one bridge call (mv_chrome_listing) into a reused buffer, rather than
  /// three calls and a buffer per item.
  private func readListing() -> Listing {
    var need = 0
    for _ in 0..<2 {
      need = Int(listingBuffer.withUnsafeMutableBytes { raw in
        mv_chrome_listing(raw.baseAddress?.assumingMemoryBound(to: CChar.self), Int32(raw.count))
      })
      if need < listingBuffer.count { break }
      listingBuffer = [UInt8](repeating: 0, count: need + need / 4 + 4096)
    }
    var listing = Listing()
    guard need > 0, need < listingBuffer.count else { return listing }
    listingBuffer.withUnsafeBufferPointer { all in
      var fields: [String] = []
      fields.reserveCapacity(3)
      var start = 0
      for i in 0..<need where all[i] == 0 {
        fields.append(String(decoding: UnsafeBufferPointer(rebasing: all[start..<i]), as: UTF8.self))
        start = i + 1
        if fields.count == 3 {
          listing.names.append(fields[0])
          listing.clips.append(fields[1] == "1")
          listing.keys.append(fields[2])
          fields.removeAll(keepingCapacity: true)
        }
      }
    }
    return listing
  }

  private static func string(_ fill: (UnsafeMutablePointer<CChar>, Int32) -> Bool) -> String? {
    var buf = [CChar](repeating: 0, count: 4096)
    let ok = buf.withUnsafeMutableBufferPointer { ptr -> Bool in
      guard let base = ptr.baseAddress else { return false }
      return fill(base, Int32(ptr.count))
    }
    return ok ? String(cString: buf) : nil
  }

  /// Folder tiles and the breadcrumb move with the listing: the host relists
  /// (and bumps the generation) after every navigation.
  private func reloadFolders() {
    var freshFolders: [String] = []
    var freshNames: [String: String] = [:]
    for i in 0..<Int(mv_chrome_subfolder_count()) {
      if let path = Self.string({ mv_chrome_subfolder_path(Int32(i), $0, $1) }) {
        freshFolders.append(path)
        freshNames[path] = Self.string({ mv_chrome_subfolder_name(Int32(i), $0, $1) })
      }
    }
    if freshNames != folderNames { folderNames = freshNames }
    if freshFolders != folders {
      if folderIndices.count != freshFolders.count { folderIndices = Array(freshFolders.indices) }
      folders = freshFolders
      // Cards for folders that are gone would only pin memory; a folder that is
      // still there keeps its cover.
      let keep = Set(freshFolders)
      cards = cards.filter { keep.contains($0.key) }
      requestedCards.formIntersection(keep)
      // Tiles are keyed by index: one already on screen now shows another
      // folder and gets no fresh onAppear, so it asks here.
      for index in visibleFolders where freshFolders.indices.contains(index) {
        requestFolderSummaryIfNeeded(at: index)
      }
    }
    var freshFiles: [OtherFile] = []
    for i in 0..<Int(mv_chrome_file_count()) {
      guard let path = Self.string({ mv_chrome_file_path(Int32(i), $0, $1) }) else { continue }
      var size: Int64 = 0
      var mtime: Int64 = 0
      _ = mv_chrome_file_info(Int32(i), &size, &mtime)
      let name = Self.string({ mv_chrome_file_name(Int32(i), $0, $1) }) ?? URL(fileURLWithPath: path).lastPathComponent
      freshFiles.append(OtherFile(path: path, name: name, size: size,
                                  modified: Date(timeIntervalSince1970: TimeInterval(mtime))))
    }
    if freshFiles != otherFiles { otherFiles = freshFiles }
    var freshCrumbs: [Crumb] = []
    for i in 0..<Int(mv_chrome_crumb_count()) {
      guard let path = Self.string({ mv_chrome_crumb_path(Int32(i), $0, $1) }) else { continue }
      let named = Self.string({ mv_chrome_crumb_name(Int32(i), $0, $1) }) ?? ""
      let leaf = named.isEmpty ? URL(fileURLWithPath: path).lastPathComponent : named
      freshCrumbs.append(Crumb(index: i, name: leaf.isEmpty ? path : leaf, path: path))
    }
    if freshCrumbs != crumbs { crumbs = freshCrumbs }
    let up = mv_chrome_can_go_up()
    if up != canGoUp { canGoUp = up }
  }

  func folderName(_ path: String) -> String { FolderLabel.of(path: path, hostName: folderNames[path]) }

  func card(for path: String) -> FolderCard {
    if let existing = cards[path] { return existing }
    let created = FolderCard()
    cards[path] = created
    return created
  }

  func openFolder(at index: Int) { mv_chrome_open_subfolder(Int32(index)) }
  /// One click on a tile: the keyboard's tile, nothing opened (Finder).
  func selectFolder(at index: Int) {
    guard folders.indices.contains(index), index != folderCursor else { return }
    mv_chrome_set_folder_cursor(Int32(index))
    folderCursor = index  // drawn now, not on the next poll
  }
  /// The folder on screen, for a drop on the grid itself; nil with none (a
  /// result list, the empty window).
  var currentDir: String? {
    if listTitle == nil { return crumbs.last?.path }
    // Another computer's folder is shown as a list: drops go into it (plan §6).
    return remoteFolder.isEmpty ? nil : remoteFolder
  }
  /// The remote folder the list on screen is, "" otherwise (mv_chrome_remote_open_key).
  @Published private(set) var remoteFolder = ""
  func goBack() { mv_chrome_go_back() }
  func goForward() { mv_chrome_go_forward() }

  func folderTileAppeared(_ index: Int) { visibleFolders.insert(index) }
  func folderTileDisappeared(_ index: Int) { visibleFolders.remove(index) }

  /// A drop landed: the tiles on screen count their folders again (a cover or
  /// a count that changed), off the main thread like any summary.
  private func refreshVisibleFolderCards() {
    for index in visibleFolders where folders.indices.contains(index) {
      requestedCards.remove(folders[index])
      requestFolderSummaryIfNeeded(at: index)
    }
  }
  func openCrumb(_ index: Int) { mv_chrome_open_crumb(Int32(index)) }
  func navigateUp() { mv_chrome_navigate_up() }

  // Called from a tile's .onAppear: the count and cover of a folder cost a
  // directory listing (on a NAS, several), so only tiles on screen ask.
  func requestFolderSummaryIfNeeded(at index: Int) {
    guard folders.indices.contains(index) else { return }
    let path = folders[index]
    guard !requestedCards.contains(path) else { return }
    requestedCards.insert(path)
    mv_chrome_request_folder_summary(Int32(index))
  }

  fileprivate func folderSummaryReady(
    path: String, ok: Bool, media: Int, subfolders: Int, flags: Int, coverThumbPath: String?
  ) {
    guard ok else {
      // Failed or superseded: allow a later request rather than pinning a blank
      // tile, and ask again now if that folder's tile is on screen (Back can
      // land on it before the old request was dropped).
      requestedCards.remove(path)
      // Once: a folder that cannot be read is not asked about in a loop.
      if let i = folders.firstIndex(of: path), visibleFolders.contains(i), cards[path]?.loaded == false,
         retriedCards.insert(path).inserted {
        requestFolderSummaryIfNeeded(at: i)
      }
      return
    }
    guard let card = cards[path] else { return }
    card.mediaCount = media
    card.subfolderCount = subfolders
    card.photosInside = (flags & 1) != 0
    card.searchStopped = (flags & 2) != 0
    card.otherFiles = (flags & 4) != 0
    card.loaded = true
    guard let coverThumbPath else { return }
    Self.decodeQueue.async {
      let image = Self.decodeThumbnail(atPath: coverThumbPath)
      DispatchQueue.main.async {
        MainActor.assumeIsolated { FolderStore.shared.cards[path]?.cover = image }
      }
    }
  }

  fileprivate func folderCoverReady(path: String, slot: Int, coverThumbPath: String) {
    guard (1...2).contains(slot), cards[path] != nil else { return }
    Self.decodeQueue.async {
      let image = Self.decodeThumbnail(atPath: coverThumbPath)
      DispatchQueue.main.async {
        MainActor.assumeIsolated { FolderStore.shared.cards[path]?.smallCovers[slot - 1] = image }
      }
    }
  }

  nonisolated private static func decodeThumbnail(atPath path: String) -> CGImage? {
    let url = URL(fileURLWithPath: path) as CFURL
    let options: [CFString: Any] = [
      kCGImageSourceCreateThumbnailFromImageAlways: true,
      kCGImageSourceCreateThumbnailWithTransform: true,
      kCGImageSourceShouldCacheImmediately: true,
      kCGImageSourceThumbnailMaxPixelSize: 384,
    ]
    return CGImageSourceCreateWithURL(url, nil).flatMap {
      CGImageSourceCreateThumbnailAtIndex($0, 0, options as CFDictionary)
    }
  }

  private func reloadMarks() {
    let total = Int(mv_chrome_marked_count())
    var fresh = Set<String>()
    if total > 0 {
      for i in names.indices where mv_chrome_is_marked(Int32(i)) { fresh.insert(names[i]) }
    }
    if total != markedCount { markedCount = total }
    if fresh != markedNames { markedNames = fresh }
  }

  func isClip(at index: Int) -> Bool {
    clips.indices.contains(index) && clips[index]
  }

  func name(at index: Int) -> String {
    names.indices.contains(index) ? names[index] : ""
  }

  func thumbKey(at index: Int) -> String {
    thumbKeys.indices.contains(index) ? thumbKeys[index] : ""
  }

  /// #833: the item is blurred now (its key says so: mv_chrome_item_thumb_key).
  func isBlurred(at index: Int) -> Bool {
    thumbKey(at: index).contains("\n#sensitive\n") || thumbKey(at: index).hasSuffix("\n#sensitive")
  }

  func slot(at index: Int) -> ThumbSlot { slot(for: thumbKey(at: index)) }

  /// The highlight the cell at `index` observes (the gallery and filmstrip share it).
  func highlight(at index: Int) -> CellHighlight {
    if let existing = highlights[index] { return existing }
    let created = CellHighlight()
    created.isCurrent = index == current.index
    created.inRange = rangeSet.contains(index)
    highlights[index] = created
    return created
  }

  private func slot(for key: String) -> ThumbSlot {
    if let existing = slots[key] { return existing }
    let created = ThumbSlot()
    slots[key] = created
    return created
  }

  func select(_ index: Int) { mv_chrome_select_index(Int32(index)) }

  /// #601: the item at `path` (a Places folder-map dot), if this listing holds
  /// it; nothing otherwise. Matched by name first, then confirmed by path.
  func select(path: String) {
    let name = (path as NSString).lastPathComponent
    for i in names.indices where names[i] == name {
      if Self.bridgeString({ mv_chrome_item_path(Int32(i), $0, $1) }) == path {
        if i != current.index { select(i) }
        return
      }
    }
  }

  private var rangeSet: Set<Int> = []

  /// Issue #413: Shift-click in the gallery. Every image from the selected cell
  /// (the anchor) to `index`, in the order `shown` lists them (the grid's, so a
  /// file search's filter counts), and the grid stays open. A plain click, an
  /// arrow, another folder or closing the grid ends it (the host clears it).
  func extendRange(to index: Int, shown: [Int]) {
    let anchor = current.index
    guard let from = shown.firstIndex(of: anchor), let to = shown.firstIndex(of: index) else {
      // No selected cell among those shown: the click selects as a plain one would
      // not (the grid stays), and is the anchor next time.
      setRange([index])
      return
    }
    setRange(Array(shown[min(from, to)...max(from, to)]))
  }

  private func setRange(_ indices: [Int]) {
    let raw = indices.map { Int32($0) }
    raw.withUnsafeBufferPointer { mv_chrome_gallery_set_range($0.baseAddress, Int32($0.count)) }
    rangeGeneration = mv_chrome_gallery_range_generation()
    setRangeHighlights(indices)
  }

  private func setRangeHighlights(_ indices: [Int]) {
    let fresh = Set(indices)
    for i in rangeSet.subtracting(fresh) { highlights[i]?.inRange = false }
    for i in fresh.subtracting(rangeSet) { highlights[i]?.inRange = true }
    rangeSet = fresh
    range = indices
  }

  /// The files a drag from the cell at `index` carries: every marked item in
  /// listing order when that cell is marked (the marks are the multi-selection,
  /// as for ⌘C and F7/F8), else that item alone. Full paths of the originals,
  /// with the thumbnail already decoded for each (nil when not in memory). No
  /// file I/O: paths come from the host's listing, images from the slots.
  func dragFiles(from index: Int) -> [(path: String, image: CGImage?)] {
    guard names.indices.contains(index) else { return [] }
    var indices = [index]
    if rangeSet.contains(index) {
      // Issue #413: any cell of the gallery's range drags the whole range.
      indices = range
    } else if markedCount > 1, mv_chrome_is_marked(Int32(index)) {
      indices = names.indices.filter { mv_chrome_is_marked(Int32($0)) }
    }
    return indices.compactMap { i in
      let path = Self.bridgeString { mv_chrome_item_path(Int32(i), $0, $1) }
      guard !path.isEmpty else { return nil }
      return (path, slots[thumbKey(at: i)]?.image)
    }
  }


  func selectAndCloseGallery(_ index: Int) { mv_chrome_select_index_and_close_gallery(Int32(index)) }

  func adjustGalleryCellSize(direction: Int) {
    let next = galleryCellSize + CGFloat(direction) * 24
    galleryCellSize = min(344, max(80, next))
  }

  // Called from a cell's .onAppear -- requests are lazy, matching PR 18's
  // own verify line ("2000 mixed JPEGs... filmstrip scrolls without a hitch").
  func requestThumbnailIfNeeded(at index: Int) {
    let key = thumbKey(at: index)
    guard !key.isEmpty, !requested.contains(key) else { return }
    requested.insert(key)
    thumbsInFlight[key, default: 0] += 1
    mv_chrome_request_thumb(Int32(index))
  }

  /// A filmstrip or gallery cell showing `key` at `index` appeared: counted, then asked for.
  func thumbCellAppeared(key: String, at index: Int) {
    if !key.isEmpty { thumbCellsShown[key, default: 0] += 1 }
    requestThumbnailIfNeeded(at: index)
  }

  /// A cell showing `key` went. When it was the last one and another computer's tile has not
  /// come yet, that fetch is called off (issue #835): a fast scroll through a share does not
  /// leave a queue of whole tiles behind it. Appearing again asks anew.
  func thumbCellDisappeared(key: String, at index: Int) {
    guard !key.isEmpty, let shown = thumbCellsShown[key] else { return }
    if shown > 1 {
      thumbCellsShown[key] = shown - 1
      return
    }
    thumbCellsShown.removeValue(forKey: key)
    guard Self.isRemoteThumbKey(key), requested.contains(key), slots[key]?.image == nil,
          (thumbsInFlight[key] ?? 0) > 0, thumbKey(at: index) == key else { return }
    requested.remove(key)
    mv_chrome_thumb_gone(Int32(index))
  }

  /// Keeps the neighbours of the selection warm so arrow-key stepping lands on
  /// filled cells instead of placeholders.
  private func prefetch(around index: Int) {
    guard index >= 0 else { return }
    let lo = max(0, index - 12)
    let hi = min(thumbKeys.count - 1, index + 12)
    guard lo <= hi else { return }
    // Nearest-first, so the cell about to be selected is decoded first.
    for distance in 0...(hi - lo) {
      for i in [index + distance, index - distance] where i >= lo && i <= hi {
        requestThumbnailIfNeeded(at: i)
      }
    }
  }

  fileprivate func thumbnailReady(key: String, path: String?) {
    let waiting = max(0, (thumbsInFlight[key] ?? 0) - 1)
    if waiting == 0 { thumbsInFlight.removeValue(forKey: key) } else { thumbsInFlight[key] = waiting }
    // A result for a key no longer listed (another folder opened, the file
    // rewritten) has no cell to fill.
    guard requested.contains(key) else { return }
    guard let path else {
      // A request called off (its cell went) while a newer one for the key is still out:
      // that one answers.
      if waiting > 0 { return }
      // Failed: allow a later re-request rather than pinning a placeholder.
      requested.remove(key)
      retryRemoteThumbnail(key)
      return
    }
    // Read + decode off the main thread (CLAUDE.md rule 1 applies to chrome
    // too): ImageIO with ShouldCacheImmediately does the JPEG decode here, so
    // the main thread only ever assigns a finished bitmap.
    Self.decodeQueue.async {
      let image = Self.decodeThumbnail(atPath: path)
      DispatchQueue.main.async {
        MainActor.assumeIsolated { FolderStore.shared.thumbnailDecoded(key: key, image: image) }
      }
    }
  }

  /// A cell on screen asks only on appearing, so a failed tile of another computer's folder
  /// would stay grey until scrolled away and back: ask once more after the remote library's
  /// retry pause (remote/library.h retry_after_ms, 10 s), while that key is still listed.
  private func retryRemoteThumbnail(_ key: String) {
    guard Self.isRemoteThumbKey(key), retriedThumbs.insert(key).inserted else { return }
    DispatchQueue.main.asyncAfter(deadline: .now() + Self.remoteThumbRetrySeconds) {
      MainActor.assumeIsolated {
        let store = FolderStore.shared
        guard let i = store.thumbKeys.firstIndex(of: key) else { return }
        store.requestThumbnailIfNeeded(at: i)
      }
    }
  }

  nonisolated static let remoteThumbRetrySeconds: Double = 11
  nonisolated static func isRemoteThumbKey(_ key: String) -> Bool { key.hasPrefix("remote:") }

  private func thumbnailDecoded(key: String, image: CGImage?) {
    // Left the listing while decoding: drop it rather than pin a slot.
    guard requested.contains(key) else { return }
    guard let image else {
      requested.remove(key)
      return
    }
    slot(for: key).image = image
    decoded.append(key)
    while decoded.count > maxDecoded {
      let evicted = decoded.removeFirst()
      // Not the selected item, whose cell is always on screen.
      slots[evicted]?.image = nil
      requested.remove(evicted)
    }
  }
}

// A top-level, non-capturing function is what makes this convertible to the
// C function pointer mv_chrome_set_thumb_ready_callback expects
// (@convention(c) requires no captures). It is deliberately not itself
// @MainActor: a C function pointer can't carry actor isolation, so the
// isolation is asserted inside with MainActor.assumeIsolated -- valid because
// main_mac.mm always hops to dispatch_get_main_queue() before calling this
// (mv_chrome_bridge.h's documented contract).
private func thumbReadyTrampoline(
  _ keyUTF8: UnsafePointer<CChar>?, _ pathUTF8: UnsafePointer<CChar>?
) {
  guard let keyUTF8 else { return }
  let key = String(cString: keyUTF8)
  let path = pathUTF8.map { String(cString: $0) }
  MainActor.assumeIsolated {
    FolderStore.shared.thumbnailReady(key: key, path: path)
  }
}

// The tile's small photos; same contract as folderSummaryTrampoline below.
private func folderCoverTrampoline(
  _ folderPathUTF8: UnsafePointer<CChar>?, _ slot: Int32, _ coverThumbUTF8: UnsafePointer<CChar>?
) {
  guard let folderPathUTF8, let coverThumbUTF8 else { return }
  let path = String(cString: folderPathUTF8)
  let cover = String(cString: coverThumbUTF8)
  MainActor.assumeIsolated {
    FolderStore.shared.folderCoverReady(path: path, slot: Int(slot), coverThumbPath: cover)
  }
}

// Same shape as thumbReadyTrampoline: a non-capturing C function pointer that
// asserts the main actor, valid because main_mac.mm hops to the main queue first.
private func folderSummaryTrampoline(
  _ folderPathUTF8: UnsafePointer<CChar>?, _ ok: Bool, _ media: Int32, _ subfolders: Int32,
  _ flags: Int32, _ coverThumbUTF8: UnsafePointer<CChar>?
) {
  guard let folderPathUTF8 else { return }
  let path = String(cString: folderPathUTF8)
  let cover = coverThumbUTF8.map { String(cString: $0) }
  MainActor.assumeIsolated {
    FolderStore.shared.folderSummaryReady(
      path: path, ok: ok, media: Int(media), subfolders: Int(subfolders), flags: Int(flags),
      coverThumbPath: cover)
  }
}

