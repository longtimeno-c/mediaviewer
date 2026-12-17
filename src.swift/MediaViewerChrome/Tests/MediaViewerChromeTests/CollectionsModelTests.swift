// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// CollectionsModel.swift (compiled here through a symlink): how the Collections view reads
// mv_albums_call's answers (shapes from tests/test_album_abi.cpp), the requests it sends,
// and where a move puts a row. The verbs themselves are tested in tests/test_album_abi.cpp.
import XCTest

final class CollectionsModelTests: XCTestCase {
  func testListingReadsAlbumsKeptCollectionsAndRecentlyDeleted() {
    let text = """
      {"albums":[{"id":"t1","name":"Lisbon","count":2,"cover":"/p/t2.jpg","kind":"trip","origin":"app",
      "first":20260503,"last":20260507,"place":"Lisbon","pinned":true},
      {"id":"a1","name":"Beach","count":1,"cover":"","kind":"album","origin":"owner","pinned":false,
      "folder":"/p/Holiday","subfolders":true}],
      "deleted":[{"id":"d1","name":"Old","count":4}],"read_only":false}
      """
    let got = CollectionsJSON.listing(text)
    XCTAssertEqual(got.rows.map(\.id), ["t1", "a1"])
    XCTAssertTrue(got.rows[0].pinned)
    XCTAssertEqual(got.rows[0].detail, "2 items · Trip")
    XCTAssertTrue(got.rows[1].follows)
    XCTAssertEqual(got.rows[1].detail, "1 item · Kept in step with Holiday")
    XCTAssertEqual(got.deleted, [DeletedCollection(id: "d1", name: "Old", count: 4)])
    XCTAssertFalse(got.readOnly)
    XCTAssertTrue(CollectionsJSON.listing("{\"error\":\"MV_ERR_IO\"}").rows.isEmpty)
  }

  func testItemsKeepMissingOnes() {
    let text = """
      {"id":"a1","name":"Beach","items":[{"entry":"e1","path":"/p/a.jpg","name":"a.jpg","state":"here"},
      {"entry":"e2","path":"/p/b.jpg","name":"b.jpg","state":"missing"},
      {"entry":"e3","path":"photos:ABC","name":"","state":"remote"}],"missing":1}
      """
    let got = CollectionsJSON.items(text)
    XCTAssertEqual(got?.items.count, 3)
    XCTAssertEqual(got?.items[1].missing, true)
    XCTAssertEqual(got?.items[2].name, "photos:ABC")
    XCTAssertEqual(got?.missing, 1)
    XCTAssertNil(CollectionsJSON.items("{\"error\":\"MV_ERR_INVALID_ARG\"}"))
    XCTAssertEqual(CollectionWords.listTitle("Beach", missing: 1), "Beach (1 missing)")
    XCTAssertEqual(CollectionWords.listTitle("Beach", missing: 0), "Beach")
  }

  func testSuggestionsInEveryStateAndTheirAnswers() {
    XCTAssertEqual(CollectionsJSON.suggestions("{\"state\":\"unavailable\",\"suggestions\":[]}").state, .unavailable)
    XCTAssertEqual(CollectionsJSON.suggestions("{\"state\":\"computing\",\"suggestions\":[]}").state, .computing)
    XCTAssertEqual(CollectionsJSON.suggestions("not json").state, .unavailable)
    let text = """
      {"state":"ready","suggestions":[{"id":"s1","kind":"trip","first":20260503,"last":20260507,
      "place":"38,-10","people":[],"name":"Lisbon, 3–7 May 2026","reason":"42 photos in Lisbon",
      "items":["/p/1.jpg","/p/2.jpg"],"count":2,"cover":1,"cover_path":"/p/2.jpg"}]}
      """
    let got = CollectionsJSON.suggestions(text)
    XCTAssertEqual(got.state, .ready)
    XCTAssertEqual(got.cards.first?.coverPath, "/p/2.jpg")
    let card = got.cards[0]
    // Keep with an edited name: the object goes back whole, only its name changed.
    let keep = CollectionsJSON.object(CollectionsJSON.answer(card, keep: true, name: "  Lisbon  "))
    XCTAssertEqual(keep["do"] as? String, "keep")
    let sent = keep["suggestion"] as? [String: Any]
    XCTAssertEqual(sent?["name"] as? String, "Lisbon")
    XCTAssertEqual(sent?["place"] as? String, "38,-10")
    XCTAssertEqual(sent?["items"] as? [String], ["/p/1.jpg", "/p/2.jpg"])
    let plain = CollectionsJSON.object(CollectionsJSON.answer(card, keep: true))
    XCTAssertEqual((plain["suggestion"] as? [String: Any])?["name"] as? String, "Lisbon, 3–7 May 2026")
    let dismiss = CollectionsJSON.object(CollectionsJSON.answer(card, keep: false, name: "ignored"))
    XCTAssertEqual(dismiss["do"] as? String, "dismiss")
    XCTAssertEqual((dismiss["suggestion"] as? [String: Any])?["name"] as? String, "Lisbon, 3–7 May 2026")
  }

  func testMovesStayInTheirGroup() {
    let ids = ["p1", "p2", "a", "b", "c"]
    // Pinned p1, p2: p2 cannot go below the pinned ones, p1 not above the top.
    XCTAssertNil(CollectionOrder.before(ids, moving: 0, by: -1, groupStart: 0, groupEnd: 2))
    XCTAssertEqual(CollectionOrder.before(ids, moving: 0, by: 1, groupStart: 0, groupEnd: 2), "a")
    XCTAssertNil(CollectionOrder.before(ids, moving: 1, by: 1, groupStart: 0, groupEnd: 2))
    XCTAssertNil(CollectionOrder.before(ids, moving: 2, by: -1, groupStart: 2))
    XCTAssertEqual(CollectionOrder.before(ids, moving: 3, by: -1, groupStart: 2), "a")
    XCTAssertEqual(CollectionOrder.before(ids, moving: 3, by: 1, groupStart: 2), "")
    XCTAssertEqual(CollectionOrder.before(ids, moving: 2, by: 1, groupStart: 2), "c")
    XCTAssertNil(CollectionOrder.before(ids, moving: 4, by: 1, groupStart: 2))
  }

  func testWords() {
    XCTAssertEqual(CollectionWords.added(0, of: 1, to: "Beach"), "Already in Beach")
    XCTAssertEqual(CollectionWords.added(2, of: 3, to: "Beach"), "Added 2 items to Beach")
    XCTAssertEqual(CollectionWords.kind("on-this-day"), "On this day")
    XCTAssertEqual(CollectionsJSON.request("pin", ["id": "x", "pinned": true]), "{\"do\":\"pin\",\"id\":\"x\",\"pinned\":true}")
  }
}
