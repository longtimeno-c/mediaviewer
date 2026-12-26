// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The seams. The screens talk only to these; the mv_mobile_* core (docs/plans/mobile.md §8.1)
// implements them later, and MobileFixtures implements them for checking the interface today.
// Nothing here may block its caller: main-thread methods return at once, everything else is async.
import AVFoundation
import UIKit

public protocol LibraryStore: Sendable {
  /// A folder's scope includes every folder beneath it, newest first. Honours cancellation:
  /// switching folders drops a load in flight.
  func list(in scope: LibraryScope) async throws -> any MediaList
  /// nil: the library's top level.
  func folders(under parent: Folder?) async throws -> [Folder]
  /// Empty unless the Mac has named people; the People tab appears only when it is not.
  func people() async throws -> [Person]
  func details(for item: MediaItem) async throws -> MediaDetails
  /// The server's folders whose drive is not connected now, for the top level to show beside its own
  /// folders. Empty when none is, or the server can't be asked.
  func offlineFolders() async -> [Folder]
  /// A folder's tile: up to `count` pictures that stand for it, newest first, and what it holds when
  /// that is known. Off the main thread, after what is on screen; never changes what the library or
  /// search show. `.empty` when nothing can be had.
  func preview(of folder: Folder, count: Int) async -> FolderPreview
  /// The folder's files that are not photos or clips, by name. Empty for a catalogue's folders.
  func otherFiles(in folder: Folder) async throws -> [OtherFile]
  /// The whole file on the phone, under its own name so the phone's preview knows what it is.
  /// `progress`: bytes done and in all, from any thread.
  func download(_ file: OtherFile, progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> URL
  /// A folder listed live from the server (file mode) again, newest first, as its files' capture
  /// dates are read after the listing: the server lists only when each file was copied there. At
  /// most every second or so while a folder is being read, and once when it is done. Each call is
  /// its own stream; empty for a catalogue, whose dates are known when it lists.
  func redated() -> AsyncStream<RedatedList>
  /// #814: every photo and clip by the day it was taken, newest first, then those with no
  /// trustworthy capture time (`days`' last, key 0). `days`: only these days ("20240601-20240630",
  /// "none"; DayRanges). Honours cancellation.
  func timeline(days: String?) async throws -> any MediaList
  /// #815: the same day as `today` (yyyymmdd, the phone's calendar) in earlier years, then trips,
  /// newest first. Computed on the phone; nothing is sent anywhere.
  func moments(today: Int) async throws -> [Memory]
  /// Keeping and dismissing Memories, which the albums model owns (docs/plans/albums.md §8); nil
  /// where this library has no albums to keep them in, and the shelf offers neither.
  var suggestions: SuggestedCollections? { get }
}

/// A suggested collection's state in the albums model.
public enum SuggestionState: Sendable, Hashable { case suggested, kept, dismissed }

/// The albums model's side of trips and On this day: the one narrow seam between the timeline and
/// albums (owner, 2026-12-14), so a library with albums switches them on by giving one.
public protocol SuggestedCollections: Sendable {
  /// Kept and dismissed suggestions by id (Memory.id); a suggestion not listed is just suggested.
  func states() async -> [String: SuggestionState]
  /// "Keep as album": an album of the memory's days, named by it.
  func keep(_ memory: Memory) async throws
  /// "Don't suggest this": never shown again.
  func dismiss(_ memory: Memory) async throws
}

/// A folder's items with the capture dates learnt since it was listed (LibraryStore.redated).
public struct RedatedList: Sendable {
  /// The folder's id (`Folder.id`).
  public let folderID: String
  public let list: any MediaList

  public init(folderID: String, list: any MediaList) {
    self.folderID = folderID
    self.list = list
  }
}

extension LibraryStore {
  public func redated() -> AsyncStream<RedatedList> { AsyncStream { $0.finish() } }
  /// Items that carry their own dates: the phone's calendar day of each.
  public func timeline(days: String?) async throws -> any MediaList {
    let all = try await list(in: .everything)
    return ArrayMediaList.timeline((0..<all.count).map { all.item(at: $0) }, days: days)
  }
  /// On this day from the timeline's days; no trips (they need the catalogue's places).
  public func moments(today: Int) async throws -> [Memory] {
    let days = try await timeline(days: nil).days
    return days.filter { Memory.onThisDay($0.key, today: today) }.map {
      Memory(kind: .onThisDay, first: $0.key, last: $0.key, count: $0.range.count, cover: $0.cover, name: "")
    }
  }
  public var suggestions: SuggestedCollections? { nil }
  public func offlineFolders() async -> [Folder] { [] }
  public func otherFiles(in folder: Folder) async throws -> [OtherFile] { [] }
  public func download(_ file: OtherFile, progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> URL {
    throw MediaFailure.originalGone
  }
}

extension FolderPreview {
  /// The first `count` of a folder's own list (newest first), for a store whose folder list has no
  /// side effects (a catalogue's; not file mode's, which moves search to that folder).
  public static func newest(of list: any MediaList, count: Int) -> FolderPreview {
    FolderPreview(items: (0..<min(count, list.count)).map { list.item(at: $0) }, files: nil, folders: nil)
  }
}

/// One step of the §10 ladder.
public enum LadderEvent: Sendable {
  case image(UIImage, isOriginal: Bool)
  /// The original is on its way; `totalBytes` nil while unknown.
  case loading(doneBytes: Int64, totalBytes: Int64?)
}

public protocol ImageLadder: Sendable {
  /// The best picture already in memory or `tiny.pack`. Called on the main thread for first paint,
  /// so it must return within a frame.
  func cachedImage(for id: MediaID) -> UIImage?
  /// What is already on the phone, quickly and without the network, painted while `thumbnail`
  /// is still on its way. nil when the ladder has nothing quicker than `thumbnail`.
  func placeholder(for item: MediaItem) async -> UIImage?
  /// A grid-sized picture.
  func thumbnail(for item: MediaItem) async -> UIImage?
  /// The person's own face for their round icon, when the desktop sent one (`Person.hasFace`).
  func face(for person: Person) async -> UIImage?
  /// `face(for:)` when it is already in memory. Called on the main thread for first paint.
  func cachedFace(for person: Person) -> UIImage?
  /// Each better picture as it arrives, in place of the last. Throws `MediaFailure` when the
  /// original will not come; whatever was already sent stays on screen.
  func ladder(for item: MediaItem, fittingPixels: CGSize) -> AsyncThrowingStream<LadderEvent, Error>
  /// §8.2 net lane 2: the viewer's ±2.
  func prefetch(_ items: [MediaItem], fittingPixels: CGSize)
  /// A clip's length when the item does not carry one (a folder's clip, before anything measured
  /// it). nil when it cannot be had.
  func length(for item: MediaItem) async -> TimeInterval?
  /// A photo's own facts from the head of its file (date taken, camera, exposure, location). nil
  /// for a clip, or when the file cannot be read.
  func photoFacts(for item: MediaItem) async -> PhotoFacts?
}

public extension ImageLadder {
  func placeholder(for item: MediaItem) async -> UIImage? { nil }
  func face(for person: Person) async -> UIImage? { nil }
  func cachedFace(for person: Person) -> UIImage? { nil }
  func length(for item: MediaItem) async -> TimeInterval? { nil }
  func photoFacts(for item: MediaItem) async -> PhotoFacts? { nil }
}

public enum SearchCapability: Hashable, Sendable {
  case ready
  /// The library's meaning search needs a model this phone cannot run.
  case unsupportedTower
  /// No catalogue yet: the desktop's File search, by name and tag over the folder open in the
  /// library (docs/plans/phone-in-the-app.md §4).
  case filesOnly
}

public protocol SearchService: Sendable {
  func capability() async -> SearchCapability
  func recents() async -> [String]
  func remember(_ query: String) async
  func forget(_ query: String) async
  func forgetAll() async
  /// Honours cancellation: one query at a time, newest wins.
  func search(_ query: String, filters: SearchFilters) async throws -> [SearchHit]
  func filterOptions() async -> SearchFilterOptions
  /// True while a search would be waiting for the model to load. Asked only after a search has
  /// already taken a moment, so a quick answer never mentions it.
  func isWarmingUp() async -> Bool
  /// `search`, with what file search says about it. Honours cancellation as `search` does.
  func answer(_ query: String, filters: SearchFilters) async throws -> SearchAnswer
}

public extension SearchService {
  func answer(_ query: String, filters: SearchFilters) async throws -> SearchAnswer {
    SearchAnswer(hits: try await search(query, filters: filters))
  }
}

public protocol ConnectionService: Sendable {
  /// What is known right now, without waiting, so launch paints the right screen first.
  var current: ConnectionSnapshot { get }
  /// The current state, then every change.
  func updates() -> AsyncStream<ConnectionSnapshot>
  /// Reads the scanned code without pairing, so the person can compare it with the desktop.
  /// Throws `PairingFailure.codeExpired` or `.codeNotReadable`.
  func identify(code: String) async throws -> LibraryIdentity
  /// Called with the identity the person has confirmed matches the desktop, which the core checks
  /// against what the code carries. Finishes when pairing is done; throws `PairingFailure`.
  func pair(code: String, confirmed: LibraryIdentity) -> AsyncThrowingStream<PairingEvent, Error>
  func retry() async
  func forget() async
  /// The sample library's stand-in for a server whose mirror lost a drive (docs/plans/self-host-drives.md
  /// §4; owner 2026-11-12: every phone feature demoable in SAMPLE). Sample mode only; a no-op otherwise.
  func showSampleLostDrive(_ lost: Bool) async
}

public extension ConnectionService {
  func showSampleLostDrive(_ lost: Bool) async {}
}

public protocol CatalogueSync: Sendable {
  /// Whether the copy under way keeps going after the person leaves the app (§8.4): on iOS 26 and
  /// later, only once the system has accepted it as a continued task. False before a copy starts.
  var continuesAfterLeaving: Bool { get }
  /// Finishes when the catalogue is on the phone; throws `CopyFailure`. Cancelling the iteration
  /// stops the copy.
  func firstCopy(overMobileData: Bool) -> AsyncThrowingStream<CopyEvent, Error>
  /// Sound search's download (§9): now, over mobile data too when the person says so. Progress and
  /// the outcome arrive as `ConnectionSnapshot.soundSearch`.
  func downloadSoundSearch(overMobileData: Bool) async
  /// A newer catalogue being copied by itself (not the first copy, which has its own screen): shown
  /// above the tab bar while it comes, then the library lists it. nil when none is; then every change.
  func catalogueActivity() -> AsyncStream<TransferActivity?>
}

public extension CatalogueSync {
  func downloadSoundSearch(overMobileData: Bool) async {}
  func catalogueActivity() -> AsyncStream<TransferActivity?> {
    AsyncStream { $0.yield(nil); $0.finish() }
  }
}

public enum ClipRoute {
  /// AVPlayer can have it; the asset's loader reads from the NAS.
  case stream(AVURLAsset)
  case tooBigToStream(neededMbps: Int, availableMbps: Int, fileBytes: Int64)
  /// A clip the phone can't play that the server converts as it plays (docs/plans/phone-clip-convert.md):
  /// played as `.stream`, and the first wait says it is the server converting.
  case converted(AVURLAsset)
  /// MKV, WebM, AVI, TS, MPEG-2: moments as stills, and the file.
  case notPlayableHere(containerName: String, fileBytes: Int64)
  case unavailable(MediaFailure)
}

public protocol ClipService: Sendable {
  func route(for item: MediaItem) async -> ClipRoute
  func moments(for item: MediaItem) async -> [Moment]
  func still(of item: MediaItem, at seconds: TimeInterval) async -> UIImage?
  /// Copies the whole clip to the phone, ending with `.finished` and the local file.
  func download(_ item: MediaItem) -> AsyncThrowingStream<DownloadEvent, Error>
}

public protocol PhotoSaver: Sendable {
  /// Saves a copy to the phone's Photos library.
  func save(_ item: MediaItem) -> AsyncThrowingStream<TransferProgress, Error>
  /// The original on the phone under its own name, for the share sheet: ends with `.finished`.
  func shareable(_ item: MediaItem) -> AsyncThrowingStream<DownloadEvent, Error>
}

/// Everything the screens need, handed in at launch.
public struct Services: Sendable {
  public private(set) var library: LibraryStore
  public private(set) var images: ImageLadder
  public let search: SearchService
  public let connection: ConnectionService
  public let sync: CatalogueSync
  public let clips: ClipService
  public let saver: PhotoSaver
  /// Phone backup (1.1, §10b).
  public private(set) var backup: BackupService = NoBackup()
  /// Changing the files in the server's folders (file mode, a device that may): none by default.
  public var changes: FolderChanges = NoFolderChanges()

  /// #833: what the desktop blurs, and Show (`SensitiveImages`, wrapped into `images`). nil: nothing
  /// is blurred.
  public var sensitive: (any SensitiveGate)?

  /// The VPN through your server (docs/plans/phone-vpn.md). `NoVPN` until the tunnel extension ships.
  public private(set) var vpn: VPNService = NoVPN()

  /// Albums and kept collections (docs/plans/albums.md §7): none by default.
  public var collections: CollectionsService = NoCollections()

  /// The library's lock PIN (docs/plans/mobile.md §12), checked by the core: none by default.
  public var lockPin: LockPinCheck = NoLockPin()
  /// Clear out (#832 S7): likely junk from this phone's Photos and the server's folders. None by default.
  public var clearOut: ClearOutService = NoClearOut()

  /// The same services over another library, its images and folder changes; every other service
  /// as it was. A wrapper (the sample's changes) starts from this, never from a new `Services`, so a
  /// service added later is never dropped on the way (#865's Clear out was, for a while).
  public func replacing(library: LibraryStore, images: ImageLadder, changes: FolderChanges) -> Services {
    var copy = self
    copy.library = library
    copy.images = images
    copy.changes = changes
    return copy
  }

  /// The same services with this VPN.
  public func with(vpn: VPNService) -> Services {
    var copy = self
    copy.vpn = vpn
    return copy
  }

  public init(library: LibraryStore, images: ImageLadder, search: SearchService,
              connection: ConnectionService, sync: CatalogueSync, clips: ClipService,
              saver: PhotoSaver, backup: BackupService) {
    self.init(library: library, images: images, search: search, connection: connection, sync: sync,
              clips: clips, saver: saver)
    self.backup = backup
  }

  public init(library: LibraryStore, images: ImageLadder, search: SearchService,
              connection: ConnectionService, sync: CatalogueSync, clips: ClipService,
              saver: PhotoSaver) {
    self.library = library
    self.images = images
    self.search = search
    self.connection = connection
    self.sync = sync
    self.clips = clips
    self.saver = saver
  }
}
