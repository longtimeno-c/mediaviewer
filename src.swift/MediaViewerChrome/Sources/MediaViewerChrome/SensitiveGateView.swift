// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 sensitive content: the viewer asks before it shows. When the item on
// screen is blurred (Settings -> Local search -> Sensitive content, off by
// default), this covers the canvas with the item's blurred tile and a Show
// bar; Show (or Return) shows it until the app quits. Arrowing on passes it
// by, and nothing here names or counts what is hidden. A clip that started
// playing under the cover is paused. main_mac.mm pins the hosting view to the
// canvas, under the filmstrip and the transport; it is hidden (and takes no
// clicks) whenever there is nothing to ask.
//
// The twin of the Windows cover (IslandHost.SensitiveGate.cs).
import AppKit
import MVChromeBridge
import SwiftUI

@MainActor
final class SensitiveGateStore: ObservableObject {
  static let shared = SensitiveGateStore()

  @Published private(set) var index = -1
  weak var host: NSView?

  private init() {
    ChromePulse.shared.add { [weak self] in
      self?.poll()
      return false
    }
  }

  private func poll() {
    let store = FolderStore.shared
    let i = store.currentIndex
    let covered = i >= 0 && !mv_chrome_gallery_visible() && store.isBlurred(at: i)
    let next = covered ? i : -1
    if next != index {
      index = next
      host?.isHidden = next < 0
    }
    // Every pulse, not only when the cover moves: a clip that starts after it went up stops too.
    if covered, store.isClip(at: i) { pauseIfPlaying() }
  }

  private func pauseIfPlaying() {
    var position: Int64 = 0, duration: Int64 = 0
    var playing = false
    if mv_chrome_video_status(&position, &duration, &playing, nil, nil, nil), playing { mv_chrome_video_toggle() }
  }

  func show() {
    guard index >= 0 else { return }
    mv_chrome_item_reveal(Int32(index), true)
  }
}

struct SensitiveGateView: View {
  @ObservedObject private var gate = SensitiveGateStore.shared

  var body: some View {
    ZStack {
      Rectangle().fill(.black)
      if gate.index >= 0 {
        SensitiveGateImage(slot: FolderStore.shared.slot(at: gate.index))
        VStack {
          Spacer()
          HStack(spacing: 12) {
            Image(systemName: "eye.slash.fill")
            Text("This picture may be sensitive.")
              .font(MVTheme.font(13))
            Button("Show") { gate.show() }
              .keyboardShortcut(.defaultAction)
          }
          .padding(.horizontal, 16)
          .padding(.vertical, 10)
          .background(.regularMaterial, in: Capsule())
          .padding(.bottom, 140)  // above the filmstrip and the transport
        }
      }
    }
    .accessibilityElement(children: .contain)
    .accessibilityLabel("Hidden picture")
  }
}

private struct SensitiveGateImage: View {
  @ObservedObject var slot: ThumbSlot

  var body: some View {
    if let image = slot.image {
      Image(decorative: image, scale: 1)
        .resizable()
        .aspectRatio(contentMode: .fit)
        .padding(24)
    }
  }
}
