// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV opens a library whose owner requires a locked app with the library's PIN
// (docs/plans/apple-tv.md "Lock"); MobileKit's PinGate counts the wrong tries.
import Foundation
import MobileKit
import XCTest

@testable import TVKit

/// A clock the test moves.
private final class Clock: @unchecked Sendable {
  var now = Date(timeIntervalSince1970: 1_800_000_000)
}

/// Stands in for the core's Argon2id: a verifier "pin:<digits>" opens with those digits; anything
/// else is one this device can't use.
private struct FakeCheck: LockPinCheck {
  func check(pin: String, against verifier: String) async -> Bool? {
    guard verifier.hasPrefix("pin:") else { return nil }
    return verifier == "pin:\(pin)"
  }
}

@MainActor
final class TVLockTests: XCTestCase {
  private let clock = Clock()
  private let pin = "pin:246810"

  private func gate(_ store: PinTriesStore) -> PinGate {
    PinGate(check: FakeCheck(), store: store, now: { [clock] in clock.now })
  }

  private func lock(_ store: PinTriesStore = MemoryPinTries(), required: Bool, verifier: String?) -> TVLock {
    TVLock(required: required, verifier: verifier, pins: gate(store))
  }

  func testARequiredLibraryIsCoveredUntilItsPIN() async {
    let l = lock(required: true, verifier: pin)
    XCTAssertTrue(l.covers, "at launch, locked")
    XCTAssertFalse(l.needsOwnerPin)
    let wrong = await l.enter("135790")
    XCTAssertEqual(wrong, .wrong(waitUntil: nil))
    XCTAssertTrue(l.covers)
    let short = await l.enter("2468")
    XCTAssertEqual(short, .wrong(waitUntil: nil), "not six digits: wrong, without the cost")
    let right = await l.enter("246810")
    XCTAssertEqual(right, .opened)
    XCTAssertFalse(l.covers)
  }

  func testLeavingLocksAndAMomentAwayOnlyCovers() async {
    let l = lock(required: true, verifier: pin)
    _ = await l.enter("246810")
    l.becameInactive()
    XCTAssertTrue(l.covers)
    XCTAssertFalse(l.isLocked)
    l.cameBack()
    XCTAssertFalse(l.covers)
    l.leftScreen()
    l.cameBack()
    XCTAssertTrue(l.isLocked)
    XCTAssertTrue(l.covers)
  }

  func testWithNoPINFromTheOwnerTheLibraryStaysCovered() async {
    let l = lock(required: true, verifier: nil)
    XCTAssertTrue(l.needsOwnerPin)
    XCTAssertTrue(l.covers)
    let tried = await l.enter("246810")
    XCTAssertEqual(tried, .unusable)
    XCTAssertTrue(l.covers)
    // The owner sets one: the next connect brings it.
    l.setRequired(true, pin: pin)
    XCTAssertFalse(l.needsOwnerPin)
    XCTAssertTrue(l.covers)
    let right = await l.enter("246810")
    XCTAssertEqual(right, .opened)
  }

  func testAtLaunchTheOwnersWordComingLateStillFindsItLocked() {
    // The first snapshot at launch is made before the pairing is read: "not required" for a moment.
    let l = lock(required: false, verifier: nil)
    XCTAssertFalse(l.covers)
    l.setRequired(true, pin: pin)
    XCTAssertTrue(l.covers, "locked at once: nothing of the library shows")
  }

  func testWrongTriesWaitLongerEachTimeAndTheWaitOutlastsALaunch() async {
    let store = MemoryPinTries()
    let l = lock(store, required: true, verifier: pin)
    for _ in 0..<PinGate.freeTries {
      let r = await l.enter("111111")
      XCTAssertEqual(r, .wrong(waitUntil: nil))
    }
    let fifth = clock.now.addingTimeInterval(60)
    let r5 = await l.enter("111111")
    XCTAssertEqual(r5, .wrong(waitUntil: fifth))
    // Not even the right PIN is taken during the wait, nor after a relaunch.
    let during = await l.enter("246810")
    XCTAssertEqual(during, .waiting(until: fifth))
    let relaunched = lock(store, required: true, verifier: pin)
    XCTAssertEqual(relaunched.pins.waitUntil, fifth)
    let after = await relaunched.enter("246810")
    XCTAssertEqual(after, .waiting(until: fifth))
    clock.now = fifth
    let r6 = await relaunched.enter("111111")
    XCTAssertEqual(r6, .wrong(waitUntil: fifth.addingTimeInterval(5 * 60)))
    clock.now = fifth.addingTimeInterval(5 * 60)
    let right = await relaunched.enter("246810")
    XCTAssertEqual(right, .opened)
    // A right PIN starts the count again.
    relaunched.leftScreen()
    let again = await relaunched.enter("111111")
    XCTAssertEqual(again, .wrong(waitUntil: nil))
  }

  func testTheWaitsGrowToAnHour() {
    XCTAssertEqual(PinGate.wait(afterFailures: 4), 0)
    XCTAssertEqual(PinGate.wait(afterFailures: 5), 60)
    XCTAssertEqual(PinGate.wait(afterFailures: 6), 300)
    XCTAssertEqual(PinGate.wait(afterFailures: 7), 900)
    XCTAssertEqual(PinGate.wait(afterFailures: 8), 3600)
    XCTAssertEqual(PinGate.wait(afterFailures: 50), 3600)
  }

  func testAVerifierThisTVCantUseCountsNothing() async {
    let store = MemoryPinTries()
    let l = lock(store, required: true, verifier: "argon9:newer")
    let r = await l.enter("246810")
    XCTAssertEqual(r, .unusable)
    XCTAssertEqual(store.load().failures, 0)
    XCTAssertTrue(l.covers)
  }

  func testForgetOrANewPairingClearsTheTries() async {
    let store = MemoryPinTries()
    let l = lock(store, required: true, verifier: pin)
    _ = await l.enter("111111")
    XCTAssertEqual(store.load().failures, 1)
    l.forget()
    XCTAssertEqual(store.load().failures, 0)
    XCTAssertFalse(l.covers)
    _ = await l.enter("111111")
    l.pairedAnew(required: true, pin: pin)
    XCTAssertEqual(store.load().failures, 0)
    XCTAssertTrue(l.covers)
  }

  func testALibraryNotRequiredToLockIsNeverCovered() {
    let l = lock(required: false, verifier: pin)
    XCTAssertNil(l.verifier, "no PIN kept without the lock")
    l.leftScreen()
    XCTAssertFalse(l.covers)
  }
}
