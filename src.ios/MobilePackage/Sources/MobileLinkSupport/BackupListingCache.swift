// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Phone backup's listing, kept between runs (docs/plans/mobile.md §10b): for each photo, its key
// and its originals as the core takes them, by Photos local id and the asset's modification date.
// Asking Photos for each asset's resources and iCloud id is what makes a listing of a big library
// slow, and a run starts each time the app is opened; with this, only new and changed photos are
// asked about. It is written during a long first listing too, so leaving the app part way keeps
// what was learnt. One file in the backup folder (excluded from iCloud backup). Thread-safe;
// `load` and `save` touch the disk, so never on the main thread.
import Foundation

public struct BackupListingEntry: Codable, Hashable, Sendable {
  /// The asset's modification date (seconds since 1970) when this was read.
  public let stamp: Double
  /// The ledger key: an iCloud id, or "local:<local id>" (asked again next time).
  public let key: String
  /// The originals as mv_backup_add_item takes them.
  public let resources: String

  public init(stamp: Double, key: String, resources: String) {
    self.stamp = stamp
    self.key = key
    self.resources = resources
  }
}

public final class BackupListingCache: @unchecked Sendable {
  private let file: URL
  private let lock = NSLock()
  private var entries: [String: BackupListingEntry] = [:]
  private var loaded = false
  private var dirty = false
  private var savedAt = Date.distantPast

  public init(file: URL) { self.file = file }

  /// Reads the file once.
  public func load() {
    let already = lock.withLock { () -> Bool in
      defer { loaded = true }
      return loaded
    }
    guard !already,
          let data = try? Data(contentsOf: file),
          let stored = try? JSONDecoder().decode([String: BackupListingEntry].self, from: data) else { return }
    lock.withLock { entries.merge(stored) { mine, _ in mine } }
  }

  /// The entry for `localID` when the asset has not changed since; nil for one with no date.
  public func entry(for localID: String, stamp: Double?) -> BackupListingEntry? {
    guard let stamp else { return nil }
    return lock.withLock {
      guard let e = entries[localID], e.stamp == stamp else { return nil }
      return e
    }
  }

  /// Local id -> key, for every photo seen: an iCloud id never changes, even when the asset does.
  public var keys: [String: String] { lock.withLock { entries.mapValues(\.key) } }

  public func set(_ entry: BackupListingEntry, for localID: String) {
    lock.withLock {
      if entries[localID] != entry {
        entries[localID] = entry
        dirty = true
      }
    }
  }

  /// After a whole listing: forgets the photos no longer in it.
  public func keepOnly(_ localIDs: Set<String>) {
    lock.withLock {
      let before = entries.count
      entries = entries.filter { localIDs.contains($0.key) }
      if entries.count != before { dirty = true }
    }
  }

  public var count: Int { lock.withLock { entries.count } }

  /// Writes when something changed and `minInterval` has passed since the last write: a long
  /// listing keeps its progress without encoding the whole cache after every batch.
  public func saveIfDue(minInterval: TimeInterval = 15, now: Date = Date()) {
    let due = lock.withLock { dirty && now.timeIntervalSince(savedAt) >= minInterval }
    if due { save(now: now) }
  }

  /// Writes the file when something changed.
  public func save(now: Date = Date()) {
    let snapshot: [String: BackupListingEntry]? = lock.withLock {
      guard dirty else { return nil }
      dirty = false
      savedAt = now
      return entries
    }
    guard let snapshot, let data = try? JSONEncoder().encode(snapshot) else { return }
    do {
      try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
      try data.write(to: file, options: [.atomic, .completeFileProtectionUntilFirstUserAuthentication])
    } catch {
      lock.withLock { dirty = true }
    }
  }

  /// Forget, and the file with it.
  public func removeAll() {
    lock.withLock {
      entries.removeAll()
      dirty = false
    }
    try? FileManager.default.removeItem(at: file)
  }
}
