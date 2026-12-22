// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Clear out on the phone (#832 S7). Two places, one set of rules (the desktop's, src/addons/ai):
//
// - This phone's Photos: PhotoKit's facts (screenshot and screen-recording flags, size, length,
//   favourite, edited, in an album, the file's name and size) go to `mv_clearout_judge`. A still
//   is suggested only once its words were read (Vision, on the phone), so an ID or a ticket is
//   never suggested unread. Binning journals the ids for the phone's backup first, then asks
//   Photos to delete them: its own prompt, then Recently Deleted for 30 days.
// - The server's folders: the catalogue's engine answers its piles (read only); binning moves each
//   file to the server's trash, where its owner can put it back.
//
// The sample library shows its own demo pile (pictures drawn here), so a demo never touches the
// person's Photos; binning those only hides them on this phone until Start again.
import CMobileLink
import Foundation
import MobileKit
import Photos
import UIKit
import Vision

public final class LinkClearOut: ClearOutService, @unchecked Sendable {
  let connection: LinkConnection
  let changes: @Sendable () -> FolderChanges
  let images: ImageLadder
  /// The catalogue's Clear out ({"do":...} in, its answer out); nil without a catalogue.
  let catalogue: @Sendable (String) async -> String?
  let catalogueItem: @Sendable (Int64) async -> MediaItem?

  /// At most this many Photos stills are read for words per look: the rest wait for the next one.
  static let readAtMost = 300
  /// At most this many server items per look (each is found on the server before it is offered).
  static let serverAtMost = 300

  public init(connection: LinkConnection, changes: @escaping @Sendable () -> FolderChanges, images: ImageLadder,
              catalogue: @escaping @Sendable (String) async -> String?,
              catalogueItem: @escaping @Sendable (Int64) async -> MediaItem?) {
    self.connection = connection
    self.changes = changes
    self.images = images
    self.catalogue = catalogue
    self.catalogueItem = catalogueItem
  }

  private var isSample: Bool { connection.current.isSample }

  public func requestPhotosAccess() async -> Bool {
    if isSample { return true }
    let now = PHPhotoLibrary.authorizationStatus(for: .readWrite)
    if now == .notDetermined {
      let given = await PHPhotoLibrary.requestAuthorization(for: .readWrite)
      return given == .authorized || given == .limited
    }
    return now == .authorized || now == .limited
  }

  // MARK: Finding

  public func find() async throws -> ClearOutFind {
    let kept = Kept.load()
    if isSample { return ClearOutFind(candidates: SampleClearOut.candidates(hiding: kept), serverLooked: true) }
    let status = PHPhotoLibrary.authorizationStatus(for: .readWrite)
    let photos = status == .authorized || status == .limited
    var found = ClearOutFind(candidates: [])
    if photos {
      let p = await Task.detached(priority: .userInitiated) { Self.photosFind(kept: kept) }.value
      found.candidates += p.candidates
      found.protectedCount += p.protectedCount
    }
    if let server = await serverFind(kept: kept) {
      found.candidates += server.candidates
      found.protectedCount += server.protectedCount
      found.serverLooked = true
    }
    if !photos && !found.serverLooked { throw ClearOutUnavailable.noAccess }
    return found
  }

  /// What one Photos asset is, for the rules.
  struct PhotoFacts {
    let asset: PHAsset
    var json: [String: Any]
  }

  static func photosFind(kept: Kept) -> ClearOutFind {
    let inAlbums = albumMembers()
    let options = PHFetchOptions()
    options.sortDescriptors = [NSSortDescriptor(key: "creationDate", ascending: false)]
    options.includeHiddenAssets = false
    let fetched = PHAsset.fetchAssets(with: options)
    var facts: [String: PhotoFacts] = [:]
    var items: [[String: Any]] = []
    fetched.enumerateObjects { asset, _, _ in
      guard asset.mediaType == .image || asset.mediaType == .video else { return }
      let id = asset.localIdentifier
      if kept.photos.contains(id) { return }
      var flags: UInt32 = 0
      if asset.mediaSubtypes.contains(.photoScreenshot) { flags |= 1 << 0 }
      if asset.mediaSubtypes.contains(.videoScreenRecording) { flags |= 1 << 1 }
      if asset.isFavorite { flags |= 1 << 2 }
      if asset.hasAdjustments { flags |= 1 << 3 }
      if asset.burstIdentifier != nil { flags |= 1 << 4 }
      if asset.mediaSubtypes.contains(.photoLive) { flags |= 1 << 5 }
      if inAlbums.contains(id) { flags |= 1 << 6 }
      var j: [String: Any] = [
        "key": id, "kind": asset.mediaType == .video ? "clip" : "photo",
        "w": asset.pixelWidth, "h": asset.pixelHeight, "flags": flags,
        "ms": Int(asset.duration * 1000),
      ]
      if let taken = asset.creationDate { j["taken"] = Int64(taken.timeIntervalSince1970) }
      if let changed = asset.modificationDate { j["mtime"] = Int64(changed.timeIntervalSince1970) }
      facts[id] = PhotoFacts(asset: asset, json: j)
      items.append(j)
    }
    // Names and sizes only for what could be a candidate at all (the rules' first pass, as if every
    // still were read): reading every asset's resources would take long on a large library.
    let first = judge(items, kept: kept, assumeRead: true)
    var second: [[String: Any]] = []
    var read = 0
    for answer in first.items {
      guard var f = facts[answer.key] else { continue }
      let resources = PHAssetResource.assetResources(for: f.asset)
      if let original = resources.first(where: { $0.type == .photo || $0.type == .video }) ?? resources.first {
        f.json["name"] = original.originalFilename
        if let size = original.value(forKey: "fileSize") as? Int64 { f.json["bytes"] = size }
      }
      if f.asset.mediaType == .image {
        guard read < readAtMost, let words = Self.words(of: f.asset) else { continue }  // unread: never suggested
        read += 1
        f.json["text"] = words
        f.json["read"] = true
      }
      facts[answer.key] = f
      second.append(f.json)
    }
    let final = judge(second, kept: kept, assumeRead: false)
    let candidates = final.items.compactMap { a -> ClearOutCandidate? in
      guard let f = facts[a.key] else { return nil }
      return ClearOutCandidate(id: a.key, place: .photos, piles: a.piles, reasons: a.reasons, screen: a.screen,
                               bytes: f.json["bytes"] as? Int64 ?? 0, isClip: f.asset.mediaType == .video,
                               takenAt: f.asset.creationDate)
    }
    return ClearOutFind(candidates: candidates, protectedCount: first.protectedCount)
  }

  /// The local identifiers of every photo in an album the person made.
  static func albumMembers() -> Set<String> {
    var out = Set<String>()
    let albums = PHAssetCollection.fetchAssetCollections(with: .album, subtype: .albumRegular, options: nil)
    albums.enumerateObjects { album, _, _ in
      PHAsset.fetchAssets(in: album, options: nil).enumerateObjects { asset, _, _ in out.insert(asset.localIdentifier) }
    }
    return out
  }

  struct Judged {
    struct Item {
      let key: String
      let piles: [String]
      let reasons: [String]
      let screen: String
    }
    var items: [Item] = []
    var protectedCount = 0
  }

  static func judge(_ items: [[String: Any]], kept: Kept, assumeRead: Bool) -> Judged {
    let request: [String: Any] = [
      "now": Int64(Date().timeIntervalSince1970), "items": items, "kept_piles": Array(kept.piles),
      "assume_read": assumeRead,
    ]
    guard let data = try? JSONSerialization.data(withJSONObject: request),
          let text = String(data: data, encoding: .utf8) else { return Judged() }
    final class Box { var text = "" }
    let box = Box()
    _ = text.withCString { r in
      mv_clearout_judge(r, { ctx, answer in
        guard let ctx, let answer else { return }
        Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().text = String(cString: answer)
      }, Unmanaged.passUnretained(box).toOpaque())
    }
    guard let object = try? JSONSerialization.jsonObject(with: Data(box.text.utf8)) as? [String: Any],
          let list = object["items"] as? [[String: Any]] else { return Judged() }
    var out = Judged(protectedCount: object["protected"] as? Int ?? 0)
    out.items = list.compactMap { i in
      guard let key = i["key"] as? String else { return nil }
      return Judged.Item(key: key, piles: i["piles"] as? [String] ?? [], reasons: i["reasons"] as? [String] ?? [],
                         screen: i["screen"] as? String ?? "")
    }
    return out
  }

  /// The words in a still, read on the phone; nil when it could not be read (it stays unread).
  static func words(of asset: PHAsset) -> String? {
    let options = PHImageRequestOptions()
    options.isSynchronous = true
    options.deliveryMode = .highQualityFormat
    options.resizeMode = .fast
    options.isNetworkAccessAllowed = false
    var picture: CGImage?
    PHImageManager.default().requestImage(for: asset, targetSize: CGSize(width: 1600, height: 1600),
                                          contentMode: .aspectFit, options: options) { image, _ in
      picture = image?.cgImage
    }
    guard let picture else { return nil }
    let request = VNRecognizeTextRequest()
    request.recognitionLevel = .fast
    request.usesLanguageCorrection = false
    do {
      try VNImageRequestHandler(cgImage: picture).perform([request])
    } catch {
      return nil
    }
    return (request.results ?? []).compactMap { $0.topCandidates(1).first?.string }.joined(separator: "\n")
  }

  /// The server's folders: the catalogue's piles, each item one this phone may delete.
  func serverFind(kept: Kept) async -> ClearOutFind? {
    guard let summaryText = await catalogue(#"{"do":"summary"}"#),
          let summary = try? JSONSerialization.jsonObject(with: Data(summaryText.utf8)) as? [String: Any],
          let piles = summary["piles"] as? [[String: Any]] else { return nil }
    var seen = Set<String>()
    var out = ClearOutFind(candidates: [], protectedCount: summary["protected"] as? Int ?? 0, serverLooked: true)
    let folders = changes()
    for pile in piles {
      guard let id = pile["id"] as? String, (pile["count"] as? Int ?? 0) > 0,
            id != "old_documents", !kept.piles.contains(id), pile["demoted"] as? Bool != true else { continue }
      let request = #"{"do":"pile","pile":"\#(id)","offset":0,"limit":\#(Self.serverAtMost)}"#
      guard let text = await catalogue(request),
            let answer = try? JSONSerialization.jsonObject(with: Data(text.utf8)) as? [String: Any],
            let items = answer["items"] as? [[String: Any]] else { continue }
      for i in items {
        guard out.candidates.count < Self.serverAtMost else { break }
        // The server's own Photos library is changed only on the computer it is on.
        guard let key = i["key"] as? String, !key.hasPrefix("photos:"), !kept.server.contains(key),
              seen.insert(key).inserted, let asset = (i["id"] as? NSNumber)?.int64Value,
              let item = await catalogueItem(asset), await folders.canDelete(item) else { continue }
        let when = (i["when"] as? NSNumber).map { Date(timeIntervalSince1970: $0.doubleValue) }
        out.candidates.append(ClearOutCandidate(
          id: key, place: .server, piles: i["piles"] as? [String] ?? [id], reasons: i["reasons"] as? [String] ?? [],
          screen: i["screen"] as? String ?? "", bytes: (i["bytes"] as? NSNumber)?.int64Value ?? 0,
          isClip: i["kind"] as? String == "clip", takenAt: when, item: item))
      }
    }
    return out
  }

  // MARK: Pictures

  public func thumbnail(of candidate: ClearOutCandidate, side: CGFloat) async -> UIImage? {
    if isSample { return SampleClearOut.picture(candidate.id) }
    switch candidate.place {
    case .server:
      guard let item = candidate.item else { return nil }
      return await images.thumbnail(for: item)
    case .photos:
      guard let asset = PHAsset.fetchAssets(withLocalIdentifiers: [candidate.id], options: nil).firstObject else { return nil }
      let options = PHImageRequestOptions()
      options.deliveryMode = .highQualityFormat  // one answer
      options.isNetworkAccessAllowed = true
      options.resizeMode = .fast
      let scale = await MainActor.run { UIScreen.main.scale }
      return await withCheckedContinuation { c in
        PHImageManager.default().requestImage(for: asset, targetSize: CGSize(width: side * scale, height: side * scale),
                                              contentMode: .aspectFit, options: options) { image, _ in c.resume(returning: image) }
      }
    }
  }

  // MARK: Answers

  public func remember(kept: [ClearOutCandidate], piles: Set<String>) async {
    Kept.change { k in
      for c in kept {
        switch c.place {
        case .photos: k.photos.insert(c.id)
        case .server: k.server.insert(c.id)
        }
      }
      k.piles.formUnion(piles)
    }
  }

  public func forgetKeeps() async { Kept.change { $0 = Kept() } }

  public func bin(_ candidates: [ClearOutCandidate]) async -> ClearOutBinned {
    if isSample {
      Kept.change { k in k.sampleBinned.formUnion(candidates.map(\.id)) }
      return ClearOutBinned(binned: candidates.count, bytes: candidates.reduce(0) { $0 + $1.bytes })
    }
    var out = ClearOutBinned()
    let photos = candidates.filter { $0.place == .photos }
    if !photos.isEmpty { out = await binPhotos(photos) }
    let folders = changes()
    for c in candidates where c.place == .server {
      guard let item = c.item else {
        out.failed += 1
        continue
      }
      do {
        try await folders.delete(item)
        out.binned += 1
        out.bytes += c.bytes
      } catch {
        out.failed += 1
      }
    }
    return out
  }

  /// Journal first (the backup's copies follow a deletion it knows was meant), then Photos' own
  /// prompt; whatever Photos did not delete is taken out of the journal again.
  private func binPhotos(_ photos: [ClearOutCandidate]) async -> ClearOutBinned {
    let ids = photos.map(\.id)
    guard LinkBackup.journalDeliberate(ids, withdraw: false) else { return ClearOutBinned(failed: photos.count) }
    let assets = PHAsset.fetchAssets(withLocalIdentifiers: ids, options: nil)
    var declined = false
    do {
      try await PHPhotoLibrary.shared().performChanges { PHAssetChangeRequest.deleteAssets(assets) }
    } catch {
      declined = (error as? PHPhotosError)?.code == .userCancelled
    }
    // What is still in Photos was not deleted, whatever the answer said.
    var still = Set<String>()
    PHAsset.fetchAssets(withLocalIdentifiers: ids, options: nil).enumerateObjects { a, _, _ in still.insert(a.localIdentifier) }
    if !still.isEmpty { _ = LinkBackup.journalDeliberate(Array(still), withdraw: true) }
    let gone = photos.filter { !still.contains($0.id) }
    return ClearOutBinned(binned: gone.count, bytes: gone.reduce(0) { $0 + $1.bytes },
                          declined: declined ? still.count : 0, failed: declined ? 0 : still.count)
  }

  // MARK: What the person kept

  /// Kept on this phone only: never sent anywhere.
  struct Kept: Codable {
    var photos = Set<String>()
    var server = Set<String>()
    var piles = Set<String>()
    /// The sample's demo pile, binned: hidden until "Start again" (`forgetKeeps`).
    var sampleBinned = Set<String>()

    static let lock = NSLock()
    static var file: URL {
      FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        .appendingPathComponent("clear-out.json")
    }

    static func load() -> Kept {
      lock.withLock { (try? Data(contentsOf: file)).flatMap { try? JSONDecoder().decode(Kept.self, from: $0) } ?? Kept() }
    }

    static func change(_ body: (inout Kept) -> Void) {
      lock.withLock {
        var k = (try? Data(contentsOf: file)).flatMap { try? JSONDecoder().decode(Kept.self, from: $0) } ?? Kept()
        body(&k)
        guard let data = try? JSONEncoder().encode(k) else { return }
        try? FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        try? data.write(to: file, options: [.atomic, .completeFileProtectionUntilFirstUserAuthentication])
      }
    }
  }
}
