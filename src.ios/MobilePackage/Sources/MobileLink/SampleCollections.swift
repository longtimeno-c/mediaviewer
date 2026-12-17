// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The sample library's collections (owner 2026-11-12: every phone feature demoable in SAMPLE;
// docs/plans/albums.md §7). The sample has no server to keep albums, so its store is the phone's
// own, seeded from the sample's own items the first time Collections is opened: two albums, one of
// them with an item that is not on the server (shown as missing), and one suggestion to keep or
// dismiss. Nothing in the signed sample catalogue changes; edits stay on this phone until Forget.
import CMobileLink
import Foundation
import MobileKit

public enum SampleCollections {
  /// The seed: false while the sample's catalogue is not on the phone yet (tried again later).
  @Sendable
  public static func seed(_ collections: LinkCollections, file: URL) async -> Bool {
    guard collections.isSample, collections.connection.current.catalogue != nil,
          let server = await collections.serverID() else { return false }
    let assets = await listed(collections)
    let photos = assets.filter { $0.kind == 1 }, clips = assets.filter { $0.kind == 2 }
    guard photos.count >= 4 else { return false }
    var favourites: [String] = []
    for asset in photos.prefix(6) {
      if let name = await place(of: asset.id, collections, server: server) { favourites.append(name) }
    }
    guard let first = favourites.first else { return false }
    // An item the server no longer has: in the same folder as the first, under a name no file has.
    let folder = first.split(separator: "/").dropLast().joined(separator: "/")
    favourites.insert("\(folder)/Removed from the server.jpg", at: 2)
    var mixed: [String] = []
    for asset in Array(clips.prefix(3)) + Array(photos.dropFirst(6).prefix(4)) {
      if let name = await place(of: asset.id, collections, server: server) { mixed.append(name) }
    }
    do {
      try await collections.create(named: "Favourites", names: favourites, pinned: true, in: file)
      if !mixed.isEmpty { try await collections.create(named: "Clips and stills", names: mixed, pinned: false, in: file) }
      return true
    } catch {
      return false
    }
  }

  struct Listed: Sendable {
    let id: Int64
    let kind: Int32
    let takenAt: Int64
  }

  /// Every photo and clip of the sample, newest first.
  static func listed(_ collections: LinkCollections) async -> [Listed] {
    guard let link = await collections.connection.awaitLink() else { return [] }
    return await onLinkQueue {
      final class Rows { var list: [Listed] = [] }
      let rows = Rows()
      let collect: mv_listed_asset_fn = { ctx, asset, kind, taken, _, _ in
        guard let ctx else { return }
        Unmanaged<Rows>.fromOpaque(ctx).takeUnretainedValue().list.append(Listed(id: asset, kind: kind, takenAt: taken))
      }
      _ = mv_assets_list(link.raw, collect, Unmanaged.passUnretained(rows).toOpaque())
      return rows.list
    }
  }

  static func place(of asset: Int64, _ collections: LinkCollections, server: String) async -> String? {
    guard let link = await collections.connection.awaitLink() else { return nil }
    return await onLinkQueue {
      var root = [CChar](repeating: 0, count: 64)
      var rel = [CChar](repeating: 0, count: 4096)
      guard mv_asset_place(link.raw, asset, &root, root.count, &rel, rel.count) == 0 else { return nil }
      return "remote:\(server)/\(String(cString: root))/\(String(cString: rel))"
    }
  }

  /// One suggestion while in the sample: the day it has most photos from, as the timeline's On this
  /// day will offer them. Keep makes it a collection, Dismiss stores that it was dismissed; either
  /// way it is not offered again.
  public struct Suggestions: SuggestionSource {
    let collections: LinkCollections

    public init(collections: LinkCollections) { self.collections = collections }

    public func suggestions() async -> [CollectionSuggestion] {
      guard collections.isSample else { return [] }
      var utc = Calendar(identifier: .gregorian)
      utc.timeZone = TimeZone(identifier: "UTC")!
      let assets = await SampleCollections.listed(collections).filter { $0.kind == 1 && $0.takenAt > 0 }
      let byDay = Dictionary(grouping: assets) { asset -> Int in
        let d = utc.dateComponents([.year, .month, .day], from: Date(timeIntervalSince1970: TimeInterval(asset.takenAt)))
        return (d.year ?? 0) * 10000 + (d.month ?? 0) * 100 + (d.day ?? 0)
      }
      guard let (day, rows) = byDay.filter({ $0.value.count >= 2 }).max(by: { ($0.value.count, $1.key) < ($1.value.count, $0.key) })
      else { return [] }
      var items: [MediaItem] = []
      for row in rows.prefix(12) { if let item = await collections.catalogueItem(row.id) { items.append(item) } }
      guard items.count >= 2 else { return [] }
      var parts = DateComponents()
      parts.year = day / 10000
      parts.month = day / 100 % 100
      parts.day = day % 100
      let date = utc.date(from: parts) ?? Date()
      let style = Date.FormatStyle(date: .long, time: .omitted, timeZone: utc.timeZone)
      return [CollectionSuggestion(kind: .onThisDay, first: day, last: day, name: date.formatted(style),
                                   reason: "\(items.count) photos from one day", items: items, cover: 0)]
    }
  }
}
