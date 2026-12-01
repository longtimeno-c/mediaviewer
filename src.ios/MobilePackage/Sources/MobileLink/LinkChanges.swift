// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Changing the files in the server's folders (MobileKit/FolderChanges.swift), over mv_files_add /
// _mkdir / _move / _delete: in file mode, and in a catalogue's folders, whose folders and items are
// found on the server first (mv_files_folder_place, mv_asset_place). Every call is on the link's
// queue, never the main thread.
import CMobileLink
import Foundation
import MobileKit
import MobileLinkSupport

public struct FileModeChanges: FolderChanges {
  let files: LinkFiles
  /// A catalogue's items and folders moved away or deleted here, left out of its listings.
  let gone: CatalogueGone

  public init(files: LinkFiles, gone: CatalogueGone = CatalogueGone()) {
    self.files = files
    self.gone = gone
  }

  private var connection: LinkConnection { files.connection }

  public func canChange(in folder: Folder) async -> Bool {
    guard !folder.offline, let path = try? await place(folder), let link = await connection.awaitLink() else { return false }
    return await onLinkQueue {
      var can: Int32 = 0
      guard mv_files_can_change(link.raw, &can) == 0, can == 1 else { return false }
      return Self.writableRoots(link).contains(path.root)
    }
  }

  public func changeableRoots() async -> [Folder] {
    guard let link = await connection.awaitLink(), let roots = try? await files.roots() else { return [] }
    let writable = await onLinkQueue { Self.writableRoots(link) }
    return roots.filter { !$0.offline && FilePath(id: $0.id).map { writable.contains($0.root) } == true }
  }

  public func folders(in folder: Folder) async throws -> [Folder] {
    guard let path = FilePath(id: folder.id) else { return [] }
    return try await files.list(path).folders
  }

  public func makeFolder(named name: String, in folder: Folder) async throws -> Folder {
    let path = try await place(folder).appending(name)
    let done = try await run { link, out in
      path.root.withCString { r in path.rel.withCString { mv_files_mkdir(link.raw, r, $0, out) } }
    }
    let made = FilePath(root: path.root, rel: done)
    return Folder(id: made.id, name: made.name, itemCount: -1, hasSubfolders: true)
  }

  public func add(_ file: OutgoingFile, to folder: Folder,
                  progress: @escaping @Sendable (Int64, Int64) -> Void) async throws -> String {
    let path = try await place(folder).appending(file.name)
    guard let link = await connection.awaitLink() else { throw ChangeFailure.unreachable }
    final class Progress { let report: @Sendable (Int64, Int64) -> Void; init(_ r: @escaping @Sendable (Int64, Int64) -> Void) { report = r } }
    let box = Progress(progress)
    let (status, out) = await withLinkCancel { cancel in
      await onLinkQueue { () -> (Int32, mv_change_result) in
        var out = mv_change_result()
        let status = path.root.withCString { r in
          path.rel.withCString { rel in
            file.url.path.withCString { local in
              mv_files_add(link.raw, r, rel, local, cancel.raw, { ctx, done, total in
                guard let ctx else { return }
                Unmanaged<Progress>.fromOpaque(ctx).takeUnretainedValue().report(Int64(done), Int64(total))
              }, Unmanaged.passUnretained(box).toOpaque(), &out)
            }
          }
        }
        return (status, out)
      }
    }
    withExtendedLifetime(box) {}
    if status == 11 { throw CancellationError() }  // MV_LINK_CANCELLED
    guard status == 0 else { throw Self.failure(status, out.why) }
    // A place too long to hand back is still a file that arrived, under the name it was sent as.
    let rel = Self.rel(out)
    return rel.isEmpty ? file.name : FilePath(root: path.root, rel: rel).name
  }

  public func move(_ entry: FolderEntry, from folder: Folder, to destination: Folder) async throws {
    let source = try await place(entry)
    let target = try await place(destination).appending(source.name)
    try await move(source, to: target)
    if !LinkFiles.isFileID(entry.id) { gone.insert(entry.id) }  // it left this catalogue folder
  }

  public func rename(_ entry: FolderEntry, in folder: Folder, to name: String) async throws {
    let source = try await place(entry)
    guard let parent = source.parent else { throw ChangeFailure.badName }
    let target = parent.appending(name)
    // Only the case changes: on a server volume that ignores case the new name is "taken" by the
    // file itself, so it goes by way of a name of its own, and back if the second step is refused.
    if name.lowercased() == source.name.lowercased() {
      let between = parent.appending(name + " (renaming)")
      try await move(source, to: between)
      do {
        try await move(between, to: target)
      } catch {
        try? await move(between, to: source)
        throw error
      }
      return
    }
    try await move(source, to: target)
  }

  public func delete(_ entry: FolderEntry, in folder: Folder) async throws {
    let source = try await place(entry)
    _ = try await run { link, out in
      source.root.withCString { r in source.rel.withCString { mv_files_delete(link.raw, r, $0, out) } }
    }
    if !LinkFiles.isFileID(entry.id) { gone.insert(entry.id) }
  }

  public func canDelete(_ item: MediaItem) async -> Bool {
    guard let path = try? await place(.item(item)), let link = await connection.awaitLink() else { return false }
    return await onLinkQueue {
      var can: Int32 = 0
      guard mv_files_can_change(link.raw, &can) == 0, can == 1 else { return false }
      return Self.writableRoots(link).contains(path.root)
    }
  }

  public func delete(_ item: MediaItem) async throws {
    let source = try await place(.item(item))
    _ = try await run { link, out in
      source.root.withCString { r in source.rel.withCString { mv_files_delete(link.raw, r, $0, out) } }
    }
    if !LinkFiles.isFileID(item.id.raw) { gone.insert(item.id.raw) }
  }

  private func move(_ source: FilePath, to target: FilePath) async throws {
    _ = try await run { link, out in
      source.root.withCString { r in
        source.rel.withCString { rel in
          target.root.withCString { tr in target.rel.withCString { mv_files_move(link.raw, r, rel, tr, $0, out) } }
        }
      }
    }
  }

  /// One blocking change on the link's queue: the `rel` it answers with, or its refusal.
  private func run(_ call: @escaping @Sendable (LinkHandle, UnsafeMutablePointer<mv_change_result>) -> Int32) async throws -> String {
    guard let link = await connection.awaitLink() else { throw ChangeFailure.unreachable }
    let (status, out) = await onLinkQueue { () -> (Int32, mv_change_result) in
      var out = mv_change_result()
      let status = call(link, &out)
      return (status, out)
    }
    guard status == 0 else { throw Self.failure(status, out.why) }
    return Self.rel(out)
  }

  /// A folder's place on the server: a live folder's is its id; a catalogue folder's is asked for.
  private func place(_ folder: Folder) async throws -> FilePath {
    if let path = FilePath(id: folder.id) { return path }
    guard !gone.contains(folder.id), let path = await files.place(ofCatalogueFolder: folder.id) else {
      throw ChangeFailure.notFound
    }
    return path
  }

  /// What a change acts on: a live entry's id is its place; a catalogue's folder or item is asked
  /// for (never a top folder, which is the server's shared folder itself).
  private func place(_ entry: FolderEntry) async throws -> FilePath {
    let found: FilePath?
    if let path = FilePath(id: entry.id) {
      found = path
    } else if gone.contains(entry.id) {
      found = nil
    } else {
      switch entry {
      case .folder(let f): found = await files.place(ofCatalogueFolder: f.id)
      case .item(let i):
        if i.id.catalogue != 0 { found = await files.place(ofCatalogueItem: i.id.raw) } else { found = nil }
      case .file: found = nil
      }
    }
    guard let found else { throw ChangeFailure.notFound }
    guard !found.rel.isEmpty else { throw ChangeFailure.unsupported }
    return found
  }

  private static func rel(_ out: mv_change_result) -> String {
    withUnsafeBytes(of: out.rel) { raw in
      String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
    }
  }

  private static func writableRoots(_ link: LinkHandle) -> Set<String> {
    final class Ids { var set: Set<String> = [] }
    let ids = Ids()
    let status = mv_files_writable_roots(link.raw, { ctx, id, writable in
      guard let ctx, let id, writable != 0 else { return }
      Unmanaged<Ids>.fromOpaque(ctx).takeUnretainedValue().set.insert(String(cString: id))
    }, Unmanaged.passUnretained(ids).toOpaque())
    return status == 0 ? ids.set : []
  }

  /// A status and mv_change_why as the screens' refusal.
  static func failure(_ status: Int32, _ why: Int32) -> ChangeFailure {
    switch why {
    case 1: return .unsupported
    case 2: return .notAllowed
    case 3: return .badName
    case 4: return .exists
    case 5: return .busy
    case 6: return .nameTooLong
    case 7, 8: return .full
    case 9: return .offline
    case 10: return .notFound
    case 11: return .damaged
    case 14: return .unreadable
    default:
      switch status {
      case 1: return .badName        // MV_LINK_INVALID: a path the link refuses before sending
      case 3: return .unreachable    // MV_LINK_UNREACHABLE
      case 9: return .notFound       // MV_LINK_NOT_FOUND
      case 22: return .unsupported   // MV_LINK_UNSUPPORTED
      default: return .failed
      }
    }
  }
}
