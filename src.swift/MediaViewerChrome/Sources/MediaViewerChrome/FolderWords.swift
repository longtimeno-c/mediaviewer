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

/// docs/design/10 "Other files": the arrow keys on a Files row. The rows sit
/// under the photos (and, with Group on, under the last date group), outside
/// the grid the host steps with io::step_row, so a row owns its arrows: Up and
/// Down walk the rows, Up on the first row hands the keyboard back to the grid
/// (`backToGrid`), Down on the last stays, and Left / Right do nothing (they
/// would move the photo cursor out from under the row). Windows' OtherFilesKeys
/// (src.managed/Shared/FolderWords.cs) is the same rule.
enum OtherFilesKeys {
  static let backToGrid = -1

  static func step(_ row: Int, dir: Int, count: Int) -> Int {
    if count <= 0 { return backToGrid }
    let row = min(max(row, 0), count - 1)
    if dir < 0 { return row == 0 ? backToGrid : row - 1 }
    if dir > 0 { return min(row + 1, count - 1) }
    return row
  }
}
