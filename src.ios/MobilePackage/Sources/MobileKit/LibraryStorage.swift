// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Where the library's copy is kept. An iPhone keeps it in Application Support. An Apple TV gives an
// app no lasting files of its own: only Caches may be written, and the system may clear that while
// the app is not running (docs/plans/apple-tv.md "Storage"), so launch there checks the copy is
// still whole and, when it is not, has it copied again.
import Foundation

public enum LibraryStorage {
  /// The folder the library, its albums and its catalogue live under. Cheap: no disk.
  public static var root: URL {
    #if os(tvOS)
    return FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
    #else
    return FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
    #endif
  }

  /// Whether the system may delete the copy between launches.
  public static var mayBeCleared: Bool {
    #if os(tvOS)
    return true
    #else
    return false
    #endif
  }

  private struct Installed: Decodable { let dir: String }
  private struct Manifest: Decodable {
    struct File: Decodable { let name: String }
    struct Model: Decodable { let path: String }
    let files: [File]
    let model_files: [Model]?
  }

  /// Whether the generation `installed.json` names is all still here. When part of it has gone, the
  /// rest of that generation is removed too: the core takes a generation folder that exists for a
  /// whole one (src/mobile/sync.cpp check_catalogue) and would never copy it again. `installed.json`
  /// itself stays, since it remembers the newest catalogue ever accepted.
  public static func keepOnlyWholeCopy(in library: URL) -> Bool {
    guard let data = try? Data(contentsOf: library.appendingPathComponent("installed.json")),
          let installed = try? JSONDecoder().decode(Installed.self, from: data),
          !installed.dir.isEmpty, installed.dir != ".", installed.dir != "..", !installed.dir.contains("/") else { return false }
    let generation = library.appendingPathComponent("gen", isDirectory: true)
      .appendingPathComponent(installed.dir, isDirectory: true)
    let here = { (url: URL) in FileManager.default.fileExists(atPath: url.path) }
    if let text = try? Data(contentsOf: generation.appendingPathComponent("manifest.json")),
       let manifest = try? JSONDecoder().decode(Manifest.self, from: text),
       manifest.files.allSatisfy({ here(generation.appendingPathComponent($0.name)) }),
       (manifest.model_files ?? []).allSatisfy({ here(library.appendingPathComponent($0.path)) }) {
      return true
    }
    try? FileManager.default.removeItem(at: generation)
    // The search engine's work folder for it holds links to the same files.
    try? FileManager.default.removeItem(at: library.appendingPathComponent("engine").appendingPathComponent(installed.dir))
    return false
  }
}
