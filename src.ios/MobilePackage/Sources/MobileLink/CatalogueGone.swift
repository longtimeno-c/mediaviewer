// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// For the app, which links MobileLink only: what this phone moved away or deleted from a
// catalogue's folders (MobileLinkSupport/CatalogueGone.swift, tested there).
import MobileLinkSupport

public typealias CatalogueGone = MobileLinkSupport.CatalogueGone

public extension MobileLinkSupport.CatalogueGone {
  /// Kept in the paired library's folder, which Forget removes.
  static func paired() -> CatalogueGone {
    CatalogueGone(file: LinkFolders.library.appendingPathComponent("catalogue-gone.json"))
  }
}
