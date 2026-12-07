// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// File mode's tag cache (docs/plans/phone-in-the-app.md §4): each file's search fields, kept by
// path, size and mtime (`FilePath.stamp`), so a folder seen before searches at once and reads no
// file again; a file changed in place has another stamp and is read afresh. In memory, and in one
// file in the library's caches (excluded from backup with the folder it is in). Thread-safe;
// `load` and `save` touch the disk, so never on the main thread.
import Foundation

/// What file search keeps of one file: its fields in the desktop's why-order, and the two the
/// viewer's details show. A clip has no fields; it keeps its length, learnt when its poster was
/// made (a cache from before lengths decodes with none). Both keep when the file was taken: a
/// listing's time is when it was copied, so a folder copied today would all be today's.
public struct FileFacts: Codable, Hashable, Sendable {
  public let fields: [String]
  public let camera: String
  public let lens: String
  /// A clip's length in seconds; nil for a photo, or a clip whose length is not known.
  public let seconds: Double?
  /// When it was taken (EXIF DateTimeOriginal, a clip's movie header); nil when it says none.
  public let takenAt: Date?
  /// The file has been looked at for `takenAt`. False in a cache from before dates were kept, so
  /// those files are read again once.
  public let dated: Bool

  public init(fields: [String], camera: String, lens: String, seconds: Double? = nil, takenAt: Date? = nil,
              dated: Bool = false) {
    self.fields = fields
    self.camera = camera
    self.lens = lens
    self.seconds = seconds
    self.takenAt = takenAt
    self.dated = dated
  }

  /// A clip's: its length, and nothing for search.
  public static func clip(seconds: Double) -> FileFacts { FileFacts(fields: [], camera: "", lens: "", seconds: seconds) }

  /// These facts with a clip's length; what else was known stays.
  public func with(seconds: Double) -> FileFacts {
    FileFacts(fields: fields, camera: camera, lens: lens, seconds: seconds, takenAt: takenAt, dated: dated)
  }

  /// These facts with when the file was taken (nil: it says none); what else was known stays.
  public func with(takenAt: Date?) -> FileFacts {
    FileFacts(fields: fields, camera: camera, lens: lens, seconds: seconds, takenAt: takenAt, dated: true)
  }

  private enum CodingKeys: String, CodingKey { case fields, camera, lens, seconds, takenAt, dated }

  public init(from decoder: Decoder) throws {
    let c = try decoder.container(keyedBy: CodingKeys.self)
    fields = try c.decode([String].self, forKey: .fields)
    camera = try c.decode(String.self, forKey: .camera)
    lens = try c.decode(String.self, forKey: .lens)
    seconds = try c.decodeIfPresent(Double.self, forKey: .seconds)
    takenAt = try c.decodeIfPresent(Date.self, forKey: .takenAt)
    dated = try c.decodeIfPresent(Bool.self, forKey: .dated) ?? false
  }
}

public final class FileFactCache: @unchecked Sendable {
  private let file: URL
  private let limit: Int
  private let lock = NSLock()
  private var fields: [String: FileFacts] = [:]
  private var loaded = false
  private var dirty = false
  /// Entries set since the file was last written, and when that was: the whole cache is encoded
  /// on each write, so a write waits until enough has changed (`saveIfDue`).
  private var changes = 0
  private var savedAt = Date.distantPast

  /// `limit`: entries kept; past it, the cache starts again rather than grow without end.
  public init(file: URL, limit: Int = 100_000) {
    self.file = file
    self.limit = limit
  }

  /// Reads the file once.
  public func load() {
    let already = lock.withLock { () -> Bool in
      defer { loaded = true }
      return loaded
    }
    guard !already else { return }
    guard let data = try? Data(contentsOf: file),
          let stored = try? JSONDecoder().decode([String: FileFacts].self, from: data) else { return }
    lock.withLock {
      // What was learnt before the file was read wins.
      fields.merge(stored) { mine, _ in mine }
    }
  }

  public func facts(for stamp: String) -> FileFacts? { lock.withLock { fields[stamp] } }

  public func set(_ value: FileFacts, for stamp: String) { update(stamp) { _ in value } }

  /// Changes one file's facts in one step (nil: none yet), so a clip's length and its date, learnt
  /// at once by different reads, both stay.
  public func update(_ stamp: String, _ change: (FileFacts?) -> FileFacts) {
    lock.withLock {
      if fields.count >= limit, fields[stamp] == nil { fields.removeAll(keepingCapacity: true) }
      fields[stamp] = change(fields[stamp])
      dirty = true
      changes += 1
    }
  }

  /// Writes the file only once `minChanges` entries have changed, or `minInterval` has passed
  /// since the last write with something changed: a folder pass does not encode the whole cache.
  public func saveIfDue(minChanges: Int = 500, minInterval: TimeInterval = 60, now: Date = Date(),
                        write: (() throws -> Void) throws -> Bool = { body in try body(); return true }) {
    let due = lock.withLock { dirty && (changes >= minChanges || now.timeIntervalSince(savedAt) >= minInterval) }
    if due { save(now: now, write: write) }
  }

  public var count: Int { lock.withLock { fields.count } }

  /// Writes the file when something changed. `write` runs the write (so the caller can refuse it
  /// for a library that has gone); false from it leaves the cache dirty.
  public func save(now: Date = Date(), write: (() throws -> Void) throws -> Bool = { body in try body(); return true }) {
    let snapshot: [String: FileFacts]? = lock.withLock {
      guard dirty else { return nil }
      dirty = false
      changes = 0
      savedAt = now
      return fields
    }
    guard let snapshot, let data = try? JSONEncoder().encode(snapshot) else { return }
    let file = self.file
    let written = (try? write {
      try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
      try data.write(to: file, options: [.atomic, .completeFileProtectionUntilFirstUserAuthentication])
    }) ?? false
    if !written { lock.withLock { dirty = true } }
  }

  /// Forget.
  public func removeAll() {
    lock.withLock {
      fields.removeAll()
      dirty = false
      changes = 0
    }
  }
}

