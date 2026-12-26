// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// `Services.replacing`, which the sample library's changes (MobileLink's SampleChanges.wrap) use to
// lay themselves over the app's services. It used to build a new `Services` and copy each service
// by hand, and dropped the ones added later: Clear out (#865) and the lock PIN. Every service is
// checked here, so the next one added is too.
import MobileKit
import UIKit
import XCTest

final class ServicesTests: XCTestCase {
  private let connection = SwitchingConnection(.noLibrary)

  /// Only what `Services` must be given; every other service at its default.
  private func plain() -> Services { StubServices.make(connection: connection) }

  /// The same, with every other service set to a value of its own.
  private func everySet() -> Services {
    let p = plain()
    var s = Services(library: p.library, images: p.images, search: p.search, connection: p.connection, sync: p.sync,
                     clips: p.clips, saver: p.saver, backup: MarkedBackup())
      .replacing(library: p.library, images: p.images, changes: MarkedChanges())
    s.sensitive = MarkedSensitive()
    s.collections = MarkedCollections()
    s.lockPin = MarkedLockPin()
    s.clearOut = MarkedClearOut()
    return s.with(vpn: DemoVPN())
  }

  private func fields(_ s: Services) -> [String: Any] {
    var out: [String: Any] = [:]
    for child in Mirror(reflecting: s).children {
      guard let label = child.label else { continue }
      out[label] = child.value
    }
    return out
  }

  /// The value's type, unwrapping an optional; nil for an optional that is empty.
  private func kind(_ value: Any) -> String? {
    let m = Mirror(reflecting: value)
    if m.displayStyle == .optional {
      guard let inner = m.children.first?.value else { return nil }
      return kind(inner)
    }
    return String(reflecting: type(of: value))
  }

  private func object(_ value: Any) -> ObjectIdentifier? {
    let m = Mirror(reflecting: value)
    if m.displayStyle == .optional { return m.children.first.flatMap { object($0.value) } }
    return m.displayStyle == .class ? ObjectIdentifier(value as AnyObject) : nil
  }

  func testTheFixtureSetsEveryServiceAwayFromItsDefault() {
    // A service added to `Services` with a default stays at it here until everySet() sets it, and
    // this fails until then: the check below is only as good as this.
    let given: Set<String> = ["library", "images", "search", "connection", "sync", "clips", "saver"]
    let defaults = fields(plain()), set = fields(everySet())
    XCTAssertEqual(Set(defaults.keys), Set(set.keys))
    for (label, value) in set where !given.contains(label) {
      XCTAssertNotNil(kind(value), "\(label) is empty: set it in everySet()")
      XCTAssertNotEqual(kind(value), defaults[label].flatMap(kind), "\(label) is at its default: set it in everySet()")
    }
  }

  func testReplacingKeepsEveryOtherService() {
    let before = everySet()
    let after = before.replacing(library: OtherStore(), images: OtherImages(), changes: OtherChanges())
    let old = fields(before), new = fields(after)
    XCTAssertEqual(Set(old.keys), Set(new.keys))
    let replaced: Set<String> = ["library", "images", "changes"]
    for (label, value) in old {
      guard let now = new[label] else { continue }
      if replaced.contains(label) {
        XCTAssertNotEqual(kind(value), kind(now), "\(label) should be the new one")
        continue
      }
      XCTAssertEqual(kind(value), kind(now), "\(label) was dropped or replaced")
      if let a = object(value) { XCTAssertEqual(a, object(now), "\(label) is another instance") }
    }
    // The two that were lost before, by name.
    XCTAssertTrue(after.clearOut is MarkedClearOut)
    XCTAssertTrue(after.lockPin is MarkedLockPin)
  }
}

private struct MarkedChanges: FolderChanges {
  func canChange(in folder: Folder) async -> Bool { false }
  func changeableRoots() async -> [Folder] { [] }
  func folders(in folder: Folder) async throws -> [Folder] { [] }
  func makeFolder(named name: String, in folder: Folder) async throws -> Folder { throw ChangeFailure.unsupported }
  func add(_ file: OutgoingFile, to folder: Folder,
                  progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> String {
    throw ChangeFailure.unsupported
  }
  func move(_ entry: FolderEntry, from folder: Folder, to destination: Folder) async throws {
    throw ChangeFailure.unsupported
  }
  func rename(_ entry: FolderEntry, in folder: Folder, to name: String) async throws { throw ChangeFailure.unsupported }
  func delete(_ entry: FolderEntry, in folder: Folder) async throws { throw ChangeFailure.unsupported }
}
private struct OtherChanges: FolderChanges {
  func canChange(in folder: Folder) async -> Bool { false }
  func changeableRoots() async -> [Folder] { [] }
  func folders(in folder: Folder) async throws -> [Folder] { [] }
  func makeFolder(named name: String, in folder: Folder) async throws -> Folder { throw ChangeFailure.unsupported }
  func add(_ file: OutgoingFile, to folder: Folder,
                  progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> String {
    throw ChangeFailure.unsupported
  }
  func move(_ entry: FolderEntry, from folder: Folder, to destination: Folder) async throws {
    throw ChangeFailure.unsupported
  }
  func rename(_ entry: FolderEntry, in folder: Folder, to name: String) async throws { throw ChangeFailure.unsupported }
  func delete(_ entry: FolderEntry, in folder: Folder) async throws { throw ChangeFailure.unsupported }
}
private struct MarkedCollections: CollectionsService {
  func isAvailable() async -> Bool { false }
  func list() async throws -> CollectionsList { .empty }
  func contents(of id: String) async throws -> CollectionContents { throw CollectionFailure.unavailable }
  func create(named name: String, with items: [MediaItem]) async throws -> String { throw CollectionFailure.unavailable }
  func rename(_ id: String, to name: String) async throws { throw CollectionFailure.unavailable }
  func delete(_ id: String) async throws { throw CollectionFailure.unavailable }
  func restore(_ id: String) async throws { throw CollectionFailure.unavailable }
  func add(_ items: [MediaItem], to id: String) async throws { throw CollectionFailure.unavailable }
  func remove(entries: [String], from id: String) async throws { throw CollectionFailure.unavailable }
  func move(entry: String, before: String?, in id: String) async throws { throw CollectionFailure.unavailable }
  func setCover(_ entry: String?, of id: String) async throws { throw CollectionFailure.unavailable }
  func setPinned(_ pinned: Bool, _ id: String) async throws { throw CollectionFailure.unavailable }
  func order(_ id: String, before: String?) async throws { throw CollectionFailure.unavailable }
  func containing(_ item: MediaItem) async -> Set<String> { [] }
  func pending() async -> [CollectionSuggestion] { [] }
  func keep(_ suggestion: CollectionSuggestion) async throws -> String { throw CollectionFailure.unavailable }
  func dismiss(_ suggestion: CollectionSuggestion) async throws { throw CollectionFailure.unavailable }
}
private struct MarkedClearOut: ClearOutService {
  func requestPhotosAccess() async -> Bool { false }
  func find() async throws -> ClearOutFind { ClearOutFind(candidates: []) }
  func thumbnail(of candidate: ClearOutCandidate, side: CGFloat) async -> UIImage? { nil }
  func remember(kept: [ClearOutCandidate], piles: Set<ClearOutKeptPile>, reviewed: [ClearOutCandidate]) async {}
  func bin(_ candidates: [ClearOutCandidate]) async -> ClearOutBinned { ClearOutBinned() }
  func forgetKeeps() async {}
}
private struct MarkedBackup: BackupService {
  var current: BackupSnapshot { BackupSnapshot() }
  func updates() -> AsyncStream<BackupSnapshot> {
    AsyncStream { $0.yield(BackupSnapshot()); $0.finish() }
  }
  func folders() async throws -> [BackupFolder] { [] }
  func requestPhotosAccess() async -> Bool { false }
  func choose(folder: BackupFolder, layout: BackupLayout) async {}
  func subfolders(of folder: BackupFolder) async throws -> [BackupFolder] { [] }
  func makeFolder(named name: String, in folder: BackupFolder) async throws -> BackupFolder {
    throw BackupState.unreachable
  }
  func setAutomatic(_ on: Bool) {}
  func setAllowsSleep(_ on: Bool) {}
  func start(overMobileData: Bool) {}
  func stop() {}
  func notBackedUp() async -> [String] { [] }
  func thumbnail(ofPhoto id: String, side: CGFloat) async -> UIImage? { nil }
}
private struct MarkedLockPin: LockPinCheck {
  func check(pin: String, against verifier: String) async -> Bool? { nil }
}
private final class MarkedSensitive: SensitiveGate, @unchecked Sendable {
  func isBlurred(_ item: MediaItem) -> Bool { false }
  func reveal(_ item: MediaItem) {}
  func blurAgain() {}
  var revision: Int { 0 }
}
private struct OtherStore: LibraryStore {
  func list(in scope: LibraryScope) async throws -> any MediaList { ArrayMediaList([]) }
  func folders(under parent: Folder?) async throws -> [Folder] { [] }
  func people() async throws -> [Person] { [] }
  func details(for item: MediaItem) async throws -> MediaDetails { throw MediaFailure.synologyUnreachable }
  func preview(of folder: Folder, count: Int) async -> FolderPreview { .empty }
}
private struct OtherImages: ImageLadder {
  func cachedImage(for id: MediaID) -> UIImage? { nil }
  func thumbnail(for item: MediaItem) async -> UIImage? { nil }
  func ladder(for item: MediaItem, fittingPixels: CGSize) -> AsyncThrowingStream<LadderEvent, Error> { AsyncThrowingStream { $0.finish() } }
  func prefetch(_ items: [MediaItem], fittingPixels: CGSize) {}
}
