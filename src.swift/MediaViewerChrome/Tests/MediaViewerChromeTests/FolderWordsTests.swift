// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// FolderWords.swift (compiled here through a symlink): a folder tile's line.
import XCTest

final class FolderWordsTests: XCTestCase {
  private func status(media: Int = 0, subfolders: Int = 0, photosInside: Bool = false,
                      otherFiles: Bool = false) -> String {
    FolderWords.status(loaded: true, searchStopped: false, media: media, subfolders: subfolders,
                       photosInside: photosInside, otherFiles: otherFiles)
  }

  func testAFolderOfOtherFilesIsNotEmpty() {
    XCTAssertEqual(status(otherFiles: true), "No photos")
    XCTAssertEqual(status(subfolders: 2, otherFiles: true), "No photos")
    XCTAssertEqual(status(subfolders: 2), "Folders only")
    XCTAssertEqual(status(), "Empty")
  }

  func testPhotosStillCountFirst() {
    XCTAssertEqual(status(media: 3, otherFiles: true), "3 items")
    XCTAssertEqual(status(media: 1, subfolders: 1), "1 item, 1 folder")
    XCTAssertEqual(status(photosInside: true, otherFiles: true), "Photos inside")
    XCTAssertEqual(FolderWords.status(loaded: false, searchStopped: false, media: 3, subfolders: 0,
                                      photosInside: false, otherFiles: true), "")
  }

  func testFilesHeader() {
    XCTAssertEqual(FolderWords.filesHeader(3), "Files  3")
  }

  func testFilesRowsOwnTheirArrows() {
    XCTAssertEqual(OtherFilesKeys.step(0, dir: -1, count: 3), OtherFilesKeys.backToGrid)
    XCTAssertEqual(OtherFilesKeys.step(1, dir: -1, count: 3), 0)
    XCTAssertEqual(OtherFilesKeys.step(0, dir: 1, count: 3), 1)
    XCTAssertEqual(OtherFilesKeys.step(2, dir: 1, count: 3), 2)
    XCTAssertEqual(OtherFilesKeys.step(1, dir: 0, count: 3), 1)
    XCTAssertEqual(OtherFilesKeys.step(5, dir: -1, count: 2), 0)
    XCTAssertEqual(OtherFilesKeys.step(0, dir: 1, count: 0), OtherFilesKeys.backToGrid)
  }
}
