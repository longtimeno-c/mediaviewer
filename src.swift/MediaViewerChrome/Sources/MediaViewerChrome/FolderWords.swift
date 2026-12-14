// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/design/10 folder tiles and "Other files": the words under a tile and
// over the Files section. Pure, so the package's tests compile it through a
// symlink; Windows says the same (src.managed/Shared/FolderWords.cs).
import Foundation

enum FolderWords {
  static func status(loaded: Bool, searchStopped: Bool, media: Int, subfolders: Int,
                     photosInside: Bool, otherFiles: Bool) -> String {
    if !loaded { return "" }
    if searchStopped { return "Search stopped" }
    if media > 0 {
      let items = media == 1 ? "1 item" : "\(media) items"
      if subfolders == 0 { return items }
      let folders = subfolders == 1 ? "1 folder" : "\(subfolders) folders"
      return "\(items), \(folders)"
    }
    if photosInside { return "Photos inside" }
    // Files the viewer does not show (an installer, a PDF) make the folder
    // anything but empty.
    if otherFiles { return "No photos" }
    if subfolders > 0 { return "Folders only" }
    return "Empty"
  }

  static func filesHeader(_ count: Int) -> String { "Files  \(count)" }
}
