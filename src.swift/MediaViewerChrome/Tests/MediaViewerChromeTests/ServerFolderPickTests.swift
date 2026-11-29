// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// ServerFolderPick.swift (compiled here through a symlink): the values behind Photos Library's
// server folder sheet. Backing up into a folder made inside a server's folder is tested over a
// real service in tests/test_desktop_client.cpp.
import XCTest

final class ServerFolderPickTests: XCTestCase {
  func testListingLinesBecomeFolders() {
    let listed = ServerFolder.parse(listing: "Ana\tremote:s/photos/Ana/\nBen\tremote:s/photos/Ben/\n")
    XCTAssertEqual(listed, [ServerFolder(key: "remote:s/photos/Ana/", name: "Ana"),
                            ServerFolder(key: "remote:s/photos/Ben/", name: "Ben")])
    // A line without a key is not a folder; nothing listed is nothing.
    XCTAssertEqual(ServerFolder.parse(listing: "Odd\t\nloose\n"), [])
    XCTAssertEqual(ServerFolder.parse(listing: ""), [])
  }

  func testTheTrailOpensFoldersAndNeverLeavesTheSharedFolder() {
    var trail = ServerFolderTrail(root: ServerFolder(key: "remote:s/photos/", name: "Home › Photos"))
    XCTAssertFalse(trail.canGoBack)
    XCTAssertEqual(trail.title, "Home › Photos")
    trail.open(ServerFolder(key: "remote:s/photos/Ana/", name: "Ana"))
    trail.open(ServerFolder(key: "remote:s/photos/Ana/Trips/", name: "Trips"))
    XCTAssertEqual(trail.current.key, "remote:s/photos/Ana/Trips/")
    XCTAssertEqual(trail.title, "Home › Photos › Ana › Trips")
    trail.back()
    trail.back()
    trail.back()  // already at the shared folder
    XCTAssertEqual(trail.current.key, "remote:s/photos/")
    XCTAssertFalse(trail.canGoBack)
  }

  func testNewFolderTakesOnlyAPlainFolderName() {
    XCTAssertEqual(ServerFolder.folderName("  Ana "), "Ana")
    XCTAssertEqual(ServerFolder.folderName("Ana's phone"), "Ana's phone")
    for refused in ["", "   ", ".hidden", "a/b", "a\\b", "a:b", "what?", "trail.", "CON", "com1.txt", "lpt9",
                    String(repeating: "x", count: 256)] {
      XCTAssertNil(ServerFolder.folderName(refused), refused)
    }
  }
}
