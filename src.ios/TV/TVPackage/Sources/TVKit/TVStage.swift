// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Which screen the Apple TV shows for a connection (docs/plans/apple-tv.md). The same rule as the
// iPhone's (MobileUI AppModel.stage(for:)): no library is Welcome; a library paired but never
// copied goes back to its first copy, unless its access has ended; anything else is the library.
import MobileKit

public enum TVStage: Hashable, Sendable {
  case welcome
  case firstCopy
  case library

  public static func stage(for s: ConnectionSnapshot) -> TVStage {
    if !s.hasLibrary { return .welcome }
    if s.catalogue == nil, !s.fileMode, s.synology != .accessEnded { return .firstCopy }
    return .library
  }
}
