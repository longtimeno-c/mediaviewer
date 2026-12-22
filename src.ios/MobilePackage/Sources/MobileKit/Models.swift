// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md: the value types the screens read. Plain data, nothing about how the
// core stores it.
import Foundation

public struct MediaID: Hashable, Sendable {
  /// The core's id for the item: in the catalogue, the decimal `assets.id`.
  public let raw: String
  /// Which opened catalogue the id belongs to (0: not from one). A new generation can reuse an
  /// id for another picture, so two generations' items are never equal.
  public let catalogue: UInt64
  public init(_ raw: String, catalogue: UInt64 = 0) {
    self.raw = raw
    self.catalogue = catalogue
  }
}

public enum MediaKind: Hashable, Sendable { case photo, clip }

public struct MediaItem: Identifiable, Hashable, Sendable {
  public let id: MediaID
  public let kind: MediaKind
  public let capturedAt: Date
  public let pixelWidth: Int
  public let pixelHeight: Int
  /// Clips only.
  public let duration: TimeInterval?
  public let fileName: String
  /// The shape when `pixelWidth` is 0: the catalogue knows a picture's shape from its tile, not
  /// its size.
  public let aspectHint: Double?

  public init(id: MediaID, kind: MediaKind, capturedAt: Date, pixelWidth: Int, pixelHeight: Int,
              duration: TimeInterval?, fileName: String, aspectHint: Double? = nil) {
    self.id = id
    self.kind = kind
    self.capturedAt = capturedAt
    self.pixelWidth = pixelWidth
    self.pixelHeight = pixelHeight
    self.duration = duration
    self.fileName = fileName
    self.aspectHint = aspectHint
  }

  public var aspect: Double {
    if pixelHeight > 0 { return Double(pixelWidth) / Double(pixelHeight) }
    return aspectHint ?? 1
  }
}

/// A place inside a clip that a search or the index knows about.
public struct Moment: Identifiable, Hashable, Sendable {
  public enum Kind: Hashable, Sendable { case speech, scene, wordsOnScreen, sound }
  public let seconds: TimeInterval
  public let kind: Kind
  /// What was said, what is on screen, or a short name for the scene.
  public let text: String
  public var id: TimeInterval { seconds }

  public init(seconds: TimeInterval, kind: Kind, text: String) {
    self.seconds = seconds
    self.kind = kind
    self.text = text
  }
}

public struct SearchHit: Identifiable, Hashable, Sendable {
  public let item: MediaItem
  /// A speech or scene hit opens the clip at this moment.
  public let moment: Moment?
  /// File search: the tag a match was found in ("Canon EOS R5"), shown under its tile; nil for a
  /// name match and for the catalogue's search.
  public let why: String?
  public var id: String { item.id.raw + (moment.map { "@\($0.seconds)" } ?? "") }

  public init(item: MediaItem, moment: Moment?, why: String? = nil) {
    self.item = item
    self.moment = moment
    self.why = why
  }
}

/// One search's answer. The catalogue's search fills `hits` only; file search (a library with no
/// catalogue, docs/plans/phone-in-the-app.md §4) also says what it searched.
public struct SearchAnswer: Sendable {
  public struct Progress: Hashable, Sendable {
    public let done: Int
    public let total: Int
    public init(done: Int, total: Int) {
      self.done = done
      self.total = total
    }
  }

  public let hits: [SearchHit]
  /// File search: how many files the folder searched holds ("N of M").
  public let outOf: Int?
  /// File search: the folder searched, by name; nil when no folder is open.
  public let folderName: String?
  /// File search: tags still being read in that folder; nil once all are.
  public let readingTags: Progress?

  public init(hits: [SearchHit], outOf: Int? = nil, folderName: String? = nil, readingTags: Progress? = nil) {
    self.hits = hits
    self.outOf = outOf
    self.folderName = folderName
    self.readingTags = readingTags
  }
}

public struct Folder: Identifiable, Hashable, Sendable {
  public let id: String
  public let name: String
  /// Everything in this folder and the folders beneath it; -1 when that is not known (a NAS
  /// folder in file mode, which is never walked).
  public let itemCount: Int
  public let hasSubfolders: Bool
  /// The drive that holds it is not connected to the server now (unplugged, a share not mounted;
  /// docs/plans/self-hosted.md §6): shown, said so, and never opened until it is back.
  public let offline: Bool
  /// Documents and audio a catalogue indexed in it and beneath (never grid items); 0 when unknown.
  public let fileCount: Int

  public init(id: String, name: String, itemCount: Int, hasSubfolders: Bool, offline: Bool = false, fileCount: Int = 0) {
    self.id = id
    self.name = name
    self.itemCount = itemCount
    self.hasSubfolders = hasSubfolders
    self.offline = offline
    self.fileCount = fileCount
  }
}

/// A folder's tile (LibraryStore.preview): the pictures on it and, in file mode, what the folder
/// holds directly (a catalogue's folders carry their count in `Folder.itemCount`).
public struct FolderPreview: Equatable, Sendable {
  public let items: [MediaItem]
  /// Photos and clips directly inside; nil when not known.
  public let files: Int?
  /// Folders directly inside; nil when not known.
  public let folders: Int?
  /// Other files directly inside (PDFs, saves, archives); nil when not known.
  public let others: Int?

  public init(items: [MediaItem], files: Int?, folders: Int?, others: Int? = nil) {
    self.items = items
    self.files = files
    self.folders = folders
    self.others = others
  }

  public static let empty = FolderPreview(items: [], files: nil, folders: nil)
}

/// A file in a NAS folder that is not a photo or a clip (a PDF, a game's save, an archive): listed by
/// name, opened by the phone's own preview (Quick Look), never decoded by MediaViewer.
public struct OtherFile: Identifiable, Hashable, Sendable {
  public let id: String
  public let name: String
  public let bytes: Int64
  public let modified: Date

  public init(id: String, name: String, bytes: Int64, modified: Date) {
    self.id = id
    self.name = name
    self.bytes = bytes
    self.modified = modified
  }

  /// "pdf", lower case; "" for a name with none.
  public var fileExtension: String {
    guard let dot = name.lastIndex(of: "."), dot != name.startIndex else { return "" }
    return name[name.index(after: dot)...].lowercased()
  }

  public enum Family: Sendable { case pdf, text, sheet, slides, archive, audio, code, disc, other }

  public var family: Family {
    switch fileExtension {
    case "pdf": return .pdf
    case "txt", "md", "rtf", "doc", "docx", "pages", "odt", "nfo", "log": return .text
    case "xls", "xlsx", "csv", "numbers", "ods": return .sheet
    case "ppt", "pptx", "key", "odp": return .slides
    case "zip", "7z", "rar", "tar", "gz", "tgz", "bz2", "xz": return .archive
    case "mp3", "m4a", "m4p", "wav", "flac", "aac", "ogg", "opus", "aiff": return .audio
    case "json", "xml", "html", "htm", "ini", "cfg", "yaml", "yml", "lua", "py", "js", "sh", "bat": return .code
    case "iso", "img", "bin", "cue", "dmg", "nds", "gba", "gb", "gbc", "nes", "sfc", "smc", "n64", "z64", "chd", "cia", "3ds", "nsp", "xci", "sav", "srm":
      return .disc
    default: return .other
    }
  }
}

public struct Person: Identifiable, Hashable, Sendable {
  public let id: String
  public let name: String
  public let itemCount: Int
  /// The item whose picture stands for this person.
  public let face: MediaItem
  /// The desktop sent their own face, cut as its People covers are (`ImageLadder.face(for:)`);
  /// false from an older desktop, which sends only `face`'s picture.
  public let hasFace: Bool

  public init(id: String, name: String, itemCount: Int, face: MediaItem, hasFace: Bool = false) {
    self.id = id
    self.name = name
    self.itemCount = itemCount
    self.face = face
    self.hasFace = hasFace
  }
}

/// One month's stretch of a list. Newest first, as the list is.
public struct MonthRange: Hashable, Sendable {
  public let key: Int
  public let date: Date
  public let range: Range<Int>

  public init(key: Int, date: Date, range: Range<Int>) {
    self.key = key
    self.date = date
    self.range = range
  }
}

/// A library's worth of items, read one at a time. The core can back this with rows it already has
/// mapped, so a 100,000-item library is not copied into Swift values (§9's memory budget).
public protocol MediaList: Sendable {
  var count: Int { get }
  var months: [MonthRange] { get }
  /// #814: a timeline's days (LibraryStore.timeline), newest first, No date last; empty for
  /// every other list.
  var days: [DayRange] { get }
  /// Called on the main thread for what is on screen, so it must return within a frame.
  func item(at index: Int) -> MediaItem
}

extension MediaList {
  public var days: [DayRange] { [] }
}

/// #814: one day of a timeline: the day it was taken (yyyymmdd, the capture time's own calendar,
/// never moved by the phone's time zone), or 0 for the items with no trustworthy capture time.
public struct DayRange: Hashable, Sendable {
  public let key: Int
  public let range: Range<Int>
  /// The item that stands for the day.
  public let cover: MediaItem?

  public init(key: Int, range: Range<Int>, cover: MediaItem?) {
    self.key = key
    self.range = range
    self.cover = cover
  }

  public var isUndated: Bool { key == 0 }
  public var month: Int { key / 100 }
  public var year: Int { key / 10000 }
}

/// #815: a memory: the same day in an earlier year, or a trip away from home.
/// #815: On this day or a trip, as a suggested collection of the albums model (owner, 2026-12-14:
/// one collection type for albums, trips and On this day; docs/plans/albums.md §8). `id` is the
/// core's stable id (timeline::suggestion_id), the same on every device and every run, so a kept
/// or dismissed suggestion stays so.
public struct Memory: Identifiable, Hashable, Sendable {
  public enum Kind: Hashable, Sendable { case onThisDay, trip }
  public let kind: Kind
  public let first: Int  // yyyymmdd
  public let last: Int   // inclusive
  public let count: Int
  public let cover: MediaItem?
  /// A trip's place ("Lisbon"); "" when the library has no place names (Places was not on the Mac).
  public let name: String

  /// The collection's stable id: albums' suggestion_id (src/album/album.h), 32 hex. The core
  /// gives it; `collectionID` works it out the same way where the core is not asked.
  public let id: String

  public init(kind: Kind, first: Int, last: Int, count: Int, cover: MediaItem?, name: String, id: String? = nil) {
    self.id = id ?? Memory.collectionID(kind: kind, first: first, last: last, place: "")
    self.kind = kind
    self.first = first
    self.last = last
    self.count = count
    self.cover = cover
    self.name = name
  }

  /// albums' suggestion_id: two FNV-1a 64-bit hashes of "mv.collection.v1|kind|first|last|place|"
  /// (no people), as 32 lowercase hex. `place` is a trip's whole-degree cell ("38,-10"), "" none.
  public static func collectionID(kind: Kind, first: Int, last: Int, place: String) -> String {
    let name = kind == .trip ? "trip" : "on-this-day"
    let text = Array("mv.collection.v1|\(name)|\(first)|\(last)|\(kind == .trip ? place : "")|".utf8)
    func fnv(_ basis: UInt64) -> UInt64 {
      text.reduce(basis) { ($0 ^ UInt64($1)) &* 0x100000001b3 }
    }
    let hex = { (v: UInt64) in String(repeating: "0", count: 16 - String(v, radix: 16).count) + String(v, radix: 16) }
    return hex(fnv(0xcbf29ce484222325)) + hex(fnv(0x84222325cbf29ce4))
  }

  /// Whether `day` is On this day for `today` (yyyymmdd), timeline::on_this_day's rule: the same
  /// month and day in an earlier year, and on 28 February of a year without a 29th, the 29ths of
  /// earlier leap years too.
  public static func onThisDay(_ day: Int, today: Int) -> Bool {
    let (y, md) = (today / 10000, today % 10000)
    guard day != 0, day / 10000 < y else { return false }
    if day % 10000 == md { return true }
    let leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0
    return md == 228 && !leap && day % 10000 == 229
  }

  /// LibraryStore.timeline(days:)'s words for it.
  public var days: String { first == last ? String(first) : "\(first)-\(last)" }
}

/// A list already in memory: results the core has handed over, and small or test libraries.
public struct ArrayMediaList: MediaList {
  private let items: [MediaItem]
  public let months: [MonthRange]
  public private(set) var days: [DayRange] = []

  /// `items` are newest first. Splits them in one pass, so call this off the main thread.
  /// A timeline listing: `days` as the core gave them, in position order.
  public init(_ items: [MediaItem], days: [DayRange]) {
    self.init(items)
    self.days = days
  }

  public init(_ items: [MediaItem]) {
    self.items = items
    let calendar = Calendar.current
    var months: [MonthRange] = []
    var start = 0
    var key = -1
    var date = Date.distantPast
    for (index, item) in items.enumerated() {
      let parts = calendar.dateComponents([.year, .month], from: item.capturedAt)
      let current = (parts.year ?? 0) * 100 + (parts.month ?? 0)
      guard current != key else { continue }
      if index > start || key != -1 { months.append(MonthRange(key: key, date: date, range: start..<index)) }
      start = index
      key = current
      date = item.capturedAt
    }
    if key != -1 { months.append(MonthRange(key: key, date: date, range: start..<items.count)) }
    self.months = months
  }

  public var count: Int { items.count }
  public func item(at index: Int) -> MediaItem { items[index] }
}

extension ArrayMediaList {
  /// #814: a timeline of items that carry their own dates (fixtures, file mode): by the phone's
  /// calendar day of `capturedAt`, newest first. A catalogue's timeline comes from the core,
  /// which knows which items have no capture time; here every item has a day.
  public static func timeline(_ items: [MediaItem], days wanted: String? = nil) -> ArrayMediaList {
    let calendar = Calendar.current
    func key(_ d: Date) -> Int {
      let c = calendar.dateComponents([.year, .month, .day], from: d)
      return (c.year ?? 0) * 10000 + (c.month ?? 0) * 100 + (c.day ?? 0)
    }
    let ranges = wanted.flatMap(DayRanges.init)
    let sorted = items.filter { ranges?.contains(key($0.capturedAt)) ?? true }
      .sorted { $0.capturedAt > $1.capturedAt }
    var list = ArrayMediaList(sorted)
    var days: [DayRange] = []
    var start = 0
    for i in sorted.indices where i == sorted.count - 1 || key(sorted[i].capturedAt) != key(sorted[i + 1].capturedAt) {
      let range = start..<(i + 1)
      days.append(DayRange(key: key(sorted[i].capturedAt), range: range, cover: sorted[range.lowerBound + range.count / 2]))
      start = i + 1
    }
    list.days = days
    return list
  }

  /// A timeline without some items, keeping the days the core gave (No date included): never
  /// worked out again from capture dates, which for a catalogue row fall back to the file's time.
  /// A day left empty goes; a day whose cover went takes its middle item.
  public static func timeline(_ list: any MediaList, without gone: (MediaItem) -> Bool) -> ArrayMediaList {
    var items: [MediaItem] = []
    var days: [DayRange] = []
    for day in list.days {
      let start = items.count
      var cover: MediaItem?
      for i in day.range {
        let item = list.item(at: i)
        guard !gone(item) else { continue }
        items.append(item)
        if item.id == day.cover?.id { cover = item }
      }
      guard items.count > start else { continue }
      let range = start..<items.count
      days.append(DayRange(key: day.key, range: range, cover: cover ?? items[start + range.count / 2]))
    }
    var out = ArrayMediaList(items)
    out.days = days
    return out
  }
}

/// "20240601-20240630,20230614" or "none", as the core reads them (timeline::parse_ranges).
public struct DayRanges: Sendable {
  public let ranges: [ClosedRange<Int>]
  public let undated: Bool

  public init?(_ text: String) {
    var ranges: [ClosedRange<Int>] = []
    var undated = false
    for part in text.split(separator: ",", omittingEmptySubsequences: false) {
      if part == "none" { undated = true; continue }
      let ends = part.split(separator: "-").compactMap { Int($0) }
      guard (1...2).contains(ends.count), let a = ends.first, let b = ends.last, a <= b else { return nil }
      ranges.append(a...b)
    }
    self.ranges = ranges
    self.undated = undated
  }

  public func contains(_ day: Int) -> Bool { day == 0 ? undated : ranges.contains { $0.contains(day) } }
}

public enum LibraryScope: Hashable, Sendable {
  case everything
  case folder(Folder)
  case person(Person)
}

public struct MediaDetails: Hashable, Sendable {
  public let place: String?
  public let camera: String?
  public let lens: String?
  public let exposure: String?
  public let folderPath: String
  public let formatName: String
  public let fileBytes: Int64

  public init(place: String?, camera: String?, lens: String?, exposure: String?, folderPath: String,
              formatName: String, fileBytes: Int64) {
    self.place = place
    self.camera = camera
    self.lens = lens
    self.exposure = exposure
    self.folderPath = folderPath
    self.formatName = formatName
    self.fileBytes = fileBytes
  }
}

/// A photo's own facts, read from the file's head when its details are shown (the desktop's
/// Summary rows): right even when the catalogue dated it by the file's time.
public struct PhotoFacts: Hashable, Sendable {
  public var capturedAt: Date?
  public var location: GeoPoint?
  public var width = 0
  public var height = 0
  public var camera: String?
  public var lens: String?
  public var exposure: String?
  public var colourSpace: String?
  public var madeWith: String?
  /// -1 (rejected) to 5; nil when unrated.
  public var rating: Int?
  public var comment: String?

  public init() {}
}

public struct GeoPoint: Hashable, Sendable {
  public let latitude: Double
  public let longitude: Double
  /// Metres above sea level; negative below.
  public let altitude: Double?

  public init(latitude: Double, longitude: Double, altitude: Double? = nil) {
    self.latitude = latitude
    self.longitude = longitude
    self.altitude = altitude
  }
}

/// Why a picture or a clip could not come from the NAS. The screens own the words.
public enum MediaFailure: Error, Hashable, Sendable {
  case synologyUnreachable
  case originalGone
  case notThereYet
  /// The NAS service has no folder named for the share this file is on.
  case folderNotOnNAS
  /// ImageIO cannot decode it; `format` is the name a person knows ("Sony ARW").
  case cannotDecode(format: String)
  case serviceTooOld
  case publisherChanged
  /// The person has not let MediaViewer add to Photos.
  case photosNotAllowed
}

// MARK: Connection

/// One address the phone tried, and why it did not answer.
public struct AddressFailure: Hashable, Sendable, Identifiable {
  public let address: String
  public let reason: String
  public var id: String { address }

  public init(address: String, reason: String) {
    self.address = address
    self.reason = reason
  }
}

/// Settings the core reads as well as the screen (docs/plans/nas-relay.md §9.2).
public enum LinkPreferences {
  /// "Faster direct connection on mobile data": once on the person's relay, try a direct path on
  /// mobile data too (on Wi-Fi it is always tried). On unless switched off (owner, 2026-11-12).
  public static let directOnMobileData = "directPathOnMobileData"
  public static func directOnMobileDataEnabled(_ defaults: UserDefaults = .standard) -> Bool {
    defaults.object(forKey: directOnMobileData) as? Bool ?? true
  }
  /// "Show server folders": the Library lists the server's folders live (file mode) even when a
  /// catalogue is here, as a library with none does (owner, 2026-11-29). Off unless switched on.
  public static let serverFolders = "libraryServerFolders"
}

public enum SynologyState: Hashable, Sendable {
  /// `relayed`: through the person's own relay (docs/plans/nas-relay.md); overInternet is true too,
  /// so the mobile-data rules are the same as over the internet.
  case reachable(address: String, overInternet: Bool, relayed: Bool = false)
  case unreachable([AddressFailure])
  case reachableOnlyOnItsOwnNetwork
  case serviceTooOld
  case publisherChanged
  /// The computer removed this phone from the library.
  case deviceRevoked
  /// This phone's time-limited access ended (docs/plans/nas-owner-and-guests.md §8.2). Not a
  /// removal: if the owner extends it, the phone gets straight back in.
  case accessEnded
}

public struct CatalogueInfo: Hashable, Sendable {
  public enum Source: Hashable, Sendable { case synology, nearbyMac }
  public let source: Source
  public let updatedAt: Date
  public let itemCount: Int
  /// Rises when a new computer takes the library over with the old one's signature (§5, rule 5).
  public let epoch: UInt64

  public init(source: Source, updatedAt: Date, itemCount: Int, epoch: UInt64 = 0) {
    self.source = source
    self.updatedAt = updatedAt
    self.itemCount = itemCount
    self.epoch = epoch
  }
}

/// Sound search (§9, "Sound search"): the catalogue carries what each clip sounds like; the phone
/// downloads once the half of the Mac's sound model that reads a typed query.
public enum SoundSearchState: Hashable, Sendable {
  /// No library, or its clips were not listened to by the model a phone can run.
  case notNeeded
  /// The download waits for Wi-Fi unless the person allows mobile data; the size comes first (§8.4).
  case waitingForWiFi(totalBytes: Int64)
  case downloading(doneBytes: Int64, totalBytes: Int64)
  case ready
  case unavailable(SoundSearchProblem)
}

public enum SoundSearchProblem: Hashable, Sendable {
  /// The download did not answer; it is tried again on the next connection.
  case offline
  case notEnoughSpace
  /// This version's model is no longer where it was published: an app update brings another.
  case gone
  /// What arrived was not the model this version expects, and was deleted.
  case rejected
}

public struct ConnectionSnapshot: Hashable, Sendable {
  public let hasLibrary: Bool
  public let synology: SynologyState
  public let macNearby: Bool
  public let catalogue: CatalogueInfo?
  public let cacheBytes: Int64
  /// Which paired library this snapshot is about ("" with none), stamped when it is published, so a
  /// late snapshot is never read as another library's.
  public var libraryID: String = ""
  /// The sample library (§11.1), read from its static folder on GitHub rather than a Synology. The
  /// app says so wherever the library's source is named.
  public var isSample = false
  /// The paired library's name, as its code gave it ("" with none): said when something would replace it.
  public var libraryName = ""
  /// Whether search hears clips, and the download that makes it (stamped when published).
  public var soundSearch: SoundSearchState = .notNeeded
  /// When this phone's access ends, as the service last said it (on the service's clock); nil for
  /// a phone with no time limit.
  public var accessUntil: Date? = nil
  /// The library has no catalogue yet, and is its NAS's folders (docs/plans/phone-in-the-app.md
  /// §4): browsed folder by folder and searched by name and tag. Ends when a catalogue arrives.
  public var fileMode = false
  /// The server's combined drives as its caps said at the last connect (docs/plans/self-host-drives.md
  /// §4): 0 healthy or none, 1 rebuilding, 2 degraded (a mirror lost a drive), 3 offline, 4 failing.
  public var serverStorage: Int32 = 0
  /// The sentence for `serverStorage` ("Your server's mirror lost a drive. …"); "" when healthy.
  public var serverStorageWords = ""
  /// The library's owner requires the app locked with Face ID or the passcode (docs/plans/mobile.md
  /// §12), as the service last said; kept with the pairing, so it holds offline too.
  public var lockRequired = false
  /// With it, the library's lock PIN as its verifier (MobileKit LockPin), as the service last said;
  /// nil when the owner set none. A phone without Face ID, and an Apple TV, open the library with it.
  public var lockPin: String?

  public init(hasLibrary: Bool, synology: SynologyState, macNearby: Bool, catalogue: CatalogueInfo?,
              cacheBytes: Int64) {
    self.hasLibrary = hasLibrary
    self.synology = synology
    self.macNearby = macNearby
    self.catalogue = catalogue
    self.cacheBytes = cacheBytes
  }

  /// A phone with nothing paired.
  public static let noLibrary = ConnectionSnapshot(
    hasLibrary: false, synology: .unreachable([]), macNearby: false, catalogue: nil, cacheBytes: 0)
}

// MARK: Pairing and copying

/// What the code says it pairs with (§7.4). The desktop shows the same two things, and the person
/// confirms they match, so a fake code cannot quietly pair the phone with someone else's server.
public struct LibraryIdentity: Hashable, Sendable {
  public let name: String
  /// Short enough to compare by eye: "7F3A 92C1".
  public let fingerprint: String
  /// The sample library's code: nothing on a computer to compare with.
  public let isSample: Bool
  /// A guest code (docs/plans/nas-owner-and-guests.md §8.2): how long access lasts from pairing,
  /// as the code says. nil for an ordinary code. The NAS holds the real limit.
  public let guestFor: TimeInterval?
  /// The library's owner requires the app locked (docs/plans/mobile.md §12): the phone asks for
  /// Face ID or its passcode before it pairs, and locks from the first launch.
  public let lockRequired: Bool
  /// With it, the owner set the library's lock PIN: a phone with no passcode, and an Apple TV, may
  /// pair, and open the library with the PIN the first connect brings. Without it, a lock-required
  /// library needs the owner's check (and an Apple TV can't open it).
  public let lockPin: Bool

  public init(name: String, fingerprint: String, isSample: Bool = false, guestFor: TimeInterval? = nil,
              lockRequired: Bool = false, lockPin: Bool = false) {
    self.name = name
    self.fingerprint = fingerprint
    self.isSample = isSample
    self.guestFor = guestFor
    self.lockRequired = lockRequired
    self.lockPin = lockRequired && lockPin
  }
}

public enum PairingStep: Int, CaseIterable, Hashable, Sendable {
  case mac, synology, outsideRoute
}

public enum OutsideRouteResult: Hashable, Sendable {
  case reachable
  case reachableOnlyOnItsOwnNetwork
  /// An iPad without mobile data skips the test and says so.
  case skippedNoMobileData
}

public enum PairingEvent: Hashable, Sendable {
  case working(PairingStep)
  case passed(PairingStep)
  /// Not done by this build (the Mac step until nearby sync exists).
  case skipped(PairingStep)
  case outsideRoute(OutsideRouteResult)
}

public enum PairingFailure: Error, Hashable, Sendable {
  case codeExpired
  case codeNotReadable
  case synologyUnreachable([AddressFailure])
  case serviceTooOld
  /// It answered with something not signed by the key the code pins (the sample library's list).
  case catalogueRejected
}

public enum CopyEvent: Hashable, Sendable {
  /// Copies wait for Wi-Fi unless the person taps; the size is shown first.
  case waitingForWiFi(totalBytes: Int64)
  case copying(doneBytes: Int64, totalBytes: Int64)
  /// Back after the app was left on a system that stops the copy when it is.
  case resuming(doneBytes: Int64, totalBytes: Int64)
}

public struct SearchDateRange: Identifiable, Hashable, Sendable {
  public let id: String
  /// "This month", "2025".
  public let label: String
  public let from: Date
  public let to: Date

  public init(id: String, label: String, from: Date, to: Date) {
    self.id = id
    self.label = label
    self.from = from
    self.to = to
  }
}

public struct SearchFilters: Hashable, Sendable {
  public var person: Person?
  public var place: String?
  public var date: SearchDateRange?
  public var camera: String?
  public var kind: MediaKind?

  public init(person: Person? = nil, place: String? = nil, date: SearchDateRange? = nil, camera: String? = nil,
              kind: MediaKind? = nil) {
    self.person = person
    self.place = place
    self.date = date
    self.camera = camera
    self.kind = kind
  }

  public var isEmpty: Bool { self == SearchFilters() }
}

/// What this library can be narrowed by. An empty list hides that filter.
public struct SearchFilterOptions: Hashable, Sendable {
  public let people: [Person]
  public let places: [String]
  public let dates: [SearchDateRange]
  public let cameras: [String]

  public init(people: [Person], places: [String], dates: [SearchDateRange], cameras: [String]) {
    self.people = people
    self.places = places
    self.dates = dates
    self.cameras = cameras
  }

  public static let none = SearchFilterOptions(people: [], places: [], dates: [], cameras: [])
}

/// Long work that carries on while the person uses the app, such as a phone backup. It shows above
/// the tab bar only while it runs.
public struct TransferActivity: Hashable, Sendable {
  /// "1,204 of 18,320 backed up · 17,116 to go"
  public let line: String
  /// The same, for when space is short: "1,204 of 18,320".
  public let shortLine: String
  /// nil while how far along is unknown.
  public let fraction: Double?

  public init(line: String, shortLine: String, fraction: Double?) {
    self.line = line
    self.shortLine = shortLine
    self.fraction = fraction
  }
}

public enum CopyFailure: Error, Hashable, Sendable {
  case synologyUnreachable
  case notEnoughSpace(neededBytes: Int64)
  /// What arrived does not match what the computer published and signed.
  case catalogueRejected
  /// This phone's time-limited access ended (nas-owner-and-guests.md §8.2): nothing is copied.
  case accessEnded
}

public enum DownloadEvent: Sendable {
  case progress(TransferProgress)
  /// The whole file, on the phone.
  case finished(URL)
}

public struct TransferProgress: Hashable, Sendable {
  public let doneBytes: Int64
  public let totalBytes: Int64

  public init(doneBytes: Int64, totalBytes: Int64) {
    self.doneBytes = doneBytes
    self.totalBytes = totalBytes
  }
}
