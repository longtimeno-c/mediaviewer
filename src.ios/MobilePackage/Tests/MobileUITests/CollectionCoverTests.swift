// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
import MobileKit
import UIKit
import XCTest

private func item(_ name: String) -> MediaItem {
  MediaItem(id: MediaID(name), kind: .photo, capturedAt: Date(timeIntervalSince1970: 1_700_000_000),
            pixelWidth: 4, pixelHeight: 3, duration: nil, fileName: name)
}

/// Pictures of nothing: only `SensitiveImages`' own state is under test.
private struct NoImages: ImageLadder {
  func cachedImage(for id: MediaID) -> UIImage? { nil }
  func thumbnail(for item: MediaItem) async -> UIImage? { nil }
  func ladder(for item: MediaItem, fittingPixels: CGSize) -> AsyncThrowingStream<LadderEvent, Error> {
    AsyncThrowingStream { $0.finish() }
  }
  func prefetch(_ items: [MediaItem], fittingPixels: CGSize) {}
}

/// #833: an album's cover skips the pictures blurred for sensitive content, by the desktop's rule.
final class CollectionCoverTests: XCTestCase {
  /// The cover of an album holding `names` whose first item is its cover, and how many of its items
  /// were looked up for it. `gone`: not found on this phone.
  private func cover(_ names: [String], chosen: Bool = false, gone: Set<String> = [],
                     blurred: (MediaItem) -> Bool) async -> (name: String?, looked: Int, listed: Bool) {
    var looked = 0
    var listed = false
    let first = names.first.flatMap { gone.contains($0) ? nil : item($0) }
    let out = await CollectionCover.item(
      first, chosen: chosen, blurred: blurred,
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

  func testShowMakesAPictureACoverAgainUntilItIsBlurredAgain() async {
    let images = SensitiveImages(base: NoImages(), flagged: { $0.raw == "a" })
    let before = await cover(["a", "b"]) { images.isBlurred($0) }
    XCTAssertEqual(before.name, "b")
    images.reveal(item("a"))
    let shown = await cover(["a", "b"]) { images.isBlurred($0) }
    XCTAssertEqual(shown.name, "a")
    images.blurAgain()
    let after = await cover(["a", "b"]) { images.isBlurred($0) }
    XCTAssertEqual(after.name, "b")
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

  /// Leaving the app with nothing shown tells no screen to draw again (Collections would reload).
  func testBlurAgainSpeaksOnlyWhenSomethingWasShown() {
    let images = SensitiveImages(base: NoImages(), flagged: { _ in true })
    let quiet = expectation(forNotification: SensitiveImages.changed, object: nil)
    quiet.isInverted = true
    images.blurAgain()
    wait(for: [quiet], timeout: 0.3)
    XCTAssertEqual(images.revision, 0)

    let shown = expectation(forNotification: SensitiveImages.changed, object: nil)
    images.reveal(item("a"))
    wait(for: [shown], timeout: 2)
    let blurred = expectation(forNotification: SensitiveImages.changed, object: nil)
    images.blurAgain()
    wait(for: [blurred], timeout: 2)
    XCTAssertEqual(images.revision, 2)
  }
}
