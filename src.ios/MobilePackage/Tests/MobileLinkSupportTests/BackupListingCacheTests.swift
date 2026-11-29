// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
import MobileLinkSupport
import XCTest

final class BackupListingCacheTests: XCTestCase {
  private var dir: URL!

  override func setUpWithError() throws {
    dir = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
  }

  override func tearDownWithError() throws {
    try? FileManager.default.removeItem(at: dir)
  }

  private var file: URL { dir.appendingPathComponent("listing.json") }
  private let photo = BackupListingEntry(stamp: 100, key: "cloud-a", resources: #"[{"kind":"photo","name":"IMG_1.HEIC"}]"#)

  func testAnUnchangedPhotoIsNotAskedAgainAfterARestart() {
    let first = BackupListingCache(file: file)
    first.load()
    first.set(photo, for: "a")
    first.save()

    let next = BackupListingCache(file: file)
    next.load()
    XCTAssertEqual(next.entry(for: "a", stamp: 100), photo)
    XCTAssertEqual(next.keys, ["a": "cloud-a"])
  }

  func testAChangedPhotoIsAskedAgainButKeepsItsKey() {
    let cache = BackupListingCache(file: file)
    cache.set(photo, for: "a")
    XCTAssertNil(cache.entry(for: "a", stamp: 101))
    XCTAssertNil(cache.entry(for: "a", stamp: nil))
    XCTAssertEqual(cache.keys["a"], "cloud-a")
  }

  func testAWholeListingForgetsPhotosNoLongerInIt() {
    let cache = BackupListingCache(file: file)
    cache.set(photo, for: "a")
    cache.set(photo, for: "b")
    cache.keepOnly(["b"])
    XCTAssertNil(cache.entry(for: "a", stamp: 100))
    XCTAssertEqual(cache.count, 1)
  }

  func testAPartListingIsWrittenOnlyOnceDue() {
    let cache = BackupListingCache(file: file)
    let start = Date()
    cache.set(photo, for: "a")
    cache.saveIfDue(minInterval: 15, now: start)  // first write: never saved before
    XCTAssertTrue(FileManager.default.fileExists(atPath: file.path))
    cache.set(BackupListingEntry(stamp: 1, key: "k", resources: "[]"), for: "b")
    cache.saveIfDue(minInterval: 15, now: start.addingTimeInterval(5))
    XCTAssertNil(Self.reload(file).entry(for: "b", stamp: 1))
    cache.saveIfDue(minInterval: 15, now: start.addingTimeInterval(20))
    XCTAssertNotNil(Self.reload(file).entry(for: "b", stamp: 1))
  }

  func testForgetRemovesTheFile() {
    let cache = BackupListingCache(file: file)
    cache.set(photo, for: "a")
    cache.save()
    cache.removeAll()
    XCTAssertEqual(cache.count, 0)
    XCTAssertFalse(FileManager.default.fileExists(atPath: file.path))
  }

  private static func reload(_ file: URL) -> BackupListingCache {
    let c = BackupListingCache(file: file)
    c.load()
    return c
  }
}
