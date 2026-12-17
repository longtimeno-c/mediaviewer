// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV's own logic (docs/plans/apple-tv.md): launch's screen, the slideshow's order, its
// settings and its runner, and reading a pasted pairing link.
import Foundation
import MobileKit
import XCTest

@testable import TVKit

final class TVStageTests: XCTestCase {
  private func snapshot(hasLibrary: Bool, catalogue: Bool, fileMode: Bool = false,
                        synology: SynologyState = .reachable(address: "nas", overInternet: false)) -> ConnectionSnapshot {
    var s = ConnectionSnapshot(hasLibrary: hasLibrary, synology: synology, macNearby: false,
                               catalogue: catalogue ? CatalogueInfo(source: .synology, updatedAt: Date(), itemCount: 3, epoch: 1) : nil,
                               cacheBytes: 0)
    s.fileMode = fileMode
    return s
  }

  func testNoLibraryIsWelcome() {
    XCTAssertEqual(TVStage.stage(for: snapshot(hasLibrary: false, catalogue: false)), .welcome)
  }

  func testPairedNeverCopiedGoesBackToTheCopy() {
    XCTAssertEqual(TVStage.stage(for: snapshot(hasLibrary: true, catalogue: false)), .firstCopy)
  }

  func testEndedAccessIsTheLibraryNotACopyTheServerWouldRefuse() {
    XCTAssertEqual(TVStage.stage(for: snapshot(hasLibrary: true, catalogue: false, synology: .accessEnded)), .library)
  }

  func testFileModeAndCatalogueAreTheLibrary() {
    XCTAssertEqual(TVStage.stage(for: snapshot(hasLibrary: true, catalogue: false, fileMode: true)), .library)
    XCTAssertEqual(TVStage.stage(for: snapshot(hasLibrary: true, catalogue: true)), .library)
  }
}

final class SlideshowOrderTests: XCTestCase {
  func testInOrderStartsAtTheChosenPictureAndWrapsRound() {
    let order = SlideshowOrder(candidates: [0, 2, 3, 5], startingAt: 3, shuffle: false, seed: 1)
    XCTAssertEqual(order.indices, [3, 5, 0, 2])
    XCTAssertEqual(order.position(after: 3), 0)
    XCTAssertEqual(order.position(before: 0), 3)
  }

  func testShuffleKeepsEveryPictureOnceAndTheChosenOneFirst() {
    let candidates = Array(0..<200)
    let order = SlideshowOrder(candidates: candidates, startingAt: 77, shuffle: true, seed: 42)
    XCTAssertEqual(order.indices.first, 77)
    XCTAssertEqual(order.indices.sorted(), candidates)
    XCTAssertNotEqual(order.indices, [77] + candidates.filter { $0 != 77 }, "shuffled, not in order")
  }

  func testTheSameSeedGivesTheSameOrderAndAnotherSeedAnother() {
    let a = SlideshowOrder(candidates: Array(0..<50), shuffle: true, seed: 7)
    XCTAssertEqual(a, SlideshowOrder(candidates: Array(0..<50), shuffle: true, seed: 7))
    XCTAssertNotEqual(a, SlideshowOrder(candidates: Array(0..<50), shuffle: true, seed: 8))
  }

  func testAChosenClipStartsFromTheFirstPhoto() {
    // The picture chosen was a clip, which is not a candidate: the show starts at the list's top.
    XCTAssertEqual(SlideshowOrder(candidates: [1, 2], startingAt: 0, shuffle: false, seed: 0).indices, [1, 2])
  }

  func testClipsAreLeftOut() {
    let day = Date(timeIntervalSince1970: 1_700_000_000)
    func item(_ n: Int, _ kind: MediaKind) -> MediaItem {
      MediaItem(id: MediaID("\(n)"), kind: kind, capturedAt: day, pixelWidth: 4, pixelHeight: 3,
                duration: kind == .clip ? 3 : nil, fileName: "\(n)")
    }
    let list = ArrayMediaList([item(0, .photo), item(1, .clip), item(2, .photo), item(3, .clip)])
    XCTAssertEqual(SlideshowOrder.photoCandidates(of: list), [0, 2])
  }

  func testNoPhotosIsEmptyAndMovesNowhere() {
    let order = SlideshowOrder(candidates: [], shuffle: true, seed: 3)
    XCTAssertTrue(order.isEmpty)
    XCTAssertEqual(order.position(after: 0), 0)
  }
}

final class SlideshowSettingsTests: XCTestCase {
  func testAnIntervalNotOfferedFallsBackToTheDefault() {
    XCTAssertEqual(SlideshowSettings(interval: 4).interval, SlideshowSettings.defaultInterval)
  }

  func testNextIntervalGoesRound() {
    var s = SlideshowSettings(interval: 30)
    s = s.withNextInterval()
    XCTAssertEqual(s.interval, 3)
  }

  func testTheCrossFadeFitsInsideTheShortestInterval() {
    XCTAssertLessThan(SlideshowSettings.crossFade, SlideshowSettings.intervals.min()!)
  }

  func testSettingsAreKept() {
    let defaults = UserDefaults(suiteName: "tv-slideshow-\(UUID().uuidString)")!
    XCTAssertEqual(SlideshowSettings.load(from: defaults), SlideshowSettings())
    SlideshowSettings(interval: 15, shuffle: true).save(to: defaults)
    XCTAssertEqual(SlideshowSettings.load(from: defaults), SlideshowSettings(interval: 15, shuffle: true))
  }
}

@MainActor
final class SlideshowRunnerTests: XCTestCase {
  /// A sleep that never ends by itself: the test fires the timer.
  private static let forever: @Sendable (TimeInterval) async throws -> Void = { _ in
    try await Task.sleep(for: .seconds(3600))
  }

  func testKeepsTheScreenAwakeExactlyWhileItRuns() {
    var awake: [Bool] = []
    let runner = SlideshowRunner(order: SlideshowOrder(candidates: [0, 1], shuffle: false, seed: 0),
                                 settings: SlideshowSettings(), keepAwake: { awake.append($0) }, sleep: Self.forever)
    runner.start()
    runner.togglePause()  // paused is still on screen: still awake
    runner.start()        // twice is once
    XCTAssertEqual(awake, [true])
    runner.stop()
    runner.stop()
    XCTAssertEqual(awake, [true, false])
  }

  func testAnEmptyShowNeverStartsOrHoldsTheScreen() {
    var awake: [Bool] = []
    let runner = SlideshowRunner(order: SlideshowOrder(candidates: [], shuffle: false, seed: 0),
                                 settings: SlideshowSettings(), keepAwake: { awake.append($0) }, sleep: Self.forever)
    runner.start()
    XCTAssertFalse(runner.isRunning)
    XCTAssertNil(runner.currentIndex)
    XCTAssertEqual(awake, [])
  }

  func testTheTimerMovesOnUnlessPaused() {
    let runner = SlideshowRunner(order: SlideshowOrder(candidates: [4, 5, 6], shuffle: false, seed: 0),
                                 settings: SlideshowSettings(), keepAwake: { _ in }, sleep: Self.forever)
    runner.start()
    XCTAssertEqual(runner.currentIndex, 4)
    XCTAssertEqual(runner.nextIndex, 5)
    runner.timerFired()
    XCTAssertEqual(runner.currentIndex, 5)
    runner.togglePause()
    runner.timerFired()
    XCTAssertEqual(runner.currentIndex, 5, "paused")
    runner.togglePause()
    runner.timerFired()
    runner.timerFired()
    XCTAssertEqual(runner.currentIndex, 4, "round to the first")
  }

  func testSkippingByHandWorksPausedAndWraps() {
    let runner = SlideshowRunner(order: SlideshowOrder(candidates: [1, 2, 3], shuffle: false, seed: 0),
                                 settings: SlideshowSettings(), keepAwake: { _ in }, sleep: Self.forever)
    runner.start()
    runner.togglePause()
    runner.previous()
    XCTAssertEqual(runner.currentIndex, 3)
    runner.next()
    runner.next()
    XCTAssertEqual(runner.currentIndex, 2)
  }

  func testARealTimerAdvances() async {
    let runner = SlideshowRunner(order: SlideshowOrder(candidates: [0, 1, 2], shuffle: false, seed: 0),
                                 settings: SlideshowSettings(), keepAwake: { _ in },
                                 sleep: { _ in try await Task.sleep(for: .milliseconds(20)) })
    runner.start()
    for _ in 0..<200 where runner.currentIndex == 0 { try? await Task.sleep(for: .milliseconds(10)) }
    XCTAssertNotEqual(runner.currentIndex, 0)
    runner.stop()
  }
}

final class PairingInputTests: XCTestCase {
  func testFindsTheLinkInWhatWasPasted() {
    let link = "mediaviewer://pair#v1.AbC-12_x"
    XCTAssertEqual(PairingInput.code(in: link), link)
    XCTAssertEqual(PairingInput.code(in: "Pairing link: \(link)\n"), link)
    XCTAssertEqual(PairingInput.code(in: "<\(link)>"), link)
  }

  func testTheSampleLibrary() {
    XCTAssertEqual(PairingInput.code(in: " sample "), "SAMPLE")
    XCTAssertEqual(PairingInput.code(in: "mediaviewer://sample"), "mediaviewer://sample")
  }

  func testAnythingElseIsNoCode() {
    XCTAssertNil(PairingInput.code(in: ""))
    XCTAssertNil(PairingInput.code(in: "https://example.com/pair"))
  }
}
