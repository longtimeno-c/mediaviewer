// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A folder listed live from the server (file mode) is listed with each file's copy time, since that
// is all the server lists; as the files' capture dates are read it is passed on again, and the page
// on screen takes the new order and months, its folders and other files left as they were.
import MobileKit
import Observation
@testable import MobileUI
import XCTest

private let copiedAt = Date(timeIntervalSince1970: 1_796_600_000)  // the evening they were copied
private let june = Date(timeIntervalSince1970: 1_781_000_000)
private let october = Date(timeIntervalSince1970: 1_792_000_000)

private func clip(_ name: String, _ date: Date) -> MediaItem {
  MediaItem(id: MediaID("file:r/2026/\(name)"), kind: .clip, capturedAt: date, pixelWidth: 0, pixelHeight: 0,
            duration: nil, fileName: name)
}

private let year = Folder(id: "file:r/2026", name: "2026", itemCount: -1, hasSubfolders: true)
private let sub = Folder(id: "file:r/2026/Trip", name: "Trip", itemCount: -1, hasSubfolders: true)
private let listed = [clip("a.mov", copiedAt), clip("b.mov", copiedAt.addingTimeInterval(-60)),
                      clip("c.mov", copiedAt.addingTimeInterval(-120))]
/// b was taken in June, c in October; a says no date, so it keeps its copy time.
private let redated = [clip("a.mov", copiedAt), clip("c.mov", october), clip("b.mov", june)]

private struct LiveStore: LibraryStore {
  let updates: AsyncStream<RedatedList>

  func list(in scope: LibraryScope) async throws -> any MediaList {
    guard case .folder(year) = scope else { return ArrayMediaList([]) }
    return ArrayMediaList(listed)
  }

  func folders(under parent: Folder?) async throws -> [Folder] { parent == year ? [sub] : [year] }
  func people() async throws -> [Person] { [] }
  func details(for item: MediaItem) async throws -> MediaDetails { throw MediaFailure.originalGone }
  func preview(of folder: Folder, count: Int) async -> FolderPreview { .empty }
  func redated() -> AsyncStream<RedatedList> { updates }
}

@MainActor
final class RedatedFolderTests: XCTestCase {
  private func order(_ page: FolderPage) -> [String] { page.entries.indices.map { page.entries[$0].item.fileName } }

  func testTheFolderOnScreenTakesTheNewOrderAndMonths() async throws {
    let library = LibraryModel(store: LiveStore(updates: AsyncStream { $0.finish() }))
    library.enter(year)
    let page = try XCTUnwrap(library.stack.last)
    await page.loading?.value
    XCTAssertEqual(order(page), ["a.mov", "b.mov", "c.mov"])
    XCTAssertEqual(page.sections.count, 1, "all in the month they were copied")

    await library.apply(RedatedList(folderID: year.id, list: ArrayMediaList(redated)))
    XCTAssertEqual(order(page), ["a.mov", "c.mov", "b.mov"])
    XCTAssertEqual(page.sections.count, 3, "the copy's month, October and June")
    XCTAssertEqual(page.entries[2].item.capturedAt, june, "the viewer opens it with its own date")
    XCTAssertEqual(page.subfolders, [sub], "its folders stay")

    // Gone back to and opened again: from what it held, in the new order.
    library.stack.removeLast()
    library.enter(year)
    let again = try XCTUnwrap(library.stack.last)
    XCTAssertEqual(order(again), ["a.mov", "c.mov", "b.mov"])
  }

  func testAnotherFoldersDatesChangeNothingHere() async throws {
    let library = LibraryModel(store: LiveStore(updates: AsyncStream { $0.finish() }))
    library.enter(year)
    let page = try XCTUnwrap(library.stack.last)
    await page.loading?.value
    await library.apply(RedatedList(folderID: sub.id, list: ArrayMediaList(redated)))
    XCTAssertEqual(order(page), ["a.mov", "b.mov", "c.mov"])
  }

  func testTheStoresUpdatesReachThePage() async throws {
    let (updates, send) = AsyncStream<RedatedList>.makeStream()
    let library = LibraryModel(store: LiveStore(updates: updates))
    library.enter(year)
    let page = try XCTUnwrap(library.stack.last)
    await page.loading?.value
    let resorted = expectation(description: "re-sorted")
    withObservationTracking { _ = page.sections } onChange: { resorted.fulfill() }
    send.yield(RedatedList(folderID: year.id, list: ArrayMediaList(redated)))
    await fulfillment(of: [resorted], timeout: 5)
    // The page's apply runs whole on the main actor, so it is done by the time this resumes there.
    XCTAssertEqual(order(page), ["a.mov", "c.mov", "b.mov"])
    XCTAssertEqual(page.sections.count, 3)
  }
}
