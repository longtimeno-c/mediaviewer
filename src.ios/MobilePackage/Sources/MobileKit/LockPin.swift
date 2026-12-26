// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md §12: the library's lock PIN. The owner chooses six digits on the host with
// "Phones must lock MediaViewer"; the desktop stretches them (Argon2id, wire/lock_pin.h) and the
// service hands devices only that verifier, in the caps. A phone that cannot use Face ID, and an
// Apple TV, open the library with the PIN: what is typed is checked here, against the verifier,
// and nothing else is kept. Wrong tries are counted on the device, in the Keychain, so a relaunch
// does not reset them: four are free, then each waits 1, 5 and 15 minutes, then an hour.
import Foundation
import Observation
import Security

/// Checks a typed PIN against the library's verifier (the core's Argon2id).
public protocol LockPinCheck: Sendable {
  /// Whether `pin` opens `verifier`; nil when the verifier is not one this device can use. Slow
  /// (about half a second): never on the main actor.
  func check(pin: String, against verifier: String) async -> Bool?
}

/// No PIN can be checked: previews, and a build without the core.
public struct NoLockPin: LockPinCheck {
  public init() {}
  public func check(pin: String, against verifier: String) async -> Bool? { nil }
}

/// Wrong tries since the last right one, and the wait they earned.
public struct PinTries: Codable, Equatable, Sendable {
  public var failures: Int
  /// No try is taken before this (seconds since 1970).
  public var waitUntil: Double?

  public init(failures: Int = 0, waitUntil: Double? = nil) {
    self.failures = failures
    self.waitUntil = waitUntil
  }
}

/// Where the tries are kept.
public protocol PinTriesStore: Sendable {
  func load() -> PinTries
  func save(_ tries: PinTries)
  func remove()
}

/// The Keychain, this device only: deleting the app's data or a backup brings no fresh tries.
public struct KeychainPinTries: PinTriesStore {
  private let service = "io.github.longtimeno-c.mediaviewer.lockpin"
  private let account = "tries"

  public init() {}

  private var query: [String: Any] {
    [kSecClass as String: kSecClassGenericPassword, kSecAttrService as String: service,
     kSecAttrAccount as String: account]
  }

  public func load() -> PinTries {
    var q = query
    q[kSecReturnData as String] = true
    q[kSecMatchLimit as String] = kSecMatchLimitOne
    var out: CFTypeRef?
    guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess, let data = out as? Data,
          let tries = try? JSONDecoder().decode(PinTries.self, from: data) else { return PinTries() }
    return tries
  }

  public func save(_ tries: PinTries) {
    guard let data = try? JSONEncoder().encode(tries) else { return }
    if SecItemUpdate(query as CFDictionary, [kSecValueData as String: data] as CFDictionary) == errSecSuccess { return }
    var add = query
    add[kSecValueData as String] = data
    add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
    SecItemAdd(add as CFDictionary, nil)
  }

  public func remove() { SecItemDelete(query as CFDictionary) }
}

/// In memory, for tests and previews.
public final class MemoryPinTries: PinTriesStore, @unchecked Sendable {
  private let lock = NSLock()
  private var tries: PinTries
  public init(_ tries: PinTries = PinTries()) { self.tries = tries }
  public func load() -> PinTries { lock.withLock { tries } }
  public func save(_ tries: PinTries) { lock.withLock { self.tries = tries } }
  public func remove() { lock.withLock { tries = PinTries() } }
}

/// Takes a typed PIN to the verifier, counting wrong tries. Phone and Apple TV alike.
@MainActor
@Observable
public final class PinGate {
  /// The PIN's length, as the host asks for it.
  public static let digits = 6
  /// Wrong tries allowed before the first wait.
  public static let freeTries = 4

  /// The wait after the `failures`-th wrong try: none for the first four, then 1, 5 and 15
  /// minutes, then an hour each time.
  public static func wait(afterFailures failures: Int) -> TimeInterval {
    switch failures {
    case ..<(freeTries + 1): return 0
    case freeTries + 1: return 60
    case freeTries + 2: return 5 * 60
    case freeTries + 3: return 15 * 60
    default: return 60 * 60
    }
  }

  /// Exactly `digits` ASCII digits.
  public static func isWellFormed(_ pin: String) -> Bool {
    pin.count == digits && pin.allSatisfy { $0.isASCII && $0.isNumber }
  }

  public enum Outcome: Equatable, Sendable {
    case opened
    /// Wrong; `waitUntil` set when the next try must wait.
    case wrong(waitUntil: Date?)
    /// Not tried: the wait from earlier wrong tries is not over.
    case waiting(until: Date)
    /// The verifier is not one this device can use (a newer host's): nothing was counted.
    case unusable
  }

  /// No try is taken before this.
  public private(set) var waitUntil: Date?
  /// A PIN is being checked (about half a second).
  public private(set) var isChecking = false

  @ObservationIgnored private let checker: LockPinCheck
  @ObservationIgnored private let store: PinTriesStore
  @ObservationIgnored private let now: @Sendable () -> Date

  public init(check: LockPinCheck, store: PinTriesStore = KeychainPinTries(),
              now: @escaping @Sendable () -> Date = { Date() }) {
    checker = check
    self.store = store
    self.now = now
    waitUntil = store.load().waitUntil.map { Date(timeIntervalSince1970: $0) }
  }

  /// Checks `pin` against `verifier`, unless an earlier wrong try's wait is not over.
  public func enter(_ pin: String, verifier: String) async -> Outcome {
    var tries = store.load()
    if let until = tries.waitUntil, until > now().timeIntervalSince1970 {
      waitUntil = Date(timeIntervalSince1970: until)
      return .waiting(until: Date(timeIntervalSince1970: until))
    }
    guard !isChecking else { return .wrong(waitUntil: waitUntil) }
    isChecking = true
    // A PIN that is not six digits is wrong without the cost.
    let right: Bool? = Self.isWellFormed(pin) ? await checker.check(pin: pin, against: verifier) : false
    isChecking = false
    guard let right else { return .unusable }
    if right {
      store.save(PinTries())
      waitUntil = nil
      return .opened
    }
    tries.failures += 1
    let wait = Self.wait(afterFailures: tries.failures)
    tries.waitUntil = wait > 0 ? now().timeIntervalSince1970 + wait : nil
    store.save(tries)
    waitUntil = tries.waitUntil.map { Date(timeIntervalSince1970: $0) }
    return .wrong(waitUntil: waitUntil)
  }

  /// The library is gone (Forget): its tries with it.
  public func forget() {
    store.remove()
    waitUntil = nil
  }
}
