// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Collections on the phone (docs/plans/albums.md §7): one store file per library under Application
// Support/albums (src/mobile/mv_mobile_albums.h), with the desktop's verbs. An item is named as the
// desktop names a paired server's file, remote:<server>/<root>/<path>, so the store can be synced
// with the server's later (slice 2) without renaming anything. The phone finds each item again in
// the catalogue on the phone (mv_asset_find), or in the server's folder in file mode; one it cannot
// find is shown as missing, never dropped.
import CMobileLink
import Foundation
import MobileKit
import MobileLinkSupport

public final class LinkCollections: CollectionsService, @unchecked Sendable {
  let connection: LinkConnection
  private let files: LinkFiles
  /// A catalogue item by its id in the generation the screens show (MobileCore), nil when it has none.
  let catalogueItem: @Sendable (Int64) async -> MediaItem?
  /// What the producers offer (the timeline's trips and On this day, when they are switched on).
  private let sources: @Sendable (LinkCollections) -> [SuggestionSource]
  /// Runs before the first call for a library with no store yet (the sample's demo albums); false
  /// when it could not yet (no catalogue), so it is tried again on the next call.
  private let seed: (@Sendable (LinkCollections, URL) async -> Bool)?
  private let lock = NSLock()
  private var seeding: [String: Task<Bool, Never>] = [:]

  public init(connection: LinkConnection, files: LinkFiles, catalogueItem: @escaping @Sendable (Int64) async -> MediaItem?,
              sources: @escaping @Sendable (LinkCollections) -> [SuggestionSource] = { _ in [] },
              seed: (@Sendable (LinkCollections, URL) async -> Bool)? = nil) {
    self.connection = connection
    self.files = files
    self.catalogueItem = catalogueItem
    self.sources = sources
    self.seed = seed
  }

  // MARK: The store

  /// Application Support/albums: kept out of the library folder Forget's core removal clears, and
  /// removed by Forget all the same (forgetAll).
  static let folder: URL = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
    .appendingPathComponent("albums", isDirectory: true)

  /// One library's store: Application Support/albums/albums-<library id>.json.
  public static func storeFile(for libraryID: String) -> URL {
    let name = String(libraryID.unicodeScalars.filter { CharacterSet.alphanumerics.contains($0) || $0 == "-" })
    return folder.appendingPathComponent("albums-\(name.isEmpty ? "library" : name).json")
  }

  /// Forget: every library's store closed and deleted. Off the main thread.
  static func forgetAll() {
    let stores = (try? FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? []
    for file in stores { _ = mv_mobile_albums_forget(file.path) }
    try? FileManager.default.removeItem(at: folder)
  }

  private var libraryID: String? {
    let now = connection.current
    return now.hasLibrary && !now.libraryID.isEmpty ? now.libraryID : nil
  }

  public var isSample: Bool { connection.current.isSample }

  /// The store's file, after the seed has run for it; nil with no library. Every call waits for
  /// the one seed in flight, so none sees the store half made.
  private func store() async -> URL? {
    guard let id = libraryID else { return nil }
    let file = Self.storeFile(for: id)
    guard let seed else { return file }
    let task: Task<Bool, Never> = lock.withLock {
      if let running = seeding[id] { return running }
      let made = Task<Bool, Never> { [self] in
        FileManager.default.fileExists(atPath: file.path) ? true : await seed(self, file)
      }
      seeding[id] = made
      return made
    }
    if !(await task.value) { lock.withLock { if seeding[id] == task { seeding[id] = nil } } }
    return file
  }

  /// One verb; the answer parsed.
  private func call(_ request: [String: Any], in file: URL? = nil) async throws -> [String: Any] {
    var target = file
    if target == nil { target = await store() }
    guard let target else { throw CollectionFailure.unavailable }
    return try await Self.call(request, file: target)
  }

  static func call(_ request: [String: Any], file: URL) async throws -> [String: Any] {
    let body = try JSONSerialization.data(withJSONObject: request)
    let text = String(decoding: body, as: UTF8.self)
    return try await onLinkQueue { () throws -> [String: Any] in
      var out: UnsafeMutablePointer<CChar>?
      let status = mv_mobile_albums_call(file.path, text, &out)
      defer { mv_mobile_albums_free(out) }
      switch status {
      case MV_ALBUMS_OK: break
      case MV_ALBUMS_READ_ONLY: throw CollectionFailure.readOnly
      case MV_ALBUMS_INVALID: throw CollectionFailure.refused
      default: throw CollectionFailure.notSaved
      }
      guard let out, let data = String(cString: out).data(using: .utf8),
            let json = try JSONSerialization.jsonObject(with: data) as? [String: Any] else { return [:] }
      return json
    }
  }

  // MARK: Items and their names

  /// This library's server as remote: names name it; nil with no link.
  func serverID() async -> String? {
    guard let link = await connection.awaitLink() else { return nil }
    return await onLinkQueue {
      var buffer = [CChar](repeating: 0, count: 17)
      guard mv_link_server_id(link.raw, &buffer, buffer.count) == 0 else { return nil }
      return String(cString: buffer)
    }
  }

  /// The item's name in the store: remote:<server>/<root>/<path>. nil when it cannot be found on
  /// the server (a catalogue item whose folder the service does not share).
  func name(of item: MediaItem) async -> String? {
    guard let server = await serverID() else { return nil }
    if let path = FilePath(id: item.id.raw) {
      return path.rel.isEmpty ? nil : "remote:\(server)/\(path.root)/\(path.rel)"
    }
    guard let asset = Int64(item.id.raw), let link = await connection.awaitLink() else { return nil }
    return await onLinkQueue {
      var root = [CChar](repeating: 0, count: 64)
      var rel = [CChar](repeating: 0, count: 4096)
      guard mv_asset_place(link.raw, asset, &root, root.count, &rel, rel.count) == 0 else { return nil }
      return "remote:\(server)/\(String(cString: root))/\(String(cString: rel))"
    }
  }

  private func names(of items: [MediaItem]) async throws -> [String] {
    var out: [String] = []
    for item in items {
      guard let name = await name(of: item) else { throw CollectionFailure.itemNotNamed }
      out.append(name)
    }
    return out
  }

  /// The item a stored name stands for now, nil when this phone cannot find it (missing). Another
  /// server's item, or a Photos item, is not on this library: missing here.
  func item(named name: String, server: String?) async -> MediaItem? {
    guard name.hasPrefix("remote:"), let server else { return nil }
    let body = name.dropFirst("remote:".count)
    let parts = body.split(separator: "/", maxSplits: 2, omittingEmptySubsequences: false)
    guard parts.count == 3, parts[0] == server else { return nil }
    let root = String(parts[1]), rel = String(parts[2])
    if connection.current.fileMode || connection.current.catalogue == nil {
      return await fileItem(FilePath(root: root, rel: rel))
    }
    guard let link = await connection.awaitLink() else { return nil }
    let asset = await onLinkQueue { () -> Int64? in
      var found: Int64 = 0
      return mv_asset_find(link.raw, root, rel, &found) == 0 ? found : nil
    }
    guard let asset else { return nil }
    return await catalogueItem(asset)
  }

  /// File mode: the file as its folder lists it, nil when the folder no longer has it.
  private func fileItem(_ path: FilePath) async -> MediaItem? {
    if let known = files.entry(for: MediaID(path.id)) { return known.item }
    let parent = path.rel.split(separator: "/").dropLast().joined(separator: "/")
    guard let listing = try? await files.list(FilePath(root: path.root, rel: parent), priority: .utility) else { return nil }
    return listing.files.first { $0.path == path }?.item
  }

  // MARK: CollectionsService

  public func isAvailable() async -> Bool { libraryID != nil }

  public func list() async throws -> CollectionsList {
    let json = try await call(["do": "list"])
    let server = await serverID()
    var live: [CollectionSummary] = []
    for row in json["albums"] as? [[String: Any]] ?? [] {
      let cover = (row["cover"] as? String).flatMap { $0.isEmpty ? nil : $0 }
      live.append(CollectionSummary(
        id: row["id"] as? String ?? "", name: row["name"] as? String ?? "",
        kind: CollectionSummary.Kind(rawValue: row["kind"] as? String ?? "") ?? .album,
        fromApp: (row["origin"] as? String) == "app", count: row["count"] as? Int ?? 0,
        pinned: row["pinned"] as? Bool ?? false,
        cover: await coverItem(cover, server: server)))
    }
    let deleted = (json["deleted"] as? [[String: Any]] ?? []).map {
      DeletedCollection(id: $0["id"] as? String ?? "", name: $0["name"] as? String ?? "", count: $0["count"] as? Int ?? 0)
    }
    return CollectionsList(live: live, deleted: deleted, readOnly: json["read_only"] as? Bool ?? false)
  }

  private func coverItem(_ name: String?, server: String?) async -> MediaItem? {
    guard let name else { return nil }
    return await item(named: name, server: server)
  }

  public func contents(of id: String) async throws -> CollectionContents {
    let json = try await call(["do": "items", "id": id])
    let server = await serverID()
    var entries: [CollectionEntry] = []
    for row in json["items"] as? [[String: Any]] ?? [] {
      let path = row["path"] as? String ?? ""
      entries.append(CollectionEntry(id: row["entry"] as? String ?? "", name: row["name"] as? String ?? "",
                                     item: await item(named: path, server: server)))
    }
    let cover = json["cover"] as? String
    return CollectionContents(id: id, name: json["name"] as? String ?? "", entries: entries,
                              coverEntry: cover?.isEmpty == false ? cover : nil)
  }

  public func create(named name: String, with items: [MediaItem]) async throws -> String {
    var request: [String: Any] = ["do": "create", "name": name]
    if !items.isEmpty { request["items"] = try await names(of: items) }
    return try await call(request)["id"] as? String ?? ""
  }

  /// The seed's create: stored names given directly.
  func create(named name: String, names: [String], pinned: Bool, in file: URL) async throws {
    let id = try await call(["do": "create", "name": name, "items": names], in: file)["id"] as? String ?? ""
    if pinned { _ = try await call(["do": "pin", "id": id, "pinned": true], in: file) }
  }

  public func rename(_ id: String, to name: String) async throws { _ = try await call(["do": "rename", "id": id, "name": name]) }
  public func delete(_ id: String) async throws { _ = try await call(["do": "delete", "id": id]) }
  public func restore(_ id: String) async throws { _ = try await call(["do": "restore", "id": id]) }

  public func add(_ items: [MediaItem], to id: String) async throws {
    _ = try await call(["do": "add", "id": id, "items": try await names(of: items)])
  }

  public func remove(entries: [String], from id: String) async throws {
    _ = try await call(["do": "remove", "id": id, "entries": entries])
  }

  public func move(entry: String, before: String?, in id: String) async throws {
    _ = try await call(["do": "move", "id": id, "entry": entry, "before": before ?? ""])
  }

  public func setCover(_ entry: String?, of id: String) async throws {
    _ = try await call(["do": "cover", "id": id, "entry": entry ?? ""])
  }

  public func setPinned(_ pinned: Bool, _ id: String) async throws {
    _ = try await call(["do": "pin", "id": id, "pinned": pinned])
  }

  public func order(_ id: String, before: String?) async throws {
    _ = try await call(["do": "order", "id": id, "before": before ?? ""])
  }

  public func containing(_ item: MediaItem) async -> Set<String> {
    guard let name = await name(of: item), let json = try? await call(["do": "containing", "path": name]) else { return [] }
    return Set(json["albums"] as? [String] ?? [])
  }

  private static func shape(_ s: CollectionSuggestion, items: [String]? = nil) -> [String: Any] {
    var out: [String: Any] = ["kind": s.kind.rawValue, "first": s.first, "last": s.last, "place": s.place,
                              "people": s.people, "name": s.name]
    if let items {
      out["items"] = items
      out["cover"] = s.cover
    }
    return out
  }

  public func pending() async -> [CollectionSuggestion] {
    var offered: [CollectionSuggestion] = []
    for source in sources(self) { offered += await source.suggestions() }
    guard !offered.isEmpty,
          let json = try? await call(["do": "pending", "suggestions": offered.map { Self.shape($0) }]) else { return [] }
    let ids = json["ids"] as? [String] ?? []
    let open = json["pending"] as? [Int] ?? []
    return open.compactMap { index in
      guard offered.indices.contains(index), ids.indices.contains(index) else { return nil }
      var s = offered[index]
      s.id = ids[index]
      return s
    }
  }

  public func keep(_ suggestion: CollectionSuggestion) async throws -> String {
    let names = try await names(of: suggestion.items)
    return try await call(["do": "keep", "suggestion": Self.shape(suggestion, items: names)])["id"] as? String ?? ""
  }

  public func dismiss(_ suggestion: CollectionSuggestion) async throws {
    _ = try await call(["do": "dismiss", "suggestion": Self.shape(suggestion)])
  }
}
