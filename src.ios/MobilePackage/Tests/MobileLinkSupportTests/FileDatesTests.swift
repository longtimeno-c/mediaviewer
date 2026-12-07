// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// File mode's dates: a folder copied to the server in one go is dated by when each file was taken,
// not when it was copied, and is passed on re-sorted as those dates are read.
import MobileLinkSupport
import XCTest

final class FileDatesTests: XCTestCase {
  private let copied: Int64 = 1_796_600_000  // all copied to the server the same evening
  private let summer = Date(timeIntervalSince1970: 1_781_000_000)
  private let autumn = Date(timeIntervalSince1970: 1_792_000_000)

  func testAFileIsDatedWhenTakenOnceThatIsKnown() {
    let mtime = Date(timeIntervalSince1970: TimeInterval(copied))
    XCTAssertEqual(FileDates.capturedAt(nil, mtime: copied), mtime, "nothing read yet")
    let undated = FileFacts(fields: [], camera: "", lens: "", seconds: 9)
    XCTAssertEqual(FileDates.capturedAt(undated, mtime: copied), mtime)
    XCTAssertEqual(FileDates.capturedAt(undated.with(takenAt: nil), mtime: copied), mtime, "it says none")
    XCTAssertEqual(FileDates.capturedAt(undated.with(takenAt: summer), mtime: copied), summer)
  }

  func testAFolderCopiedInOneGoSortsByWhenItWasTaken() {
    let now = Date(timeIntervalSince1970: TimeInterval(copied))
    let files: [(date: Date, path: String)] = [
      (now, "2026/IMG_0010.JPG"),  // no date in it: stays with the copy's
      (summer, "2026/IMG_0002.MOV"),
      (autumn, "2026/IMG_0005.JPG"),
      (summer, "2026/IMG_0001.MOV"),
    ]
    XCTAssertEqual(files.sorted(by: FileDates.newestFirst).map(\.path),
                   ["2026/IMG_0010.JPG", "2026/IMG_0005.JPG", "2026/IMG_0001.MOV", "2026/IMG_0002.MOV"])
  }

  func testTheFolderIsPassedOnAtAPaceAndOnceAtTheEnd() {
    let pace = RedatePace(pace: 1.5)
    let t0 = Date(timeIntervalSince1970: 1000)
    XCTAssertFalse(pace.take(now: t0), "nothing learnt")
    XCTAssertFalse(pace.take(now: t0, finished: true), "nothing learnt, even at the end")

    pace.noteLearnt()
    XCTAssertTrue(pace.take(now: t0), "the first date goes at once")
    XCTAssertFalse(pace.take(now: t0), "once")

    pace.noteLearnt()
    XCTAssertFalse(pace.take(now: t0.addingTimeInterval(1)), "too soon after the last")
    XCTAssertTrue(pace.take(now: t0.addingTimeInterval(1.5)))

    pace.noteLearnt()
    XCTAssertTrue(pace.take(now: t0.addingTimeInterval(1.6), finished: true), "the end does not wait")
    XCTAssertFalse(pace.take(now: t0.addingTimeInterval(9), finished: true), "nothing left")
  }
}
