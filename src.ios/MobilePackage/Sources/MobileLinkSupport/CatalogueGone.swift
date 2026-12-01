// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What this phone moved away or deleted from a catalogue's folders (LinkChanges.swift). The catalogue
// is what the computer last published, so those items and folders would still be listed there
// until it publishes again: they are left out of its listings (LiveServices' ModeLibrary) until a
// catalogue that knows of the change opens on the phone.
//
// Kept on disk in the library's folder (Forget removes it), so a relaunch does not bring a deleted
// photo back (owner, 2026-12-01: deleted items came back after relaunching). A catalogue built
// soon after a change may not know of it yet: the computer sees a change made on the server on
// its next look at the folders (up to a quarter of an hour on a network share). So each entry
// stays until a catalogue built `settleAfter` after it opens, or `keptAtMost` passes.
import Foundation

public final class CatalogueGone: @unchecked Sendable {
  /// A catalogue built this long after a change knows of it.
  public static let settleAfter: TimeInterval = 30 * 60
  /// An entry no catalogue settled (a computer that stopped publishing) is let go after this long.
  public static let keptAtMost: TimeInterval = 24 * 60 * 60

  private let lock = NSLock()
  /// MediaID.raw or folder id → when this phone changed it.
  private var ids: [String: Date] = [:]
  private let file: URL?
  private let now: @Sendable () -> Date

  /// `file`: where the entries are kept between launches; nil keeps them in memory only.
  public init(file: URL? = nil, now: @escaping @Sendable () -> Date = { Date() }) {
    self.file = file
    self.now = now
    if let file, let data = try? Data(contentsOf: file),
       let stored = try? JSONDecoder().decode([String: Double].self, from: data) {
      let oldest = now().addingTimeInterval(-Self.keptAtMost)
      ids = stored.mapValues { Date(timeIntervalSince1970: $0) }.filter { $0.value > oldest }
    }
  }

  /// An item's MediaID.raw, or a folder's id.
  public func insert(_ id: String) {
    lock.withLock {
      ids[id] = now()
      save()
    }
  }

  public func contains(_ id: String) -> Bool { lock.withLock { ids[id] != nil } }
  public var isEmpty: Bool { lock.withLock { ids.isEmpty } }

  /// Another library, or none: nothing of the last one's is hidden.
  public func clear() {
    lock.withLock {
      ids.removeAll()
      save()
    }
  }

  /// A new catalogue is open, built at `builtAt`: what it knows of is no longer hidden here.
  public func settle(catalogueBuiltAt builtAt: Date) {
    lock.withLock {
      let oldest = now().addingTimeInterval(-Self.keptAtMost)
      let before = ids.count
      ids = ids.filter { $0.value > oldest && builtAt < $0.value.addingTimeInterval(Self.settleAfter) }
      if ids.count != before { save() }
    }
  }

  /// Under the lock.
  private func save() {
    guard let file else { return }
    if ids.isEmpty {
      try? FileManager.default.removeItem(at: file)
      return
    }
    guard let data = try? JSONEncoder().encode(ids.mapValues(\.timeIntervalSince1970)) else { return }
    try? FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
    try? data.write(to: file, options: .atomic)
  }
}
