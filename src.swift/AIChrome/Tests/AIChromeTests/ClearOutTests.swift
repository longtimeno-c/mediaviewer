// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #832 S2: Clear out's words and the pack's JSON read into the review's values.
// The ids are the pack's (src/addons/ai/clearout.cpp): one that gains no words
// here would show to a person as a raw id.
import XCTest
@testable import AIChrome

final class ClearOutTests: XCTestCase {
  private static let repo = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
    .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
  /// Every pile and reason the pack can send, as clearout.cpp names them.
  private static func packIDs(_ table: String) throws -> [String] {
    let here = URL(fileURLWithPath: #filePath)
    let source = here.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().deletingLastPathComponent()
      .appendingPathComponent("src/addons/ai/clearout.cpp")
    let text = try String(contentsOf: source, encoding: .utf8)
    guard let start = text.range(of: table) else { return [] }
    let tail = text[start.upperBound...]
    guard let end = tail.range(of: "\n}") else { return [] }
    let body = tail[..<end.lowerBound]
    let regex = try NSRegularExpression(pattern: "\"([a-z_0-9]+)\"")
    let s = String(body)
    return regex.matches(in: s, range: NSRange(s.startIndex..., in: s)).compactMap {
      Range($0.range(at: 1), in: s).map { String(s[$0]) }
    }
  }

  func testEveryPileHasWordsAndAWhy() throws {
    let piles = try Self.packIDs("kPileIds = {")
    XCTAssertEqual(piles.count, 12)
    for id in piles {
      XCTAssertNotEqual(ClearOutText.pile(id), id, id)
      XCTAssertFalse(ClearOutText.why(id).isEmpty, id)
    }
  }

  func testEveryReasonHasWords() throws {
    let reasons = try Self.packIDs("std::string_view reason_id(")
    XCTAssertGreaterThan(reasons.count, 20)
    for id in reasons where id != "screen_size" {
      XCTAssertNotEqual(ClearOutText.reason(id, screen: ""), id.replacingOccurrences(of: "_", with: " "), id)
    }
    XCTAssertEqual(ClearOutText.reason("screen_size", screen: "iPhone 15"), "At iPhone 15 size")
  }

  func testEveryProtectionHasWords() throws {
    let ids = try Self.packIDs("std::string_view protect_id(")
    XCTAssertGreaterThan(ids.count, 10)
    for id in ids {
      XCTAssertNotEqual(ClearOutText.protection(id), id.replacingOccurrences(of: "_", with: " "), id)
    }
  }

  func testSummaryAndPileParse() throws {
    let summary = try XCTUnwrap(parseJSON("""
    {"piles":[{"id":"likely_junk","count":3,"bytes":4096,"sample":["/a.png","/b.png"]},
              {"id":"short_clips","count":0,"bytes":0,"sample":[]}],
     "protected":7,"protected_by":{"favourite":7},"staged":2,"staged_bytes":900,"looks":true}
    """) as? [String: Any])
    let s = ClearOutModel.summary(summary)
    XCTAssertEqual(s.piles.map(\.id), ["likely_junk"])  // an empty pile is not listed
    XCTAssertEqual(s.piles[0].sample, ["/a.png", "/b.png"])
    XCTAssertEqual(s.protectedCount, 7)
    XCTAssertEqual(s.staged, 2)
    XCTAssertEqual(s.stagedBytes, 900)
    XCTAssertTrue(s.looks)

    let pile = parseJSON("""
    {"pile":"old_screenshots","total":1,"items":[{"id":5,"key":"photos:abc","kind":"photo","bytes":12,
      "w":1179,"h":2556,"ms":0,"when":1600000000,"score":0.9,"screen":"iPhone 15",
      "reasons":["screenshot","screen_size"],"piles":["old_screenshots"]}]}
    """) as? [String: Any]
    let items = ClearOutModel.items(pile)
    XCTAssertEqual(items.count, 1)
    XCTAssertEqual(items[0].key, "photos:abc")
    XCTAssertEqual(items[0].screen, "iPhone 15")
    XCTAssertEqual(items[0].reasons, ["screenshot", "screen_size"])
    XCTAssertTrue(ClearOutModel.items(nil).isEmpty)

    let rules = ClearOutModel.rules(try XCTUnwrap(parseJSON(
      #"{"piles":[{"place":"photos:","pile":"old_screenshots"}],"like":["/x.png"]}"#) as? [String: Any]))
    XCTAssertEqual(rules.piles, [ClearOutRules.PileRule(place: "photos:", pile: "old_screenshots")])
    XCTAssertEqual(rules.like, ["/x.png"])
  }

  func testRatesAndDemotedPilesLast() throws {
    // S8: a demoted pile is listed after the others, with words that say why.
    let summary = try XCTUnwrap(parseJSON("""
    {"piles":[{"id":"saved_from_apps","count":4,"bytes":1,"sample":[],"demoted":true},
              {"id":"black_shots","count":2,"bytes":1,"sample":[]}],
     "protected":0,"staged":0,"staged_bytes":0,"looks":true}
    """) as? [String: Any])
    let piles = ClearOutModel.summary(summary).piles
    XCTAssertEqual(ClearOutModel.shown(piles, skipped: [], demoted: false).map(\.id), ["black_shots"])  // hidden
    let shown = ClearOutModel.shown(piles, skipped: [], demoted: true)
    XCTAssertEqual(shown.map(\.id), ["black_shots", "saved_from_apps"])
    XCTAssertTrue(shown[1].demoted)
    XCTAssertEqual(ClearOutModel.shown(piles, skipped: ["black_shots"], demoted: true).map(\.id), ["saved_from_apps"])
    XCTAssertEqual(ClearOutText.showDemoted(1), "Show 1 pile you keep most of")

    // A decision in Likely junk counts toward the item's own pile.
    let item = ClearOutItem(id: 1, key: "k", kind: "photo", bytes: 1, width: 1, height: 1, ms: 0, when: 0, screen: "",
                            reasons: [], piles: ["likely_junk", "black_shots"])
    XCTAssertEqual(item.tallyPile(in: "likely_junk"), "black_shots")
    XCTAssertEqual(item.tallyPile(in: "black_shots"), "black_shots")
    XCTAssertFalse(ClearOutText.demoted.isEmpty)

    let rates = ClearOutModel.rates(try XCTUnwrap(parseJSON("""
    {"piles":[{"id":"saved_from_apps","bins":8,"keeps":12,"demoted":true},
              {"id":"black_shots","bins":0,"keeps":0,"demoted":false}],"min_decided":20,"bar":0.85}
    """) as? [String: Any]))
    XCTAssertEqual(rates.map(\.id), ["saved_from_apps"])  // never answered: not listed
    XCTAssertEqual(rates[0].binPercent, 40)
    XCTAssertEqual(ClearOutText.rate(rates[0]), "Saved from messages and apps: binned 40% of 20 (shown last)")
  }

  func testAgeWords() {
    let now = Date(timeIntervalSince1970: 2_000_000_000)
    XCTAssertNil(ClearOutText.age(0, now: now))
    XCTAssertNil(ClearOutText.age(2_000_000_000 - 10 * 86_400, now: now))
    XCTAssertEqual(ClearOutText.age(2_000_000_000 - 100 * 86_400, now: now), "3 months old")
    XCTAssertEqual(ClearOutText.age(2_000_000_000 - 400 * 86_400, now: now), "1 year old")
    XCTAssertEqual(ClearOutText.age(2_000_000_000 - 1_000 * 86_400, now: now), "2 years old")
  }

  /// #832 S3: every reason the pack's commit gives for keeping an item has words.
  func testEveryCommitRefusalHasWords() throws {
    let engine = try String(contentsOf: Self.repo.appendingPathComponent("src/addons/ai/engine.cpp"), encoding: .utf8)
    let start = try XCTUnwrap(engine.range(of: "if (op == \"commit\") {"))
    let body = String(engine[start.upperBound...].prefix(6000))
    let regex = try NSRegularExpression(pattern: #"why = "([a-z_]+)""#)
    let ids = Set(regex.matches(in: body, range: NSRange(body.startIndex..., in: body)).compactMap {
      Range($0.range(at: 1), in: body).map { String(body[$0]) }
    })
    XCTAssertTrue(ids.contains("no_trash"))
    for id in ids where id != "unrecorded" {
      XCTAssertNotEqual(ClearOutText.kept(id), "could not be moved", id)
    }
  }
}
