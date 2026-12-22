// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Collections (docs/plans/albums.md §0, §7): the owner's albums and the suggestions they kept
// (trips, On this day, ...), one type on every device. An album holds references, never copies:
// an item that has gone stays in it, shown as missing, until the owner removes it.
import Foundation

/// One collection as the Collections view lists it.
public struct CollectionSummary: Identifiable, Hashable, Sendable {
  public enum Kind: String, Hashable, Sendable {
    case album, trip, onThisDay = "on-this-day", person, place, event, highlights
  }

  public let id: String
  public let name: String
  public let kind: Kind
  /// Made by the app (a kept suggestion) rather than by the owner.
  public let fromApp: Bool
  /// Items in it, missing ones included.
  public let count: Int
  public let pinned: Bool
  /// The cover's item, nil when it has none or the cover is not on this phone.
  public let cover: MediaItem?

  public init(id: String, name: String, kind: Kind, fromApp: Bool, count: Int, pinned: Bool, cover: MediaItem?) {
    self.id = id
    self.name = name
    self.kind = kind
    self.fromApp = fromApp
    self.count = count
    self.pinned = pinned
    self.cover = cover
  }
}

/// #833: which item stands for a collection while some pictures are flagged as sensitive content, by
/// the desktop's rule (src/album/album.h `cover_of` with an avoid test): the cover the album stores
/// stays, flagged or not; otherwise the first item that is not flagged, and the flagged first item
/// only when there is no other. Flagged is the desktop's set: Show does not make a picture a cover.
public enum CollectionCover {
  /// `cover` is the core's choice, `chosen` whether the album stores it. `names` (the collection's
  /// items in order) and `find` run only when that cover is flagged: with the blur off the cover is
  /// the core's, and nothing more is read. An item `find` has no answer for (missing) is passed over.
  public static func item(_ cover: MediaItem?, chosen: Bool, flagged: (MediaItem) -> Bool,
                          names: () async -> [String], find: (String) async -> MediaItem?) async -> MediaItem? {
    guard let cover, !chosen, flagged(cover) else { return cover }
    for name in await names() {
      if Task.isCancelled { break }
      if let item = await find(name), !flagged(item) { return item }
    }
    return cover
  }

  /// A suggestion's cover: its own unless that is flagged and another item is not. Keep stores it.
  public static func index(_ cover: Int, in items: [MediaItem], flagged: (MediaItem) -> Bool) -> Int {
    guard items.indices.contains(cover), flagged(items[cover]) else { return cover }
    return items.firstIndex { !flagged($0) } ?? cover
  }
}

/// A deleted collection, kept 30 days in Recently deleted.
public struct DeletedCollection: Identifiable, Hashable, Sendable {
  public let id: String
  public let name: String
  public let count: Int

  public init(id: String, name: String, count: Int) {
    self.id = id
    self.name = name
    self.count = count
  }
}

public struct CollectionsList: Hashable, Sendable {
  /// Pinned first, then the owner's order, then by name.
  public let live: [CollectionSummary]
  public let deleted: [DeletedCollection]
  /// The store could not be read: shown, never changed.
  public let readOnly: Bool

  public init(live: [CollectionSummary], deleted: [DeletedCollection], readOnly: Bool) {
    self.live = live
    self.deleted = deleted
    self.readOnly = readOnly
  }

  public static let empty = CollectionsList(live: [], deleted: [], readOnly: false)
}

/// One item of a collection.
public struct CollectionEntry: Identifiable, Hashable, Sendable {
  /// The entry's own id in the collection (Remove, Make Cover and Move name it).
  public let id: String
  /// Its file's name, shown when it is missing.
  public let name: String
  /// The item as the library shows it; nil when this phone cannot find it now (missing).
  public let item: MediaItem?

  public init(id: String, name: String, item: MediaItem?) {
    self.id = id
    self.name = name
    self.item = item
  }
}

public struct CollectionContents: Hashable, Sendable {
  public let id: String
  public let name: String
  /// In the collection's order.
  public let entries: [CollectionEntry]
  /// The entry shown as its cover.
  public let coverEntry: String?
  /// The server could not be asked: the items not found may only be out of reach, not gone.
  public let unreachable: Bool

  public init(id: String, name: String, entries: [CollectionEntry], coverEntry: String?, unreachable: Bool = false) {
    self.id = id
    self.name = name
    self.entries = entries
    self.coverEntry = coverEntry
    self.unreachable = unreachable
  }
}

/// What a producer (the timeline's trips and On this day, later others) offers. Never stored while
/// it is only offered: Keep stores it as a collection, Dismiss stores that it was dismissed, and
/// either way it is not offered again on any device (its id is stable across recomputation).
public struct CollectionSuggestion: Identifiable, Hashable, Sendable {
  /// Stable: computed from kind, dates, place and people (album.h suggestion_id). "" until the
  /// collections service has named it.
  public var id: String
  public let kind: CollectionSummary.Kind
  /// yyyymmdd, inclusive.
  public let first: Int
  public let last: Int
  /// Part of the id: a trip's whole-degree cell ("38,-10"); "" for none. Never the name shown.
  public let place: String
  public let people: [String]
  public let name: String
  /// Why it is offered ("12 photos from 14 December 2021").
  public let reason: String
  public let items: [MediaItem]
  /// Index into `items`.
  public var cover: Int

  public init(id: String = "", kind: CollectionSummary.Kind, first: Int, last: Int, place: String = "",
              people: [String] = [], name: String, reason: String, items: [MediaItem], cover: Int = 0) {
    self.id = id
    self.kind = kind
    self.first = first
    self.last = last
    self.place = place
    self.people = people
    self.name = name
    self.reason = reason
    self.items = items
    self.cover = cover
  }
}

/// Something that offers suggestions: the slot the timeline's trips and On this day plug into.
public protocol SuggestionSource: Sendable {
  func suggestions() async -> [CollectionSuggestion]
}

public enum CollectionFailure: Error, Hashable, Sendable {
  /// No library, or its collections cannot be kept on this phone.
  case unavailable
  /// The store could not be read: it is kept as it is, and nothing is changed.
  case readOnly
  /// The collection or entry is not there any more, or the name is empty or too long.
  case refused
  /// It could not be saved.
  case notSaved
  /// This item cannot be put in a collection (not found on the server).
  case itemNotNamed
}

public protocol CollectionsService: Sendable {
  /// Whether this library has collections on this phone (a paired library, or the sample).
  func isAvailable() async -> Bool
  func list() async throws -> CollectionsList
  func contents(of id: String) async throws -> CollectionContents
  /// The new collection's id.
  func create(named name: String, with items: [MediaItem]) async throws -> String
  func rename(_ id: String, to name: String) async throws
  func delete(_ id: String) async throws
  func restore(_ id: String) async throws
  func add(_ items: [MediaItem], to id: String) async throws
  func remove(entries: [String], from id: String) async throws
  /// Moves an entry to just before `before` (nil: to the end).
  func move(entry: String, before: String?, in id: String) async throws
  /// nil: the first item.
  func setCover(_ entry: String?, of id: String) async throws
  func setPinned(_ pinned: Bool, _ id: String) async throws
  /// Moves a collection to just before `before` in the view (nil: to the end).
  func order(_ id: String, before: String?) async throws
  /// The collections the item is in.
  func containing(_ item: MediaItem) async -> Set<String>
  /// What the producers offer now, less what the owner already answered, each with its id.
  func pending() async -> [CollectionSuggestion]
  /// The kept collection's id.
  func keep(_ suggestion: CollectionSuggestion) async throws -> String
  func dismiss(_ suggestion: CollectionSuggestion) async throws
}

/// No collections: a library that has none, and the screens' default.
public struct NoCollections: CollectionsService {
  public init() {}
  public func isAvailable() async -> Bool { false }
  public func list() async throws -> CollectionsList { .empty }
  public func contents(of id: String) async throws -> CollectionContents { throw CollectionFailure.unavailable }
  public func create(named name: String, with items: [MediaItem]) async throws -> String { throw CollectionFailure.unavailable }
  public func rename(_ id: String, to name: String) async throws { throw CollectionFailure.unavailable }
  public func delete(_ id: String) async throws { throw CollectionFailure.unavailable }
  public func restore(_ id: String) async throws { throw CollectionFailure.unavailable }
  public func add(_ items: [MediaItem], to id: String) async throws { throw CollectionFailure.unavailable }
  public func remove(entries: [String], from id: String) async throws { throw CollectionFailure.unavailable }
  public func move(entry: String, before: String?, in id: String) async throws { throw CollectionFailure.unavailable }
  public func setCover(_ entry: String?, of id: String) async throws { throw CollectionFailure.unavailable }
  public func setPinned(_ pinned: Bool, _ id: String) async throws { throw CollectionFailure.unavailable }
  public func order(_ id: String, before: String?) async throws { throw CollectionFailure.unavailable }
  public func containing(_ item: MediaItem) async -> Set<String> { [] }
  public func pending() async -> [CollectionSuggestion] { [] }
  public func keep(_ suggestion: CollectionSuggestion) async throws -> String { throw CollectionFailure.unavailable }
  public func dismiss(_ suggestion: CollectionSuggestion) async throws { throw CollectionFailure.unavailable }
}
