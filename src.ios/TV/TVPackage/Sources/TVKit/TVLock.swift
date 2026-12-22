// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The owner's "Phones must lock MediaViewer" on an Apple TV (docs/plans/apple-tv.md "Lock"). An
// Apple TV has no Face ID and no passcode, so the app keeps a PIN of its own, typed with the
// remote. It is chosen right after pairing with a library that requires it, before anything of the
// library shows; asked at launch and each time the app comes back to the screen; and kept in the
// Keychain, this device only, as a salted hash. Wrong PINs make the next try wait, longer each
// time, across launches. The PIN goes only with the library (Forget) or a new pairing: the owner's
// word can read "not required" for a moment (at launch, before the pairing is read), and that must
// never let anyone choose a new PIN. A kept PIN starts locked for the same reason. The server is
// not told: it never checks the lock, the device keeps the owner's word, as the phone does.
import CryptoKit
import Foundation
import Observation
import Security

/// What the Keychain keeps: the PIN's hash and how many wrong tries there have been.
public struct PinRecord: Codable, Equatable, Sendable {
  public var salt: Data
  public var hash: Data
  /// Wrong tries since the last right one.
  public var failures: Int
  /// No try is taken before this (seconds since 1970), after too many wrong ones.
  public var waitUntil: Double?

  public init(salt: Data, hash: Data, failures: Int = 0, waitUntil: Double? = nil) {
    self.salt = salt
    self.hash = hash
    self.failures = failures
    self.waitUntil = waitUntil
  }
}

/// Where the PIN is kept.
public protocol PinStore: Sendable {
  func load() -> PinRecord?
  @discardableResult func save(_ record: PinRecord) -> Bool
  func remove()
}

/// The Keychain, this device only: not in a backup, not on another Apple TV.
public struct KeychainPinStore: PinStore {
  private let service = "io.github.longtimeno-c.mediaviewer.tv.pin"
  private let account = "pin"

  public init() {}

  private var query: [String: Any] {
    [kSecClass as String: kSecClassGenericPassword, kSecAttrService as String: service,
     kSecAttrAccount as String: account]
  }

  public func load() -> PinRecord? {
    var q = query
    q[kSecReturnData as String] = true
    q[kSecMatchLimit as String] = kSecMatchLimitOne
    var out: CFTypeRef?
    guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess, let data = out as? Data else { return nil }
    return try? JSONDecoder().decode(PinRecord.self, from: data)
  }

  public func save(_ record: PinRecord) -> Bool {
    guard let data = try? JSONEncoder().encode(record) else { return false }
    let update = SecItemUpdate(query as CFDictionary, [kSecValueData as String: data] as CFDictionary)
    if update == errSecSuccess { return true }
    var add = query
    add[kSecValueData as String] = data
    add[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
    return SecItemAdd(add as CFDictionary, nil) == errSecSuccess
  }

  public func remove() { SecItemDelete(query as CFDictionary) }
}

/// In memory, for tests and previews.
public final class MemoryPinStore: PinStore, @unchecked Sendable {
  private let lock = NSLock()
  private var record: PinRecord?
  public init(_ record: PinRecord? = nil) { self.record = record }
  public func load() -> PinRecord? { lock.withLock { record } }
  public func save(_ record: PinRecord) -> Bool { lock.withLock { self.record = record }; return true }
  public func remove() { lock.withLock { record = nil } }
}

@MainActor
@Observable
public final class TVLock {
  /// The PIN's length: four digits, each a press or two of the remote.
  public static let digits = 4
  /// Wrong tries allowed before the first wait.
  public static let freeTries = 4

  /// The wait after the `failures`-th wrong try: none for the first four, then 1, 5 and 15 minutes,
  /// then an hour each time.
  public static func wait(afterFailures failures: Int) -> TimeInterval {
    switch failures {
    case ..<(freeTries + 1): return 0
    case freeTries + 1: return 60
    case freeTries + 2: return 5 * 60
    case freeTries + 3: return 15 * 60
    default: return 60 * 60
    }
  }

  public enum Outcome: Equatable, Sendable {
    case opened
    /// Wrong; `waitUntil` set when the next try must wait.
    case wrong(waitUntil: Date?)
    /// Not tried: the wait from earlier wrong tries is not over.
    case waiting(until: Date)
  }

  /// The library's owner requires the lock (its pairing, and each connect's caps).
  public private(set) var isRequired: Bool
  /// A PIN is kept on this TV.
  public private(set) var hasPin: Bool
  /// The app needs the PIN before it shows anything.
  public private(set) var isLocked: Bool
  /// Not in front: covered, though perhaps not locked yet.
  public private(set) var isHidden = false
  /// No try is taken before this.
  public private(set) var waitUntil: Date?

  /// The library is required to lock and no PIN is kept yet: one must be chosen before it shows.
  public var needsPin: Bool { isRequired && !hasPin }
  /// Everything is covered: a PIN to choose, the app locked, or not in front.
  public var covers: Bool { isRequired && (needsPin || isLocked || isHidden) }

  @ObservationIgnored private let store: PinStore
  @ObservationIgnored private let now: @Sendable () -> Date

  /// `required`: the owner's word as known at launch. It may come later (the pairing is read after
  /// the first snapshot), so a kept PIN starts locked whatever it says.
  public init(store: PinStore = KeychainPinStore(), required: Bool, now: @escaping @Sendable () -> Date = { Date() }) {
    self.store = store
    self.now = now
    let record = store.load()
    isRequired = required
    hasPin = record != nil
    isLocked = record != nil
    waitUntil = record?.waitUntil.map { Date(timeIntervalSince1970: $0) }
  }

  /// The owner's word, as each snapshot says it. Required with no PIN, one is chosen now; with one,
  /// the app covers whenever it is locked. Not required, nothing is covered, and the PIN stays:
  /// the word may be "required" again a moment later.
  public func setRequired(_ required: Bool) {
    isRequired = required
  }

  /// The library is gone: nothing left to lock.
  public func forget() {
    isRequired = false
    clear()
  }

  /// A new library was paired: whatever PIN was kept belonged to the one before it.
  public func pairedAnew(required: Bool) {
    clear()
    isRequired = required
  }

  private func clear() {
    store.remove()
    hasPin = false
    isLocked = false
    isHidden = false
    waitUntil = nil
  }

  /// Whether `pin` can be a PIN: exactly `digits` digits.
  public static func isWellFormed(_ pin: String) -> Bool {
    pin.count == digits && pin.allSatisfy { $0.isASCII && $0.isNumber }
  }

  /// Keeps `pin` (entered twice by then) and opens. False when it is not a PIN or not kept.
  @discardableResult
  public func choose(_ pin: String) -> Bool {
    guard Self.isWellFormed(pin) else { return false }
    var salt = Data(count: 16)
    let made = salt.withUnsafeMutableBytes { SecRandomCopyBytes(kSecRandomDefault, 16, $0.baseAddress!) }
    guard made == errSecSuccess else { return false }
    guard store.save(PinRecord(salt: salt, hash: Self.hash(pin, salt: salt))) else { return false }
    hasPin = true
    isLocked = false
    waitUntil = nil
    return true
  }

  /// Checks `pin`; right, the app opens.
  public func enter(_ pin: String) -> Outcome {
    guard var record = store.load() else {
      // Nothing kept (removed under us): a PIN must be chosen again.
      hasPin = false
      return .wrong(waitUntil: nil)
    }
    let t = now()
    if let until = record.waitUntil, until > t.timeIntervalSince1970 {
      waitUntil = Date(timeIntervalSince1970: until)
      return .waiting(until: Date(timeIntervalSince1970: until))
    }
    if Self.isWellFormed(pin), Self.hash(pin, salt: record.salt) == record.hash {
      record.failures = 0
      record.waitUntil = nil
      store.save(record)
      waitUntil = nil
      isLocked = false
      return .opened
    }
    record.failures += 1
    let wait = Self.wait(afterFailures: record.failures)
    record.waitUntil = wait > 0 ? t.timeIntervalSince1970 + wait : nil
    store.save(record)
    waitUntil = record.waitUntil.map { Date(timeIntervalSince1970: $0) }
    return .wrong(waitUntil: waitUntil)
  }

  /// The app left the screen: covered at once, and locked if a PIN is kept.
  public func leftScreen() {
    guard isRequired else { return }
    isHidden = true
    if hasPin { isLocked = true }
  }

  /// Not in front for a moment (the app switcher, a system panel): covered, not locked.
  public func becameInactive() {
    if isRequired { isHidden = true }
  }

  /// The app is in front again.
  public func cameBack() { isHidden = false }

  static func hash(_ pin: String, salt: Data) -> Data {
    Data(SHA256.hash(data: salt + Data(pin.utf8)))
  }
}
