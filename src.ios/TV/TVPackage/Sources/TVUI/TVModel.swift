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
  /// The owner's lock: the library's PIN, for a library that requires it.
  public let lock: TVLock
  public var slideshowSettings = SlideshowSettings.load() {
    didSet { slideshowSettings.save() }
  }
  /// Bumped when the library the screens list has changed under them (a new catalogue, another
  /// library paired): each screen lists again on it, keeping what it shows until the new list is
  /// here, so a catalogue arriving never closes a slideshow or a clip.
  public private(set) var libraryGeneration = 0

  public init(services: Services) {
    self.services = services
    let now = services.connection.current
    connection = now
    stage = TVStage.stage(for: now)
    lock = TVLock(required: now.hasLibrary && now.lockRequired, verifier: now.lockPin,
                  pins: PinGate(check: services.lockPin))
    lock.hint = now.isSample ? TVWords.samplePin : nil
    Task { await follow() }
  }

  private func follow() async {
    for await snapshot in services.connection.updates() {
      let changed = snapshot.catalogue != connection.catalogue || snapshot.libraryID != connection.libraryID
        || snapshot.fileMode != connection.fileMode
      connection = snapshot
      lock.setRequired(snapshot.hasLibrary && snapshot.lockRequired, pin: snapshot.lockPin)
      lock.hint = snapshot.isSample ? TVWords.samplePin : nil
      let next = stage.following(snapshot)
      let moved = next != stage
      if moved { stage = next }
      if changed || moved { libraryGeneration += 1 }
    }
  }

  /// Pairing finished: the library's first copy comes next (none for a folder-only library).
  func paired() {
    let now = services.connection.current
    lock.pairedAnew(required: now.hasLibrary && now.lockRequired, pin: now.lockPin)
    let next = TVStage.stage(for: now)
    stage = next == .welcome ? .firstCopy : next
    libraryGeneration += 1
  }

  /// The first copy is on the TV.
  func copied() {
    stage = .library
    libraryGeneration += 1
  }

  /// Try again on a notice: races the server's addresses, or keeps a link that is live.
  func retryConnection() async { await services.connection.retry() }

  public func forgetLibrary() {
    Task {
      await services.connection.forget()
      lock.forget()
      stage = .welcome
      libraryGeneration += 1
    }
  }
}
#endif
