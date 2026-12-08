// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// File mode's dates (docs/plans/phone-in-the-app.md §4). The server lists each file's mtime, which is
// when it was copied there: a phone's camera roll copied in one go would be all today's. So a file
// is dated by when it was taken (EXIF for a photo, the movie header for a clip) once that has been
// read, and the folder on screen is passed on again, re-sorted, as those dates come in. Pure.
import Foundation

public enum FileDates {
  /// When a listed file was taken, as far as is known: its own date once read, else its mtime.
  public static func capturedAt(_ facts: FileFacts?, mtime: Int64) -> Date {
    facts?.takenAt ?? Date(timeIntervalSince1970: TimeInterval(mtime))
  }

  /// The order every list the screens show is in: newest first, then by path.
  public static func newestFirst(_ a: (date: Date, path: String), _ b: (date: Date, path: String)) -> Bool {
    a.date != b.date ? a.date > b.date : a.path < b.path
  }
}

/// When to pass the folder on screen on again while its dates are read: once something has been
/// learnt, at most every `pace` seconds, and once more at the end. Thread-safe.
public final class RedatePace: @unchecked Sendable {
  private let pace: TimeInterval
  private let lock = NSLock()
  private var learnt = false
  private var passedAt = Date.distantPast

  public init(pace: TimeInterval) { self.pace = pace }

  /// A file's date is now not the one it was listed with.
  public func noteLearnt() { lock.withLock { learnt = true } }

  /// Whether to pass the folder on now; true at most once for what was learnt before it.
  /// `finished`: the reading is over, so whatever is left goes now.
  public func take(now: Date = Date(), finished: Bool = false) -> Bool {
    lock.withLock {
      guard learnt, finished || now.timeIntervalSince(passedAt) >= pace else { return false }
      learnt = false
      passedAt = now
      return true
    }
  }
}
