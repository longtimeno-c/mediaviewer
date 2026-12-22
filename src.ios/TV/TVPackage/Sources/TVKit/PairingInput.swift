// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// A pairing link given to the Apple TV (docs/plans/apple-tv.md "Pairing"). Nobody types one with a
// remote: it is pasted from an iPhone through the Continuity Keyboard, which tvOS offers on the
// phone for any text field the TV shows. A paste brings what was copied around it too (a line
// break, "Pairing link:", a mail's quoting), so this finds the link in the text and nothing else.
import Foundation

public enum PairingInput {
  /// The code to give `ConnectionService.identify`: the first `mediaviewer://pair…` or
  /// `mediaviewer://sample…` link in the text, whole, or the sample library's code typed as
  /// itself. nil when the text holds neither.
  public static func code(in text: String) -> String? {
    let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
    if ["SAMPLE", "GUEST", "LOCKED"].contains(trimmed.uppercased()) { return trimmed.uppercased() }
    let lower = trimmed.lowercased()
    for prefix in ["mediaviewer://pair", "mediaviewer://sample"] {
      guard let range = lower.range(of: prefix) else { continue }
      let start = trimmed.index(trimmed.startIndex, offsetBy: lower.distance(from: lower.startIndex, to: range.lowerBound))
      // A link ends at the first space, line break or quoting character after it.
      let end = trimmed[start...].firstIndex { $0.isWhitespace || "<>\"'“”‘’«»".contains($0) } ?? trimmed.endIndex
      // Nor is the punctuation of a sentence around it part of it.
      var link = trimmed[start..<end]
      while let last = link.last, ".,;:!?)]}”’»".contains(last) { link.removeLast() }
      return String(link)
    }
    return nil
  }
}
