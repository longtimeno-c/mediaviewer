// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 S7: the swipe review. Answers, Undo, keep all like this, and the summary's change of mind.
import MobileKit
@testable import MobileUI
import XCTest

final class ClearOutReviewTests: XCTestCase {
  private func card(_ id: String, _ piles: [String], bytes: Int64 = 100) -> ClearOutCandidate {
    ClearOutCandidate(id: id, place: .photos, piles: piles, reasons: ["screenshot", "screen_size"], screen: "iPhone 15",
                      bytes: bytes)
  }

  private lazy var cards = [
    card("a", ["likely_junk", "old_screenshots"], bytes: 1000),
    card("b", ["black_shots"]),
    card("c", ["old_screenshots"], bytes: 300),
    card("d", ["short_clips"]),
  ]

  func testAnswersMoveThroughTheCardsAndUndoTakesThemBack() {
    var r = ClearOutReview(cards)
    XCTAssertEqual(r.current?.id, "a")
    r.answer(.bin)
    r.answer(.skip)
    r.answer(.keep)
    XCTAssertEqual(r.current?.id, "d")
    XCTAssertEqual(r.remaining, 1)
    XCTAssertEqual(r.toBin.map(\.id), ["a"])
    XCTAssertEqual(r.toBinBytes, 1000)
    XCTAssertEqual(r.kept.map(\.id), ["c"])
    r.undo()
    XCTAssertEqual(r.current?.id, "c")
    XCTAssertTrue(r.kept.isEmpty)
    r.answer(.bin)
    r.answer(.bin)
    XCTAssertTrue(r.isDone)
    XCTAssertEqual(Set(r.toBin.map(\.id)), ["a", "c", "d"])
  }

  func testKeepAllLikeThisKeepsThePileAheadAndSkipsPastIt() {
    var r = ClearOutReview(cards)
    // "a" is reviewed under its own pile, not Likely junk.
    XCTAssertEqual(r.current?.pile, "old_screenshots")
    r.keepAllLikeThis()
    XCTAssertEqual(Set(r.kept.map(\.id)), ["a", "c"])
    XCTAssertEqual(r.keptPiles, [ClearOutKeptPile(place: .photos, pile: "old_screenshots")])
    XCTAssertEqual(r.current?.id, "b")
    r.answer(.bin)  // b; c is already kept, so d is next
    XCTAssertEqual(r.current?.id, "d")
    r.undo()
    XCTAssertEqual(r.current?.id, "b")
    r.undo()  // the keep all like this
    XCTAssertEqual(r.current?.id, "a")
    XCTAssertTrue(r.kept.isEmpty)
    XCTAssertTrue(r.keptPiles.isEmpty)
    XCTAssertFalse(r.canUndo)
  }

  func testKeepAllLikeThisStaysInItsPlace() {
    let server = ClearOutCandidate(id: "s", place: .server, piles: ["old_screenshots"], reasons: [])
    var r = ClearOutReview([cards[0], server, cards[2]])
    r.keepAllLikeThis()
    XCTAssertEqual(Set(r.kept.map(\.id)), ["a", "c"])
    XCTAssertEqual(r.current?.id, "s")
  }

  func testBinningAKeptPilesCardInTheSummaryUnkeepsThePile() {
    var r = ClearOutReview(cards)
    r.keepAllLikeThis()
    XCTAssertFalse(r.keptPiles.isEmpty)
    r.change("c", to: .bin)
    XCTAssertTrue(r.keptPiles.isEmpty)
    XCTAssertEqual(r.kept.map(\.id), ["a"])
  }

  func testTheSummaryCanChangeAnAnswer() {
    var r = ClearOutReview(cards)
    for _ in cards { r.answer(.bin) }
    r.change("c", to: .keep)
    r.change("nope", to: .keep)
    XCTAssertEqual(r.toBin.map(\.id), ["a", "b", "d"])
    XCTAssertEqual(r.kept.map(\.id), ["c"])
  }

  func testNothingFoundIsDoneAtOnce() {
    let r = ClearOutReview([])
    XCTAssertTrue(r.isDone)
    XCTAssertTrue(r.toBin.isEmpty)
  }

  func testCopy() {
    XCTAssertEqual(ClearOutPiles.chips(cards[0]), ["Screenshot", "At iPhone 15 size"])
    XCTAssertEqual(ClearOutPiles.title("old_screenshots"), "Screenshots older than a year")
    let result = ClearOutCopy.result(ClearOutBinned(binned: 3, bytes: 0, declined: 2, failed: 1, protectedNow: 1))
    XCTAssertEqual(result, "3 moved to the trash. 2 kept: Photos was not allowed to delete them. "
                   + "1 could not be moved and were left as they were. "
                   + "1 kept: favourited, edited or put in an album since.")
    XCTAssertTrue(ClearOutCopy.toBin(1, 2048).hasPrefix("1 to move to the trash"))
  }
}
