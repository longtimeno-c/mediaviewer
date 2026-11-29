// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/design/26 "Backup to a server": the plain values behind Settings -> Photos Library's
// "Folder on a server…" sheet, where the backup can go into a folder inside a server's
// shared folder (one for each person sharing the server, as the phone's backup does:
// docs/plans/mobile.md §10b "A folder each"). No bridge and no AppKit, so the test target
// compiles this file as it is (Tests/MediaViewerChromeTests/ServerFolderPick.swift is a
// symlink). Listing and making folders are the host's (mv_chrome_list_subdirectories,
// mv_chrome_make_folder); whether this Mac may write there is mv_chrome_write_problem's.
import Foundation

/// A server's folder: its key ("remote:…/") and its own name.
struct ServerFolder: Equatable, Hashable, Identifiable {
  let key: String
  let name: String
  var id: String { key }

  /// mv_chrome_list_subdirectories' "name\tkey" lines; a line without a key is left out.
  static func parse(listing: String) -> [ServerFolder] {
    listing.split(separator: "\n").compactMap { line in
      let f = line.split(separator: "\t", omittingEmptySubsequences: false)
      guard f.count >= 2, !f[1].isEmpty else { return nil }
      return ServerFolder(key: String(f[1]), name: String(f[0]))
    }
  }

  /// `typed` as a new folder's name, trimmed; nil when the server would refuse it (the core's
  /// driftwire::safe_relative for one part, as the phone's BackupFolder.folderName): empty,
  /// hidden (a leading "."), a path, a character Windows cannot keep, a trailing "." or space,
  /// a Windows device name, or longer than 255 bytes.
  static func folderName(_ typed: String) -> String? {
    let name = typed.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !name.isEmpty, name.utf8.count <= 255, !name.hasPrefix("."), !name.hasSuffix("."), !name.hasSuffix(" ") else {
      return nil
    }
    if name.contains(where: { "/\\:<>\"|?*".contains($0) }) { return nil }
    if name.unicodeScalars.contains(where: { $0.properties.generalCategory == .control || $0.properties.generalCategory == .format }) {
      return nil
    }
    var base = name.split(separator: ".", maxSplits: 1, omittingEmptySubsequences: false).first.map { $0.lowercased() } ?? ""
    while base.hasSuffix(" ") { base.removeLast() }
    if ["con", "prn", "aux", "nul", "conin$", "conout$"].contains(base) { return nil }
    if ["com", "lpt"].contains(String(base.prefix(3))), base.count == 4, let n = base.last,
       n.isASCII && n.isNumber || "¹²³".contains(n) {
      return nil
    }
    return name
  }
}

/// Where the sheet is: the shared folder it opened at, then each folder opened inside it.
/// Back never leaves the shared folder (a server's own list is the menu's).
struct ServerFolderTrail: Equatable {
  private(set) var folders: [ServerFolder]

  /// `root`'s name is the menu's ("Home › Photos").
  init(root: ServerFolder) { folders = [root] }

  var current: ServerFolder { folders[folders.count - 1] }
  var canGoBack: Bool { folders.count > 1 }
  /// "Home › Photos › Ana", as the destination is shown once chosen.
  var title: String { folders.map(\.name).joined(separator: " › ") }

  mutating func open(_ folder: ServerFolder) { folders.append(folder) }
  mutating func back() { if canGoBack { folders.removeLast() } }
}
