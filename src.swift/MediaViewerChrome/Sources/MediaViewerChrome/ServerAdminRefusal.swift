// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What to tell the owner when a paired server does not offer its admin to this Mac
// (docs/plans/remote-admin.md "Why a computer is refused"). Pure: the tests take this file too.

import Foundation

enum ServerAdminRefusal {
  /// The words for the server's reason (mv_chrome_remote_servers' fifth field): "not-computer",
  /// "limited", "guest", "older" (a server that gives none) or "" (not known).
  static func words(_ why: String, server: String, computer: String = "this Mac") -> String {
    switch why {
    case "not-computer":
      return "\(server) knows \(computer) as a phone, not a computer: it was paired before \(server) "
        + "kept a list of its computers (version 0.1.48). On \(server)'s own computer, open MediaViewer → "
        + "Phone access, find \(computer) under the devices and choose This is a computer (it asks for "
        + "your passphrase). Then choose Administer again here."
    case "limited":
      return "\(server) gave \(computer) access with an end date or to only some folders, and only a "
        + "computer with no limit may administer it. On \(server)'s own computer, open MediaViewer → "
        + "Phone access and give \(computer) No time limit and every folder."
    case "guest":
      return "\(computer) was paired with a guest code, which never administers a server. Pair it "
        + "again with an ordinary code from \(server)'s Phone access → Pair a device."
    default:
      return "\(server) can't be administered from \(computer). It may need the latest update "
        + "(0.1.53 or later says why), or it may be offline."
    }
  }

  /// The detail under a server in Settings → Servers.
  static func rowDetail(state: String, role: String, admin: String) -> String {
    let place: String
    switch state {
    case "online": place = "Online"
    case "unreachable": place = "Not answering"
    case "access_ended": place = "Access ended"
    case "wrong_service": place = "Not the paired server"
    case "too_old": place = "Needs an update"
    default: place = "Not asked yet"
    }
    let can: String
    switch role {
    case "admin": can = "Admin"
    case "change": can = "Can change files"
    case "view": can = "Can view files"
    default: can = ""
    }
    var parts = [place]
    if !can.isEmpty { parts.append(can) }
    switch admin {
    case "offered": parts.append("Can be administered from here")
    case "not-computer": parts.append("Known there as a phone")
    case "limited": parts.append("Limited access")
    case "guest": parts.append("Guest")
    default: break
    }
    return parts.joined(separator: " · ")
  }
}
