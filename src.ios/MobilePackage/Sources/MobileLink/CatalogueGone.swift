// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// What this phone moved away or deleted from a catalogue's folders (LinkChanges.swift). The catalogue
// is what the computer last published, so those items and folders would still be listed there
// until it publishes again: they are left out of its listings (LiveServices' ModeLibrary) until
// the next catalogue opens on the phone, which lists them as they are.
import Foundation

public final class CatalogueGone: @unchecked Sendable {
  private let lock = NSLock()
  private var ids: Set<String> = []

  public init() {}

  /// An item's MediaID.raw, or a folder's id.
  public func insert(_ id: String) { lock.withLock { _ = ids.insert(id) } }
  public func contains(_ id: String) -> Bool { lock.withLock { ids.contains(id) } }
  public var isEmpty: Bool { lock.withLock { ids.isEmpty } }
  /// A new catalogue is open: it lists what is there now.
  public func clear() { lock.withLock { ids.removeAll() } }
}
