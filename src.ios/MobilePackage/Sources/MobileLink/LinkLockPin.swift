// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The library's lock PIN checked by the core (mv_lock_pin_check, wire/lock_pin.h): Argon2id, about
// half a second, so off the link's queue and the main actor alike.
import CMobileLink
import MobileKit

public struct CoreLockPinCheck: LockPinCheck {
  public init() {}

  public func check(pin: String, against verifier: String) async -> Bool? {
    await Task.detached(priority: .userInitiated) { () -> Bool? in
      let r = verifier.withCString { v in pin.withCString { mv_lock_pin_check(v, $0) } }
      return r < 0 ? nil : r == 1
    }.value
  }
}
