// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
import MobileKit
import XCTest

private func item(_ name: String) -> MediaItem {
  MediaItem(id: MediaID(name), kind: .photo, capturedAt: Date(timeIntervalSince1970: 1_700_000_000),
            pixelWidth: 4, pixelHeight: 3, duration: nil, fileName: name)
}

/// #833: an album's cover skips the pictures flagged as sensitive content, by the desktop's rule.
final class CollectionCoverTests: XCTestCase {
  /// The cover of an album holding `names` whose first item is its cover, and how many of its items
  /// were looked up for it. `gone`: not found on this phone.
  private func cover(_ names: [String], chosen: Bool = false, gone: Set<String> = [],
                     flagged: (MediaItem) -> Bool) async -> (name: String?, looked: Int, listed: Bool) {
    var looked = 0
    var listed = false
    let first = names.first.flatMap { gone.contains($0) ? nil : item($0) }
    let out = await CollectionCover.item(
      first, chosen: chosen, flagged: flagged,
      names: { listed = true; return names },
      find: { looked += 1; return gone.contains($0) ? nil : item($0) })
    return (out?.id.raw, looked, listed)
  }

  func testBlurOffKeepsTheCoreCoverAndReadsNothing() async {
    let got = await cover(["a", "b"]) { _ in false }
    XCTAssertEqual(got.name, "a")
    XCTAssertFalse(got.listed)
    XCTAssertEqual(got.looked, 0)
  }

  func testAFlaggedFirstItemIsSkippedForTheNextUnflaggedOne() async {
    let got = await cover(["a", "b", "c", "d"]) { ["a", "b"].contains($0.id.raw) }
    XCTAssertEqual(got.name, "c")
    XCTAssertEqual(got.looked, 3)  // stops at the first it can use
  }

  func testAFlaggedItemFurtherInChangesNothing() async {
    let got = await cover(["a", "b"]) { $0.id.raw == "b" }
    XCTAssertEqual(got.name, "a")
    XCTAssertFalse(got.listed)
  }

  func testEveryItemFlaggedKeepsTheBlurredCover() async {
    let got = await cover(["a", "b"]) { _ in true }
    XCTAssertEqual(got.name, "a")
  }

  func testAStoredCoverStaysAsOnTheDesktop() async {
    let got = await cover(["a", "b"], chosen: true) { $0.id.raw == "a" }
    XCTAssertEqual(got.name, "a")
    XCTAssertFalse(got.listed)
  }

  func testAMissingItemIsNeverTheCoverPutInPlace() async {
    let skipped = await cover(["a", "b", "c"], gone: ["b"]) { $0.id.raw == "a" }
    XCTAssertEqual(skipped.name, "c")
    let onlyMissing = await cover(["a", "b"], gone: ["b"]) { $0.id.raw == "a" }
    XCTAssertEqual(onlyMissing.name, "a")
  }

  func testACoverNotOnThisPhoneStaysNone() async {
    let none = await cover([]) { _ in true }
    XCTAssertNil(none.name)
    let gone = await cover(["a", "b"], gone: ["a"]) { _ in true }
    XCTAssertNil(gone.name)
    XCTAssertFalse(gone.listed)
  }

  func testASuggestionsCoverMovesOffAFlaggedPicture() {
    let items = ["a", "b", "c"].map(item)
    XCTAssertEqual(CollectionCover.index(1, in: items) { _ in false }, 1)
    XCTAssertEqual(CollectionCover.index(1, in: items) { $0.id.raw == "a" }, 1)
    XCTAssertEqual(CollectionCover.index(0, in: items) { $0.id.raw == "a" }, 1)
    XCTAssertEqual(CollectionCover.index(1, in: items) { $0.id.raw == "b" }, 0)
    XCTAssertEqual(CollectionCover.index(2, in: items) { _ in true }, 2)
    XCTAssertEqual(CollectionCover.index(5, in: items) { _ in true }, 5)  // out of range: left alone
    XCTAssertEqual(CollectionCover.index(0, in: []) { _ in true }, 0)
  }
}
