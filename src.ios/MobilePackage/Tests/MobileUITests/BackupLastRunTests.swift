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

  func testTheDesktopsLayoutsAreOffered() {
    XCTAssertEqual(BackupLayout(rawValue: 0), .yearAndDay)
    XCTAssertEqual(BackupLayout(rawValue: 3), .day)
    XCTAssertEqual(BackupLayout.yearAndDay.example, "2026/2026-09-21/IMG_0412.HEIC")
    XCTAssertEqual(BackupLayout.allCases.count, 6)
  }
}
