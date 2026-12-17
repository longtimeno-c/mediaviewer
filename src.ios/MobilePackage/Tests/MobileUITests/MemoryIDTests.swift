// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
import MobileKit
import XCTest

private func item(_ n: Int) -> MediaItem {
  MediaItem(id: MediaID("\(n)"), kind: .photo, capturedAt: Date(timeIntervalSince1970: TimeInterval(1_700_000_000 - n * 3600)),
            pixelWidth: 4, pixelHeight: 3, duration: nil, fileName: "\(n).jpg")
}

/// #815: a Memory's id is albums' suggestion_id (src/album/album.h), the value the core gives.
final class MemoryIDTests: XCTestCase {
  func testTheSameIdAsTheCore() {
    // tests/test_ai_timeline.cpp and test_mobile_search.cpp check these values against the C++.
    XCTAssertEqual(Memory.collectionID(kind: .onThisDay, first: 20241214, last: 20241214, place: ""),
                   "bb07479a467b4e2cef67c305dfae7069")
    XCTAssertEqual(Memory.collectionID(kind: .onThisDay, first: 19700112, last: 19700112, place: ""),
                   "0204d06bfedab366926928d2f292afcb")
    XCTAssertEqual(Memory.collectionID(kind: .trip, first: 20250501, last: 20250507, place: "38,-10"),
                   "310faff3b8e126955344275390713216")
    let m = Memory(kind: .onThisDay, first: 20241214, last: 20241214, count: 3, cover: nil, name: "")
    XCTAssertEqual(m.id, "bb07479a467b4e2cef67c305dfae7069")
  }

  func testOnThisDayFollowsTheCoresLeapDayRule() {
    XCTAssertTrue(Memory.onThisDay(20241214, today: 20251214))
    XCTAssertFalse(Memory.onThisDay(20251214, today: 20251214))  // not today itself
    XCTAssertFalse(Memory.onThisDay(0, today: 20251214))
    XCTAssertTrue(Memory.onThisDay(20240229, today: 20250228))   // no 29th this year
    XCTAssertFalse(Memory.onThisDay(20240229, today: 20280228))  // 2028 has its own 29th
    XCTAssertTrue(Memory.onThisDay(20240229, today: 20280229))
    XCTAssertFalse(Memory.onThisDay(20230228, today: 20280229))
  }

  func testDroppingItemsKeepsTheCoresDays() {
    // Two dated days and No date, as the core lists them; item 4's capture time would say otherwise.
    let list = ArrayMediaList((0..<6).map(item), days: [
      DayRange(key: 20241214, range: 0..<2, cover: item(1)),
      DayRange(key: 20241213, range: 2..<4, cover: item(2)),
      DayRange(key: 0, range: 4..<6, cover: item(4)),
    ])
    let gone: Set<String> = ["1", "2", "3"]
    let out = ArrayMediaList.timeline(list, without: { gone.contains($0.id.raw) })
    XCTAssertEqual(out.count, 3)
    XCTAssertEqual(out.days.map(\.key), [20241214, 0])  // the emptied day goes; No date stays
    XCTAssertEqual(out.days.map(\.range), [0..<1, 1..<3])
    XCTAssertEqual(out.days[0].cover?.id, item(0).id)     // its cover went: the middle one
    XCTAssertEqual(out.days[1].cover?.id, item(4).id)     // kept
  }
}
