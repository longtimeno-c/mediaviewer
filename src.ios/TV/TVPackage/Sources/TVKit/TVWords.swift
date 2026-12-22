// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What the Apple TV says about its connection, a copy that failed and a guest's access. The
// iPhone's sentences (MobileUI Copy.swift), for a device with no camera to scan a new code with.
import Foundation
import MobileKit

/// The line above the library when the server has something to say. One at a time; a connection
/// that works says nothing.
public struct TVNotice: Hashable, Sendable {
  public let message: String
  /// Asking again can help; otherwise it takes a new code or an update on the computer.
  public let canRetry: Bool
  /// Shown only once it has lasted a moment: every launch starts unconnected.
  public let waits: Bool

  public static func notice(for s: ConnectionSnapshot) -> TVNotice? {
    guard s.hasLibrary else { return nil }
    switch s.synology {
    case .reachable:
      return nil
    case .unreachable:
      return TVNotice(message: s.isSample
        ? "Can't reach the sample library. Check this Apple TV is online."
        : "Can't reach your server. Check it is on, and that this Apple TV is online.", canRetry: true, waits: true)
    case .reachableOnlyOnItsOwnNetwork:
      return TVNotice(message: "Your server can't be reached from the internet. Use this Apple TV on the same network as it.",
                      canRetry: true, waits: true)
    case .serviceTooOld:
      return TVNotice(message: "The MediaViewer service on your server needs updating.", canRetry: true, waits: false)
    case .publisherChanged where s.isSample:
      return TVNotice(message: "The sample library didn't pass its signature check. Try again later.", canRetry: true, waits: false)
    case .publisherChanged:
      return TVNotice(message: "This library was published from a different computer. To keep using it, forget it in Settings, then connect with a new code from that computer.",
                      canRetry: false, waits: false)
    case .deviceRevoked:
      return TVNotice(message: "This Apple TV was removed from your library on your computer. To use it again, forget the library in Settings, then connect with a new code.",
                      canRetry: false, waits: false)
    case .accessEnded:
      let name = s.libraryName.isEmpty ? "this library" : "“\(s.libraryName)”"
      return TVNotice(message: "Your access to \(name) has ended. Ask its owner to extend it, then try again.", canRetry: true, waits: false)
    }
  }
}

public enum TVWords {
  public static func line(for failure: CopyFailure, sample: Bool) -> String {
    switch failure {
    case .synologyUnreachable:
      return sample
        ? "The sample library didn't download. Check this Apple TV is online, then try again."
        : "Your library didn't copy. Check your server is on and reachable, then try again."
    case .notEnoughSpace(let bytes):
      return "There isn't enough space on this Apple TV. The library needs \(ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file))."
    case .catalogueRejected:
      return sample ? "What arrived isn't the signed sample library." : "What arrived doesn't match what your computer published."
    case .accessEnded:
      return "Your access to this library has ended, so it isn't copied. Ask its owner to extend it."
    }
  }

  public static func line(for failure: PairingFailure, sample: Bool) -> String {
    switch failure {
    case .codeExpired: return "That code has run out. Make a new one on your computer."
    case .codeNotReadable: return "That isn't a MediaViewer pairing link. Copy the whole link your computer shows."
    case .synologyUnreachable:
      return sample
        ? "Can't reach the sample library. Check this Apple TV is online, then try again."
        : "Your server didn't answer. Check this Apple TV is on the same network as it, then try again."
    case .serviceTooOld: return "Your server's MediaViewer service is too old for this app. Update it, then try again."
    case .catalogueRejected:
      return sample
        ? "The sample library didn't pass its signature check, so it wasn't opened. Try again later."
        : "The library wasn't signed by the key in the code, so it wasn't opened."
    }
  }

  /// The owner's "Phones must lock MediaViewer", said before pairing: an Apple TV opens the library
  /// with its PIN.
  public static let lockAtPairing =
    "This library's owner requires every device to lock MediaViewer. On this Apple TV you'll enter the library's 6-digit PIN each time you open MediaViewer: ask its owner for it."
  /// The same, from an owner who set no PIN: an Apple TV has nothing to open it with.
  public static let lockRequired =
    "This library's owner requires every device to lock MediaViewer, and hasn't set the library's PIN, which an Apple TV needs. Ask them to choose one in MediaViewer on their computer (Phone access, Require Face ID or a PIN), then scan the code again."
  /// Under the pad for the sample library (code LOCKED): its PIN is no secret.
  public static let samplePin = "The sample library's PIN is 123456."
  /// A paired library that needs its PIN and has none on this Apple TV yet.
  public static let lockNoPin =
    "This library's owner requires a PIN to open it on Apple TV. MediaViewer gets it from your server when it connects; if the owner hasn't chosen one yet, ask them to, in MediaViewer on their computer."

  /// "Guest access for 24 hours, from when you connect."
  public static func guestAccess(for seconds: TimeInterval) -> String {
    let s = Int(seconds.rounded())
    let (n, unit) = s >= 86_400 && s % 86_400 == 0 ? (s / 86_400, "day")
      : s >= 3_600 && s % 3_600 == 0 ? (s / 3_600, "hour") : (max(1, s / 60), "minute")
    return "Guest access for \(n) \(unit)\(n == 1 ? "" : "s"), from when you connect."
  }
}
