// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The phone keeps its last run across launches, as the desktop's backup does (owner, 2026-12-01).
import Foundation
import MobileKit
import XCTest

final class BackupLastRunTests: XCTestCase {
  func testItSurvivesBeingSavedAndSaysWhatHappened() throws {
    let run = BackupLastRun(finished: Date(timeIntervalSince1970: 1_800_000_000), copied: 12, failed: 1, trashed: 2)
    let back = try JSONDecoder().decode(BackupLastRun.self, from: JSONEncoder().encode(run))
    XCTAssertEqual(back, run)
    let line = run.line(now: Date(timeIntervalSince1970: 1_800_000_180))
    XCTAssertTrue(line.hasPrefix("Last backed up "), line)
    XCTAssertTrue(line.contains("12 copied"), line)
    XCTAssertTrue(line.contains("2 moved to the trash"), line)
    XCTAssertTrue(line.contains("1 failed"), line)
  }

  // Issue #818: the Mac and the phone back up together, and each says what the other covered.
  func testItSaysWhatTheOtherDeviceCovered() throws {
    let run = BackupLastRun(finished: Date(timeIntervalSince1970: 1_800_000_000), copied: 30, failed: 0, trashed: 0,
                            byOther: 28, elsewhere: 2, others: ["MacBook"], undated: 0)
    let back = try JSONDecoder().decode(BackupLastRun.self, from: JSONEncoder().encode(run))
    XCTAssertEqual(back, run)
    let line = run.line(now: Date(timeIntervalSince1970: 1_800_000_060))
    XCTAssertTrue(line.contains("30 copied"), line)
    XCTAssertTrue(line.contains("28 already backed up by MacBook"), line)
    XCTAssertTrue(line.contains("2 being backed up by MacBook"), line)
    XCTAssertFalse(line.contains("date"), line)
    // Two other devices, or none named by the server.
    XCTAssertEqual(BackupLastRun(finished: .now, copied: 0, failed: 0, trashed: 0, byOther: 1, others: ["MacBook", "iPad"]).othersName,
                   ListFormatter.localizedString(byJoining: ["MacBook", "iPad"]))
    XCTAssertEqual(BackupLastRun(finished: .now, copied: 0, failed: 0, trashed: 0, byOther: 1).othersName, "another device")
  }

  // Issue #817: a copy the server could not date is said in plain words, never silently.
  func testItSaysWhenACopyCouldNotBeDated() {
    let one = BackupLastRun(finished: Date(timeIntervalSince1970: 1_800_000_000), copied: 5, failed: 0, trashed: 0, undated: 1)
    XCTAssertTrue(one.line().contains("1 copy on the server could not take the date the photo was taken; it tries again next time"))
    let many = BackupLastRun(finished: Date(timeIntervalSince1970: 1_800_000_000), copied: 5, failed: 0, trashed: 0, undated: 3)
    XCTAssertTrue(many.line().contains("3 copies on the server could not take the date"))
  }

  // A run saved by a build from before these counts still reads, with none of them.
  func testARunSavedBeforeReadsWithNoneOfTheNewCounts() throws {
    let old = #"{"finished":800000000,"copied":4,"failed":0,"trashed":1}"#
    let run = try JSONDecoder().decode(BackupLastRun.self, from: Data(old.utf8))
    XCTAssertEqual(run.copied, 4)
    XCTAssertEqual(run.byOther, 0)
    XCTAssertEqual(run.undated, 0)
    XCTAssertEqual(run.others, [])
  }

  func testTheDesktopsLayoutsAreOffered() {
    XCTAssertEqual(BackupLayout(rawValue: 0), .yearAndDay)
    XCTAssertEqual(BackupLayout(rawValue: 3), .day)
    XCTAssertEqual(BackupLayout.yearAndDay.example, "2026/2026-09-21/IMG_0412.HEIC")
    XCTAssertEqual(BackupLayout.allCases.count, 6)
  }
}
