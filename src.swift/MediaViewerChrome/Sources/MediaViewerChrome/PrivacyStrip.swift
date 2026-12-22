// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #604 "What this file reveals" (docs/design/06): the strip at the top of the
// Metadata pane's Summary. The findings are decided in the core
// (meta/privacy.h) and reach this view as a table through the bridge; Windows
// draws the same rows from the same table (IslandHost.Privacy.cs).
import MVChromeBridge
import SwiftUI

struct PrivacyFinding: Identifiable, Equatable {
  let id: Int  // meta::privacy_kind
  let title: String
  let value: String
  let source: String
  let removable: Bool
  let copyDrops: Bool
}

@MainActor
final class PrivacyStore: ObservableObject {
  static let shared = PrivacyStore()

  @Published private(set) var findings: [PrivacyFinding] = []
  @Published private(set) var copyBusy = false
  private var generation: UInt64 = .max

  private init() {
    ChromePulse.shared.add { [weak self] in
      self?.poll()
      return false
    }
  }

  private func poll() {
    guard mv_chrome_meta_pane_visible() else { return }
    let g = mv_chrome_meta_generation()
    guard g != generation else { return }
    generation = g
    copyBusy = mv_chrome_meta_privacy_copy_busy()
    let needed = Int(mv_chrome_meta_privacy(nil, 0))
    var text = ""
    if needed > 0 {
      var buf = [CChar](repeating: 0, count: needed + 1)
      _ = buf.withUnsafeMutableBufferPointer { mv_chrome_meta_privacy($0.baseAddress, Int32($0.count)) }
      text = String(cString: buf)
    }
    let parsed = text.split(separator: "\n").compactMap { line -> PrivacyFinding? in
      let f = line.split(separator: "\t", omittingEmptySubsequences: false)
      guard f.count >= 5, let kind = Int(f[0]) else { return nil }
      return PrivacyFinding(
        id: kind, title: String(f[1]), value: String(f[2]), source: String(f[3]),
        removable: f[4].contains("r"), copyDrops: f[4].contains("c"))
    }
    if parsed != findings { findings = parsed }
  }

  func remove(_ kind: Int) { mv_chrome_meta_privacy_remove(Int32(kind)) }
  func saveCopy() { mv_chrome_meta_privacy_copy() }
}

struct PrivacyStripView: View {
  @ObservedObject private var store = PrivacyStore.shared
  let labelWidth: CGFloat
  @State private var confirm: PrivacyFinding?

  var body: some View {
    if !store.findings.isEmpty {
      VStack(alignment: .leading, spacing: MVTheme.space(8)) {
        Text("What this file reveals")
          .font(MVTheme.font(14)).foregroundStyle(MVTheme.title)
          .accessibilityAddTraits(.isHeader)
        ForEach(store.findings) { f in row(f) }
        HStack(spacing: MVTheme.space(8)) {
          if !footnote.isEmpty {
            Text(footnote).font(MVTheme.font(12)).foregroundStyle(MVTheme.body)
              .fixedSize(horizontal: false, vertical: true)
          }
          Spacer(minLength: 0)
          if store.findings.contains(where: { $0.copyDrops }) {
            QuietButton(title: store.copyBusy ? "Saving…" : "Save a copy without these") { store.saveCopy() }
              .disabled(store.copyBusy)
              .help("Writes a new file beside this one without what it can leave out. This file is not changed.")
          }
        }
        Rectangle().fill(MVTheme.hairline).frame(height: 1).padding(.top, MVTheme.space(4))
      }
      .padding([.horizontal, .top], MVTheme.space(14))
      .alert(
        confirm.map { "Remove \($0.title.lowercased()) from this file?" } ?? "",
        isPresented: Binding(get: { confirm != nil }, set: { if !$0 { confirm = nil } }),
        presenting: confirm
      ) { f in
        Button("Remove", role: .destructive) { store.remove(f.id) }
        Button("Cancel", role: .cancel) {}
          .keyboardShortcut(.defaultAction)
      } message: { _ in
        Text(MetadataView.removeLocationMessage)
      }
    }
  }

  private var footnote: String {
    store.findings.contains(where: { !$0.removable && !$0.copyDrops })
      ? "Rows without a button stay in a copy too."
      : ""
  }

  private func row(_ f: PrivacyFinding) -> some View {
    HStack(alignment: .firstTextBaseline, spacing: MVTheme.space(10)) {
      Text(f.title).foregroundStyle(MVTheme.body).frame(width: labelWidth, alignment: .leading)
      Text(f.value)
        .foregroundStyle(MVTheme.title)
        .textSelection(.enabled)
        .lineLimit(3)
        .frame(maxWidth: .infinity, alignment: .leading)
        .help(f.source)
      if f.removable {
        QuietButton(title: "Remove") { confirm = f }
          .help("Remove it from this file. Revert all can bring it back until you quit.")
      } else if f.copyDrops {
        Text("copy only").font(MVTheme.font(12)).foregroundStyle(MVTheme.disabled)
          .help("Only a copy can leave this out: this file is never rewritten for it")
      }
    }
    .font(MVTheme.font(14))
    .accessibilityElement(children: .combine)
    .accessibilityLabel("\(f.title): \(f.value)")
  }
}
