// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What this phone deleted from a catalogue stays hidden across launches, and until a catalogue
// built well after the delete opens (owner, 2026-12-01: deleted items came back).
import Foundation
import XCTest
@testable import MobileLinkSupport

final class CatalogueGoneTests: XCTestCase {
  private final class Clock: @unchecked Sendable { var now = Date(timeIntervalSince1970: 1_800_000_000) }

  private func file() -> URL {
    FileManager.default.temporaryDirectory.appendingPathComponent("gone-\(UUID().uuidString)/catalogue-gone.json")
  }

  func testKeptAcrossLaunches() {
    let url = file()
    let clock = Clock()
    let gone = CatalogueGone(file: url, now: { clock.now })
    gone.insert("42")
    XCTAssertTrue(CatalogueGone(file: url, now: { clock.now }).contains("42"))
  }

  func testACatalogueBuiltSoonAfterKeepsItHidden() {
    let clock = Clock()
    let deletedAt = clock.now
    let gone = CatalogueGone(now: { clock.now })
    gone.insert("42")
    // Built before the delete, or before the computer could have seen it: still hidden.
    gone.settle(catalogueBuiltAt: deletedAt.addingTimeInterval(-60))
    XCTAssertTrue(gone.contains("42"))
    gone.settle(catalogueBuiltAt: deletedAt.addingTimeInterval(10 * 60))
    XCTAssertTrue(gone.contains("42"))
    // Built well after: it knows, so it lists what is there.
    gone.settle(catalogueBuiltAt: deletedAt.addingTimeInterval(CatalogueGone.settleAfter + 1))
    XCTAssertFalse(gone.contains("42"))
    XCTAssertTrue(gone.isEmpty)
  }

  func testLetGoAfterADay() {
    let url = file()
    let clock = Clock()
    CatalogueGone(file: url, now: { clock.now }).insert("42")
    clock.now = clock.now.addingTimeInterval(CatalogueGone.keptAtMost + 1)
    XCTAssertFalse(CatalogueGone(file: url, now: { clock.now }).contains("42"))
  }

  func testClearForgetsAndRemovesTheFile() {
    let url = file()
    let gone = CatalogueGone(file: url)
    gone.insert("a")
    XCTAssertTrue(FileManager.default.fileExists(atPath: url.path))
    gone.clear()
    XCTAssertFalse(FileManager.default.fileExists(atPath: url.path))
  }
}
