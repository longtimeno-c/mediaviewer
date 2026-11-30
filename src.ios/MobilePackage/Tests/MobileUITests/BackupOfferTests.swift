// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md §11.1: after the first copy, setup offers backup, but only when this phone
// may back up and has no folder yet, and never waits on a server that does not answer.
import MobileKit
@testable import MobileUI
import UIKit
import XCTest

final class BackupOfferTests: XCTestCase {
  private let photos = BackupFolder(id: "a", label: "Phone backup", writable: true)
  private let family = BackupFolder(id: "b", label: "Family backup", writable: false)
  private let travel = BackupFolder(id: "c", label: "Travel backup", writable: true)

  func testOffersOnlyTheFoldersThisPhoneMayWriteTo() async {
    let service = StubBackup(folders: .list([photos, family, travel]))
    let offer = await AppModel.backupOffer(from: service)
    XCTAssertEqual(offer, [photos, travel])
  }

  func testNoOfferWhenBackupIsAlreadySetUp() async {
    let service = StubBackup(folders: .list([photos]), chosen: photos)
    let offer = await AppModel.backupOffer(from: service)
    XCTAssertEqual(offer, [])
    XCTAssertEqual(service.foldersAsked, 0)
  }

  /// A guest's phone (backup off) sees only folders it may not write to; an old service or an
  /// unreachable one throws. Neither is offered anything.
  func testNoOfferWhenNothingIsWritableOrTheServerSaysNo() async {
    let guest = await AppModel.backupOffer(from: StubBackup(folders: .list([family])))
    XCTAssertEqual(guest, [])
    let old = await AppModel.backupOffer(from: StubBackup(folders: .fails(.serviceTooOld)))
    XCTAssertEqual(old, [])
    let none = await AppModel.backupOffer(from: StubBackup(folders: .list([])))
    XCTAssertEqual(none, [])
  }

  /// The real folder list is a blocking call that ignores cancellation: setup moves on without it.
  func testAServerThatNeverAnswersOffersNothing() async {
    let offer = await AppModel.backupOffer(from: StubBackup(folders: .never), within: .milliseconds(20))
    XCTAssertEqual(offer, [])
  }

  func testTurningItOnChoosesYearAndMonthAndStarts() async {
    let service = StubBackup(folders: .list([photos]))
    await AppModel.turnOnBackup(service, to: travel)
    XCTAssertEqual(service.chosen, travel)
    XCTAssertEqual(service.chosenLayout, .yearMonth)
    XCTAssertEqual(service.started, 1)
    XCTAssertEqual(service.automatic, true)
  }

  /// The offer's "Back up when the app is open" switch is what the service gets, either way: a phone
  /// that had it off earlier is turned on, and one left off on the offer stays off.
  func testTurningItOnSetsTheWhileOpenSwitch() async {
    let wasOff = StubBackup(folders: .list([photos]))
    wasOff.setAutomatic(false)
    await AppModel.turnOnBackup(wasOff, to: photos)
    XCTAssertEqual(wasOff.automatic, true)
    let leftOff = StubBackup(folders: .list([photos]))
    await AppModel.turnOnBackup(leftOff, to: photos, automatic: false)
    XCTAssertEqual(leftOff.automatic, false)
    XCTAssertEqual(leftOff.started, 1)  // the first copy still starts: the person asked for it
  }

  /// A folder inside the backup folder (one person's, say) is a folder like any other: chosen as it is.
  func testTurningItOnIntoAFolderInside() async {
    let service = StubBackup(folders: .list([photos]))
    let anna = BackupFolder(id: "a/Anna", label: "Phone backup/Anna", writable: true)
    await AppModel.turnOnBackup(service, to: anna, layout: .year)
    XCTAssertEqual(service.chosen, anna)
    XCTAssertEqual(service.chosenLayout, .year)
    XCTAssertEqual(service.started, 1)
  }

  /// Refused Photos access keeps the folder (the Backup screen says how to allow it) but starts nothing.
  func testRefusedPhotosKeepsTheFolderAndStartsNothing() async {
    let service = StubBackup(folders: .list([photos]), photosAllowed: false)
    await AppModel.turnOnBackup(service, to: photos)
    XCTAssertEqual(service.chosen, photos)
    XCTAssertEqual(service.started, 0)
  }

  /// A pair link during the offer asks first, as over the library: the library is already on the phone.
  @MainActor
  func testAPairLinkDuringTheOfferAsksFirst() {
    XCTAssertEqual(AppModel.pairLinkAction(stage: .backupOffer([photos]), isScanning: false, hasLibrary: true), .confirm)
    XCTAssertTrue(AppModel.Stage.backupOffer([]).isBackupOffer)
    XCTAssertFalse(AppModel.Stage.main.isBackupOffer)
  }

  func testTheOfferSaysYourServer() {
    for line in [FailureCopy.backupOfferAbout, FailureCopy.backupOfferLater] {
      XCTAssertFalse(line.contains("Synology"), line)
      XCTAssertFalse(line.contains("NAS"), line)
    }
  }
}

private final class StubBackup: BackupService, @unchecked Sendable {
  enum Folders { case list([BackupFolder]), fails(BackupState), never }

  private let lock = NSLock()
  private let answer: Folders
  private let photosAllowed: Bool
  private var _chosen: BackupFolder?
  private var _layout: BackupLayout?
  private var _started = 0
  private var _asked = 0
  private var _automatic: Bool?

  init(folders: Folders, chosen: BackupFolder? = nil, photosAllowed: Bool = true) {
    answer = folders
    _chosen = chosen
    self.photosAllowed = photosAllowed
  }

  var chosen: BackupFolder? { lock.withLock { _chosen } }
  var chosenLayout: BackupLayout? { lock.withLock { _layout } }
  var started: Int { lock.withLock { _started } }
  var foldersAsked: Int { lock.withLock { _asked } }
  var automatic: Bool? { lock.withLock { _automatic } }

  var current: BackupSnapshot { BackupSnapshot(folder: chosen) }
  func updates() -> AsyncStream<BackupSnapshot> { AsyncStream { $0.yield(current); $0.finish() } }
  func folders() async throws -> [BackupFolder] {
    lock.withLock { _asked += 1 }
    switch answer {
    case .list(let list): return list
    case .fails(let state): throw state
    case .never:
      // Stands in for the blocking C call: it does not stop when cancelled.
      await withCheckedContinuation { (_: CheckedContinuation<Void, Never>) in }
      return []
    }
  }
  func subfolders(of folder: BackupFolder) async throws -> [BackupFolder] { [] }
  func makeFolder(named name: String, in folder: BackupFolder) async throws -> BackupFolder { folder }
  func requestPhotosAccess() async -> Bool { photosAllowed }
  func choose(folder: BackupFolder, layout: BackupLayout) async {
    lock.withLock { _chosen = folder; _layout = layout }
  }
  func setAutomatic(_ on: Bool) { lock.withLock { _automatic = on } }
  func setAllowsSleep(_ on: Bool) {}
  func start(overMobileData: Bool) { lock.withLock { _started += 1 } }
  func stop() {}
  func notBackedUp() async -> [String] { [] }
  func thumbnail(ofPhoto id: String, side: CGFloat) async -> UIImage? { nil }
}
