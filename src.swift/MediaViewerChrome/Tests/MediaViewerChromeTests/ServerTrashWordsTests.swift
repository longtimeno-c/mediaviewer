// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// ServerTrashWords.swift (compiled here through a symlink), issue #834: the values behind the
// Server admin sheet's Trash section. The verbs themselves are tested over a real service in
// tests/test_phone_pairing.cpp ("[serve-trash]").
import XCTest

final class ServerTrashWordsTests: XCTestCase {
  private func json(_ text: String) -> [String: Any] {
    (try? JSONSerialization.jsonObject(with: Data(text.utf8))) as? [String: Any] ?? [:]
  }

  func testFoldersCarryTheirTrashAndTheAutomaticEmptying() {
    let roots = json(#"{"roots":[{"id":"a1","label":"Photos","trash":{"bytes":4210000,"files":12}},{"id":"b2","label":"Video"},{"label":"x"}],"trash_days":90}"#)
    XCTAssertEqual(TrashWords.folders(roots), [TrashFolder(id: "a1", label: "Photos", trashBytes: 4_210_000, trashFiles: 12),
                                               TrashFolder(id: "b2", label: "Video", trashBytes: 0, trashFiles: 0)])
    XCTAssertEqual(TrashWords.autoDays(roots), 90)
    XCTAssertNil(TrashWords.autoDays(json(#"{"roots":[]}"#)))  // a server from before
  }

  func testAPageKeepsItsDaysItemsAndNext() {
    let p = TrashWords.page(json(#"{"count":3,"bytes":12,"capped":false,"days":[{"day":"2026-12-14","count":2,"bytes":10}],"entries":[{"day":"2026-12-14","rel":"Trips/2026/a.jpg","size":5,"mtime":9},{"day":"","rel":"x"}],"next":1}"#))
    XCTAssertEqual(p.count, 3)
    XCTAssertEqual(p.days, [TrashDay(day: "2026-12-14", count: 2, bytes: 10)])
    XCTAssertEqual(p.items, [TrashItem(day: "2026-12-14", rel: "Trips/2026/a.jpg", size: 5, mtime: 9)])
    XCTAssertEqual(p.items[0].name, "a.jpg")
    XCTAssertEqual(p.items[0].folder, "Trips/2026")
    XCTAssertEqual(p.next, 1)
    XCTAssertNil(TrashWords.page(json(#"{"entries":[]}"#)).next)
    XCTAssertEqual(TrashItem(day: "d", rel: "top.jpg", size: 0, mtime: 0).folder, "")
  }

  func testWords() {
    XCTAssertEqual(TrashWords.summary(files: 0, bytes: 0), "Empty")
    XCTAssertTrue(TrashWords.summary(files: 1, bytes: 850).hasPrefix("1 item · "))
    XCTAssertTrue(TrashWords.emptyQuestion(folder: "Photos", files: 12, bytes: 4_210_000)
      .hasPrefix("Permanently delete 12 items ("))
    XCTAssertTrue(TrashWords.emptyQuestion(folder: "Photos", files: 2, bytes: 1).hasSuffix("from the trash of “Photos”? This can't be undone."))
    XCTAssertEqual(TrashWords.restored(asked: "a.jpg", placed: "a (2).jpg"), "Put back as “a (2).jpg”: “a.jpg” was taken.")
    XCTAssertEqual(TrashWords.restored(asked: "a.jpg", placed: "a.jpg"), "Put back “a.jpg”.")
    XCTAssertEqual(TrashWords.emptied(files: 0, bytes: 0, left: 0), "Nothing was deleted.")
    XCTAssertEqual(TrashWords.autoWords(0), "Never")
    XCTAssertEqual(TrashWords.autoWords(30), "After 30 days")
    XCTAssertEqual(TrashWords.autoWords(365), "After 1 year")
    let day = TrashWords.day("2026-12-14", locale: Locale(identifier: "en_GB"))
    XCTAssertTrue(day.hasPrefix("Deleted Monday"), day)
    XCTAssertTrue(day.contains("2026"), day)
    XCTAssertEqual(TrashWords.day("nope"), "nope")
  }

  func testVerbs() {
    XCTAssertEqual(TrashWords.list(root: "a1")["do"] as? String, "trash_list")
    XCTAssertNil(TrashWords.list(root: "a1")["offset"])
    XCTAssertEqual(TrashWords.list(root: "a1", offset: 200)["offset"] as? Int64, 200)
    let r = TrashWords.restore(root: "a1", day: "2026-12-14", rel: "a.jpg")
    XCTAssertEqual(r["do"] as? String, "trash_restore")
    XCTAssertEqual(r["rel"] as? String, "a.jpg")
    XCTAssertEqual(TrashWords.empty(root: "a1")["do"] as? String, "trash_empty")
    XCTAssertEqual(TrashWords.setAutoDays(90)["days"] as? Int64, 90)
    XCTAssertEqual(TrashWords.dayChoices, [0, 30, 90, 365])
  }
}
