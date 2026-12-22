// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV's PIN for a library whose owner requires a locked app (docs/plans/apple-tv.md "Lock").
import Foundation
import XCTest

@testable import TVKit

/// A clock the test moves.
private final class Clock: @unchecked Sendable {
  var now = Date(timeIntervalSince1970: 1_800_000_000)
}

@MainActor
final class TVLockTests: XCTestCase {
  private let clock = Clock()
  private func lock(_ store: PinStore, required: Bool) -> TVLock {
    TVLock(store: store, required: required, now: { [clock] in clock.now })
  }

  func testARequiredLibraryAsksForAPINBeforeAnythingShows() {
    let l = lock(MemoryPinStore(), required: true)
    XCTAssertTrue(l.needsPin)
    XCTAssertTrue(l.covers)
    XCTAssertFalse(l.choose("12a4"))
    XCTAssertFalse(l.choose("123"))
    XCTAssertFalse(l.choose("12345"))
    XCTAssertTrue(l.choose("2580"))
    XCTAssertFalse(l.covers, "chosen, the library shows; it locks when the app next leaves the screen")
  }

  func testLeavingLocksAndOnlyTheRightPINOpens() {
    let l = lock(MemoryPinStore(), required: true)
    l.choose("2580")
    l.leftScreen()
    XCTAssertTrue(l.isLocked)
    l.cameBack()
    XCTAssertTrue(l.covers)
    XCTAssertEqual(l.enter("0000"), .wrong(waitUntil: nil))
    XCTAssertTrue(l.covers)
    XCTAssertEqual(l.enter("2580"), .opened)
    XCTAssertFalse(l.covers)
  }

  func testAMomentAwayCoversWithoutLocking() {
    let l = lock(MemoryPinStore(), required: true)
    l.choose("2580")
    l.becameInactive()
    XCTAssertTrue(l.covers)
    XCTAssertFalse(l.isLocked)
    l.cameBack()
    XCTAssertFalse(l.covers)
  }

  func testTheLockHoldsAcrossALaunch() {
    let store = MemoryPinStore()
    lock(store, required: true).choose("2580")
    let again = lock(store, required: true)
    XCTAssertTrue(again.isLocked, "at launch, locked")
    XCTAssertEqual(again.enter("2580"), .opened)
  }

  func testThePINIsKeptAsASaltedHash() throws {
    let store = MemoryPinStore()
    lock(store, required: true).choose("2580")
    let record = try XCTUnwrap(store.load())
    XCTAssertEqual(record.salt.count, 16)
    XCTAssertNotEqual(record.hash, Data("2580".utf8))
    XCTAssertEqual(record.hash, TVLock.hash("2580", salt: record.salt))
  }

  func testWrongTriesWaitLongerEachTimeAndTheWaitOutlastsALaunch() {
    let store = MemoryPinStore()
    let l = lock(store, required: true)
    l.choose("2580")
    l.leftScreen()
    for _ in 0..<TVLock.freeTries { XCTAssertEqual(l.enter("1111"), .wrong(waitUntil: nil)) }
    let fifth = clock.now.addingTimeInterval(60)
    XCTAssertEqual(l.enter("1111"), .wrong(waitUntil: fifth))
    // Not even the right PIN is taken during the wait, nor after a relaunch.
    XCTAssertEqual(l.enter("2580"), .waiting(until: fifth))
    let relaunched = lock(store, required: true)
    XCTAssertEqual(relaunched.waitUntil, fifth)
    XCTAssertEqual(relaunched.enter("2580"), .waiting(until: fifth))
    clock.now = fifth
    XCTAssertEqual(relaunched.enter("1111"), .wrong(waitUntil: fifth.addingTimeInterval(5 * 60)))
    clock.now = fifth.addingTimeInterval(5 * 60)
    XCTAssertEqual(relaunched.enter("2580"), .opened)
    // A right PIN starts the count again.
    relaunched.leftScreen()
    XCTAssertEqual(relaunched.enter("1111"), .wrong(waitUntil: nil))
  }

  func testTheWaitsGrowToAnHour() {
    XCTAssertEqual(TVLock.wait(afterFailures: 4), 0)
    XCTAssertEqual(TVLock.wait(afterFailures: 5), 60)
    XCTAssertEqual(TVLock.wait(afterFailures: 6), 300)
    XCTAssertEqual(TVLock.wait(afterFailures: 7), 900)
    XCTAssertEqual(TVLock.wait(afterFailures: 8), 3600)
    XCTAssertEqual(TVLock.wait(afterFailures: 50), 3600)
  }

  func testOnlyForgetOrANewPairingRemovesThePIN() {
    let store = MemoryPinStore()
    let l = lock(store, required: true)
    l.choose("2580")
    l.setRequired(false)
    XCTAssertNotNil(store.load(), "a word of \"not required\" never lets a new PIN be chosen")
    XCTAssertFalse(l.covers)
    l.setRequired(true)
    XCTAssertFalse(l.needsPin)
    l.forget()
    XCTAssertNil(store.load())
    XCTAssertFalse(l.covers)
    l.choose("1357")
    l.pairedAnew(required: true)
    XCTAssertNil(store.load(), "the last library's PIN is not this one's")
    XCTAssertTrue(l.needsPin)
  }

  func testAtLaunchAKeptPINIsLockedBeforeTheOwnersWordIsRead() {
    let store = MemoryPinStore()
    lock(store, required: true).choose("2580")
    // The first snapshot at launch is made before the pairing is read: "not required" for a moment.
    let launched = lock(store, required: false)
    XCTAssertFalse(launched.covers)
    launched.setRequired(true)
    XCTAssertTrue(launched.covers, "locked at once, not from the next time the app leaves")
    XCTAssertFalse(launched.needsPin, "and never a new PIN to choose")
    XCTAssertEqual(launched.enter("2580"), .opened)
  }

  func testALibraryNotRequiredToLockIsNeverCovered() {
    let l = lock(MemoryPinStore(), required: false)
    l.leftScreen()
    XCTAssertFalse(l.covers)
  }

  func testNewlyRequiredWhileWatchingAsksForAPINAtOnce() {
    let l = lock(MemoryPinStore(), required: false)
    l.setRequired(true)
    XCTAssertTrue(l.needsPin)
    XCTAssertTrue(l.covers)
  }
}
