// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Clear out (#832 S7) over the fixture library: four of its items as likely junk, binned and kept
// in memory only.
import Foundation
import MobileKit
import UIKit

final class FixtureClearOut: ClearOutService, @unchecked Sendable {
  private let images: ImageLadder
  private let lock = NSLock()
  private var gone = Set<String>()
  private var kept = Set<String>()

  init(images: ImageLadder) { self.images = images }

  func requestPhotosAccess() async -> Bool { true }

  func find() async throws -> ClearOutFind {
    let piles: [([String], [String])] = [
      (["likely_junk", "old_screenshots"], ["screenshot", "screen_size", "png", "over_a_year"]),
      (["old_screenshots"], ["screenshot", "png", "over_a_year"]),
      (["short_clips"], ["short", "accidental"]),
      (["black_shots"], ["black", "pocket"]),
    ]
    let hidden = lock.withLock { gone.union(kept) }
    let candidates = piles.enumerated().compactMap { n, p -> ClearOutCandidate? in
      let item = FixtureLibrary.items[n * 7]
      guard !hidden.contains(item.id.raw) else { return nil }
      return ClearOutCandidate(id: item.id.raw, place: .server, piles: p.0, reasons: p.1, screen: "iPhone 15",
                               bytes: Int64(400_000 + n * 150_000), isClip: p.0 == ["short_clips"],
                               takenAt: item.capturedAt, item: item)
    }
    return ClearOutFind(candidates: candidates, protectedCount: 2, serverLooked: true)
  }

  func thumbnail(of candidate: ClearOutCandidate, side: CGFloat) async -> UIImage? {
    guard let item = candidate.item else { return nil }
    return await images.thumbnail(for: item)
  }

  func remember(kept: [ClearOutCandidate], piles: Set<ClearOutKeptPile>, reviewed: [ClearOutCandidate]) async {
    lock.withLock { self.kept.formUnion(kept.map(\.id)) }
  }

  func bin(_ candidates: [ClearOutCandidate]) async -> ClearOutBinned {
    lock.withLock { gone.formUnion(candidates.map(\.id)) }
    return ClearOutBinned(binned: candidates.count, bytes: candidates.reduce(0) { $0 + $1.bytes })
  }

  func forgetKeeps() async { lock.withLock { kept.removeAll() } }
}
