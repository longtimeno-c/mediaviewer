// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The slideshow (docs/plans/apple-tv.md): a folder, the whole library or a person's pictures, in
// order or shuffled, one picture every few seconds with a gentle cross-fade, the screen kept awake
// while it runs. This file decides what comes next and when; TVUI's SlideshowScreen draws it.
import Foundation
import MobileKit

/// The order a slideshow walks its pictures in: positions into the list it was started from.
/// Shuffled, it is a fixed shuffle (from `seed`), so going back shows the picture that was there.
/// The picture it was started on comes first either way. It loops at the end.
public struct SlideshowOrder: Equatable, Sendable {
  /// Indexes into the source list, in showing order. Never empty unless the source had no photos.
  public let indices: [Int]

  /// `candidates`: the source list's indexes that can be shown (its photos), in list order.
  public init(candidates: [Int], startingAt start: Int? = nil, shuffle: Bool, seed: UInt64) {
    var order = candidates
    if shuffle {
      var rng = SplitMix64(seed: seed)
      // Fisher-Yates with a generator of our own, so a seed gives the same order on every OS.
      if order.count > 1 {
        for i in stride(from: order.count - 1, to: 0, by: -1) {
          let j = Int(rng.next() % UInt64(i + 1))
          order.swapAt(i, j)
        }
      }
      if let start, let at = order.firstIndex(of: start) { order.swapAt(0, at) }
    } else if let start, let at = order.firstIndex(of: start) {
      // In order, from the picture chosen, round to the ones before it.
      order = Array(order[at...] + order[..<at])
    }
    indices = order
  }

  /// The photos of a list, the clips left out: a slideshow is of pictures (a clip plays on its own).
  /// `leaveOut` drops more: pictures the desktop blurs (#833) are not put on a big screen unasked.
  /// A list is read on the main thread (MediaList), so a long one is read in pieces, letting the
  /// screen draw in between. Cut short when the task is cancelled.
  @MainActor
  public static func photoCandidates(of list: any MediaList,
                                     leaveOut: (MediaItem) -> Bool = { _ in false }) async -> [Int] {
    var out: [Int] = []
    out.reserveCapacity(list.count)
    for i in 0..<list.count {
      if i > 0, i % 1_000 == 0 {
        await Task.yield()
        if Task.isCancelled { break }
      }
      let item = list.item(at: i)
      if item.kind == .photo, !leaveOut(item) { out.append(i) }
    }
    return out
  }

  public var isEmpty: Bool { indices.isEmpty }
  public var count: Int { indices.count }

  public func position(after p: Int) -> Int { indices.isEmpty ? 0 : (p + 1) % indices.count }
  public func position(before p: Int) -> Int { indices.isEmpty ? 0 : (p - 1 + indices.count) % indices.count }
}

/// SplitMix64 (Steele, Lea and Flood 2014): a small, well-mixed generator with a 64-bit seed.
struct SplitMix64 {
  private var state: UInt64
  init(seed: UInt64) { state = seed }
  mutating func next() -> UInt64 {
    state &+= 0x9E37_79B9_7F4A_7C15
    var z = state
    z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
    z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
    return z ^ (z >> 31)
  }
}

/// What the person chose for slideshows, kept across launches.
public struct SlideshowSettings: Equatable, Sendable {
  /// The choices offered, in seconds per picture.
  public static let intervals: [TimeInterval] = [3, 5, 8, 15, 30]
  public static let defaultInterval: TimeInterval = 5
  /// The cross-fade between two pictures: gentle, and well inside the shortest interval.
  public static let crossFade: TimeInterval = 1.2

  public var interval: TimeInterval
  public var shuffle: Bool

  public init(interval: TimeInterval = SlideshowSettings.defaultInterval, shuffle: Bool = false) {
    self.interval = Self.intervals.contains(interval) ? interval : Self.defaultInterval
    self.shuffle = shuffle
  }

  private static let intervalKey = "tv.slideshow.interval"
  private static let shuffleKey = "tv.slideshow.shuffle"

  public static func load(from defaults: UserDefaults = .standard) -> SlideshowSettings {
    let stored = defaults.double(forKey: intervalKey)
    return SlideshowSettings(interval: stored == 0 ? defaultInterval : stored, shuffle: defaults.bool(forKey: shuffleKey))
  }

  public func save(to defaults: UserDefaults = .standard) {
    defaults.set(interval, forKey: Self.intervalKey)
    defaults.set(shuffle, forKey: Self.shuffleKey)
  }

  /// The next interval in the list, round to the first: what one press of the setting does.
  public func withNextInterval() -> SlideshowSettings {
    let at = Self.intervals.firstIndex(of: interval) ?? 0
    return SlideshowSettings(interval: Self.intervals[(at + 1) % Self.intervals.count], shuffle: shuffle)
  }
}

/// A running slideshow: where it is, whether it is paused, and the timer that moves it on. The
/// screen is kept awake from `start` until `stop`, paused or not: a paused slideshow is still on
/// screen, and the person is watching it.
@MainActor
@Observable
public final class SlideshowRunner {
  public let order: SlideshowOrder
  public let settings: SlideshowSettings
  /// The position in `order` on screen now.
  public private(set) var position = 0
  public private(set) var isPaused = false
  public private(set) var isRunning = false
  /// The list indexes whose pictures are decoded, or known not to come. With `waitsForPictures`,
  /// the timer holds a picture a while longer rather than move on to one still on its way.
  public var ready: Set<Int> = []
  /// How long the timer holds for the next picture before it moves on without it.
  public static let longestHold: TimeInterval = 20
  static let holdStep: TimeInterval = 0.25

  private let waitsForPictures: Bool
  private let keepAwake: @MainActor (Bool) -> Void
  private let sleep: @Sendable (TimeInterval) async throws -> Void
  private var timer: Task<Void, Never>?

  /// `keepAwake(true)` when it starts, `keepAwake(false)` when it stops (on tvOS, the idle timer).
  /// `sleep` waits one interval, and throws when cancelled; a test passes its own.
  public init(order: SlideshowOrder, settings: SlideshowSettings, waitsForPictures: Bool = false,
              keepAwake: @escaping @MainActor (Bool) -> Void,
              sleep: @escaping @Sendable (TimeInterval) async throws -> Void = { try await Task.sleep(for: .seconds($0)) }) {
    self.order = order
    self.settings = settings
    self.waitsForPictures = waitsForPictures
    self.keepAwake = keepAwake
    self.sleep = sleep
  }

  /// The list index on screen now; nil when there is nothing to show.
  public var currentIndex: Int? { order.isEmpty ? nil : order.indices[position] }
  /// The list index shown next, to fetch ahead of time.
  public var nextIndex: Int? { order.isEmpty ? nil : order.indices[order.position(after: position)] }

  public func start() {
    guard !isRunning, !order.isEmpty else { return }
    isRunning = true
    keepAwake(true)
    restartTimer()
  }

  public func stop() {
    guard isRunning else { return }
    isRunning = false
    timer?.cancel()
    timer = nil
    keepAwake(false)
  }

  public func togglePause() {
    guard isRunning else { return }
    isPaused.toggle()
    restartTimer()
  }

  /// The person moved on: the next picture now, and a whole interval before the one after.
  public func next() {
    guard !order.isEmpty else { return }
    position = order.position(after: position)
    restartTimer()
  }

  public func previous() {
    guard !order.isEmpty else { return }
    position = order.position(before: position)
    restartTimer()
  }

  /// One interval has passed.
  func timerFired() {
    guard isRunning, !isPaused else { return }
    position = order.position(after: position)
  }

  private var mustHold: Bool {
    guard waitsForPictures, let nextIndex else { return false }
    return !ready.contains(nextIndex)
  }

  private func restartTimer() {
    timer?.cancel()
    guard isRunning, !isPaused else { timer = nil; return }
    let interval = settings.interval
    let sleep = self.sleep
    timer = Task { [weak self] in
      while !Task.isCancelled {
        do {
          try await sleep(interval)
          var held: TimeInterval = 0
          while held < Self.longestHold, self?.mustHold == true {
            try await sleep(Self.holdStep)
            held += Self.holdStep
          }
        } catch { return }
        guard !Task.isCancelled else { return }
        self?.timerFired()
      }
    }
  }
}
