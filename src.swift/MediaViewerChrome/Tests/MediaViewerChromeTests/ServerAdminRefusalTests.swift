// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// ServerAdminRefusal.swift (compiled here through a symlink): what the Administer sheet and
// Settings → Servers say when a server does not offer its admin. The server's reasons are tested
// over a real service in tests/test_desktop_client.cpp.
import XCTest

final class ServerAdminRefusalTests: XCTestCase {
  func testEachReasonSaysWhatToDoOnTheServer() {
    let phone = ServerAdminRefusal.words("not-computer", server: "FamilyNas")
    XCTAssertTrue(phone.contains("knows this Mac as a phone"))
    XCTAssertTrue(phone.contains("This is a computer"))
    XCTAssertTrue(ServerAdminRefusal.words("limited", server: "FamilyNas").contains("No time limit"))
    XCTAssertTrue(ServerAdminRefusal.words("guest", server: "FamilyNas").contains("guest code"))
    // An older server gives no reason: the words say so rather than guess.
    let older = ServerAdminRefusal.words("older", server: "FamilyNas")
    XCTAssertTrue(older.contains("latest update"))
    XCTAssertEqual(older, ServerAdminRefusal.words("", server: "FamilyNas"))
  }

  func testRowDetailNamesStateRoleAndAdmin() {
    XCTAssertEqual(ServerAdminRefusal.rowDetail(state: "online", role: "change", admin: "not-computer"),
                   "Online · Can change files · Known there as a phone")
    XCTAssertEqual(ServerAdminRefusal.rowDetail(state: "online", role: "change", admin: "offered"),
                   "Online · Can change files · Can be administered from here")
    XCTAssertEqual(ServerAdminRefusal.rowDetail(state: "unreachable", role: "", admin: ""), "Not answering")
  }
}
