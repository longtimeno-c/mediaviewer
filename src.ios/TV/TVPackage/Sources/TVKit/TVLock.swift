// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The owner's "Phones must lock MediaViewer" on an Apple TV (docs/plans/apple-tv.md "Lock"). An
// Apple TV has no Face ID and no passcode, so it opens such a library with the library's own PIN:
// six digits the owner chose on the host, typed with the remote. The TV gets only the PIN's
// verifier, in the service's caps (kept with the pairing, so it holds offline too), and checks
// what is typed against it (MobileKit PinGate, which also counts wrong tries across launches).
// The PIN is asked at launch and each time the app comes back to the screen. A library whose
// owner set no PIN stays covered, with a line that says so, until the owner sets one.
import Foundation
import MobileKit
import Observation

@MainActor
@Observable
public final class TVLock {
  /// The library's owner requires the lock (its pairing, and each connect's caps).
  public private(set) var isRequired: Bool
  /// The library's PIN as its verifier; nil when the owner set none (or it has not come yet).
  public private(set) var verifier: String?
  /// The app needs the PIN before it shows anything. True from launch: the owner's word may come a
  /// moment after the first snapshot, and the library must not show in between.
  public private(set) var isLocked = true
  /// Not in front: covered, though perhaps not locked yet.
  public private(set) var isHidden = false
  /// A line under the pad that says the PIN: the sample library's, which is no secret.
  public var hint: String?
  /// Typed PINs and their wrong tries.
  public let pins: PinGate

  /// Required, and no PIN to open it with: covered until the owner sets one.
  public var needsOwnerPin: Bool { isRequired && verifier == nil }
  /// Everything is covered: no PIN yet, the app locked, or not in front.
  public var covers: Bool { isRequired && (verifier == nil || isLocked || isHidden) }

  public init(required: Bool, verifier: String?, pins: PinGate) {
    isRequired = required
    self.verifier = required ? verifier : nil
    self.pins = pins
  }

  /// The owner's word and the PIN's verifier, as each snapshot says them. A new PIN takes effect
  /// the next time the app locks.
  public func setRequired(_ required: Bool, pin: String?) {
    isRequired = required
    verifier = required ? pin : nil
  }

  /// The library is gone: nothing left to lock, and its wrong tries go with it.
  public func forget() {
    isRequired = false
    verifier = nil
    isLocked = true
    isHidden = false
    pins.forget()
  }

  /// A new library was paired: locked until its PIN, with no wrong tries from the one before.
  public func pairedAnew(required: Bool, pin: String?) {
    pins.forget()
    isLocked = true
    isHidden = false
    setRequired(required, pin: pin)
  }

  /// Checks `pin`; right, the app opens.
  public func enter(_ pin: String) async -> PinGate.Outcome {
    guard let verifier else { return .unusable }
    let outcome = await pins.enter(pin, verifier: verifier)
    if outcome == .opened { isLocked = false }
    return outcome
  }

  /// The app left the screen: covered at once, and locked.
  public func leftScreen() {
    isLocked = true
    if isRequired { isHidden = true }
  }

  /// Not in front for a moment (the app switcher, a system panel): covered, not locked.
  public func becameInactive() {
    if isRequired { isHidden = true }
  }

  /// The app is in front again.
  public func cameBack() { isHidden = false }
}
