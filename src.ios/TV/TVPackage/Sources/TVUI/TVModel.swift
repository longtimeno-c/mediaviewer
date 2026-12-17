// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The Apple TV's one model of what is on screen (docs/plans/apple-tv.md): the connection, which
// screen it calls for, and the slideshow settings. The library itself is read by each screen from
// the services, as it is shown.
import Foundation
import MobileKit
import Observation
import TVKit

#if os(tvOS)  // the TV's own screens; the package also builds for iOS, for TVKit's tests

@MainActor
@Observable
public final class TVModel {
  public let services: Services
  public private(set) var connection: ConnectionSnapshot
  public private(set) var stage: TVStage
  public var slideshowSettings = SlideshowSettings.load() {
    didSet { slideshowSettings.save() }
  }
  /// Bumped when the library the screens list has changed under them (a new catalogue, another
  /// library paired): each screen reloads on it.
  public private(set) var libraryGeneration = 0

  public init(services: Services) {
    self.services = services
    let now = services.connection.current
    connection = now
    stage = TVStage.stage(for: now)
    Task { await follow() }
  }

  private func follow() async {
    for await snapshot in services.connection.updates() {
      let changed = snapshot.catalogue != connection.catalogue || snapshot.libraryID != connection.libraryID
        || snapshot.fileMode != connection.fileMode
      connection = snapshot
      // A copy that ends moves on by itself (`copied`); anything else follows the connection.
      if stage != .firstCopy || TVStage.stage(for: snapshot) == .welcome { stage = TVStage.stage(for: snapshot) }
      if changed { libraryGeneration += 1 }
    }
  }

  /// Pairing finished: the library's first copy comes next (none for a folder-only library).
  func paired() {
    stage = TVStage.stage(for: services.connection.current) == .library ? .library : .firstCopy
    libraryGeneration += 1
  }

  /// The first copy is on the TV.
  func copied() {
    stage = .library
    libraryGeneration += 1
  }

  public func forgetLibrary() {
    Task {
      await services.connection.forget()
      stage = .welcome
      libraryGeneration += 1
    }
  }
}
#endif
