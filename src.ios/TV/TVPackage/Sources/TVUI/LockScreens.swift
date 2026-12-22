// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The owner's lock on the TV (TVKit's TVLock, docs/plans/apple-tv.md "Lock"): a window of its own
// above the app's, so it covers a clip or a slideshow as well as the library. In it, a number pad
// the Siri Remote moves through: choose a PIN (twice), or type it to open. Forget is there for a
// PIN that is forgotten.
import SwiftUI
import TVKit
import UIKit

#if os(tvOS)

/// Shows the lock window while TVLock covers the app.
struct TVLockCover: View {
  @Bindable var model: TVModel

  var body: some View {
    LockWindowHost(model: model, shown: model.lock.covers)
      .frame(width: 0, height: 0)
  }
}

private struct LockWindowHost: UIViewRepresentable {
  let model: TVModel
  let shown: Bool

  final class Coordinator {
    var window: UIWindow?
  }

  func makeCoordinator() -> Coordinator { Coordinator() }
  func makeUIView(context: Context) -> UIView { UIView() }

  func updateUIView(_ view: UIView, context: Context) {
    let coordinator = context.coordinator
    let model = model
    let shown = shown
    // The view has its window (and scene) only once it is in the hierarchy.
    DispatchQueue.main.async {
      guard let main = view.window, let scene = main.windowScene else { return }
      if shown {
        let window = coordinator.window ?? {
          let window = UIWindow(windowScene: scene)
          window.windowLevel = .alert
          let host = UIHostingController(rootView: LockScreen(model: model))
          host.view.backgroundColor = .black
          host.view.accessibilityViewIsModal = true  // the library behind is not read out
          window.rootViewController = host
          coordinator.window = window
          return window
        }()
        guard window.isHidden else { return }
        window.makeKeyAndVisible()
        UIAccessibility.post(notification: .screenChanged, argument: window.rootViewController?.view)
      } else if let window = coordinator.window, !window.isHidden {
        window.isHidden = true
        main.makeKey()
        UIAccessibility.post(notification: .screenChanged, argument: nil)
      }
    }
  }
}

struct LockScreen: View {
  @Bindable var model: TVModel

  private enum Step: Equatable {
    case choose
    case confirm(String)
    case unlock
  }

  @State private var typed = ""
  @State private var choosing: Step = .choose
  @State private var line: String?
  @State private var confirmingForget = false
  /// Ticks while a wait runs, so the line counts down.
  @State private var tick = Date()

  private var lock: TVLock { model.lock }
  private var step: Step { lock.needsPin ? choosing : .unlock }
  private var waiting: Bool { (lock.waitUntil ?? .distantPast) > tick }

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      // Only the cover while the app is not in front, or before it is locked: nothing to press.
      if lock.needsPin || lock.isLocked {
        VStack(spacing: 36) {
          Image(systemName: "lock.fill").font(.system(size: 64)).foregroundStyle(.secondary)
            .accessibilityHidden(true)
          Text(title).font(.title2.weight(.semibold)).accessibilityAddTraits(.isHeader)
          Text(detail).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 1100)
          dots
          Text(waiting ? waitLine : (line ?? " "))
            .foregroundStyle(.secondary)
            .accessibilityIdentifier("tv.lock.line")
          PinPad(enabled: !waiting, press: press, delete: { if !typed.isEmpty { typed.removeLast() } })
          Button("Forget this library") { confirmingForget = true }
            .accessibilityIdentifier("tv.lock.forget")
        }
        .confirmationDialog("Forget this library?", isPresented: $confirmingForget, titleVisibility: .visible) {
          Button("Forget", role: .destructive) { model.forgetLibrary() }
        } message: {
          Text("Everything MediaViewer keeps on this Apple TV is removed, its PIN too. Nothing on your server changes. You'll need a new code to connect again.")
        }
      }
    }
    .task(id: lock.waitUntil) {
      // Counts the wait down a second at a time, then lets the pad take presses again.
      while let until = lock.waitUntil, until > Date(), !Task.isCancelled {
        tick = Date()
        try? await Task.sleep(for: .seconds(1))
      }
      tick = Date()
    }
    .onChange(of: lock.isLocked) { _, locked in if locked { typed = ""; line = nil } }
  }

  private var title: String {
    switch step {
    case .choose: return "Choose a PIN for this Apple TV"
    case .confirm: return "Enter the PIN again"
    case .unlock: return "MediaViewer is locked"
    }
  }

  private var detail: String {
    switch step {
    case .choose, .confirm:
      return "The owner of this library requires MediaViewer to be locked. Choose \(TVLock.digits) digits: they're asked each time you open MediaViewer."
    case .unlock:
      return "Enter your PIN."
    }
  }

  private var waitLine: String {
    let left = max(0, Int(((lock.waitUntil ?? tick).timeIntervalSince(tick)).rounded(.up)))
    let text = left >= 60 ? "\((left + 59) / 60) minute\((left + 59) / 60 == 1 ? "" : "s")" : "\(left) second\(left == 1 ? "" : "s")"
    return "Too many wrong PINs. Try again in \(text)."
  }

  private var dots: some View {
    HStack(spacing: 28) {
      ForEach(0..<TVLock.digits, id: \.self) { i in
        Circle()
          .strokeBorder(.white.opacity(0.7), lineWidth: 3)
          .background(Circle().fill(i < typed.count ? .white : .clear))
          .frame(width: 34, height: 34)
      }
    }
    .accessibilityElement()
    .accessibilityLabel("\(typed.count) of \(TVLock.digits) digits")
    .accessibilityIdentifier("tv.lock.dots")
  }

  private func press(_ digit: Character) {
    guard typed.count < TVLock.digits, !waiting else { return }
    typed.append(digit)
    guard typed.count == TVLock.digits else { return }
    let pin = typed
    typed = ""
    switch step {
    case .choose:
      choosing = .confirm(pin)
      line = nil
    case .confirm(let first):
      if pin == first, lock.choose(pin) {
        choosing = .choose
        line = nil
      } else {
        choosing = .choose
        line = pin == first ? "The PIN couldn't be kept. Try again." : "The PINs didn't match. Choose one again."
      }
    case .unlock:
      switch lock.enter(pin) {
      case .opened: line = nil
      case .wrong(let until): line = until == nil ? "Wrong PIN." : nil
      case .waiting: line = nil
      }
      tick = Date()
    }
  }
}

/// Digits laid out as a phone's keypad, which the remote's focus moves through.
private struct PinPad: View {
  let enabled: Bool
  let press: (Character) -> Void
  let delete: () -> Void

  private let rows: [[Character]] = [["1", "2", "3"], ["4", "5", "6"], ["7", "8", "9"]]

  var body: some View {
    VStack(spacing: 20) {
      ForEach(rows, id: \.self) { row in
        HStack(spacing: 20) {
          ForEach(row, id: \.self) { key($0) }
        }
      }
      HStack(spacing: 20) {
        Color.clear.frame(width: 120, height: 80)
        key("0")
        Button(action: delete) {
          Image(systemName: "delete.left").frame(width: 120, height: 80)
        }
        .accessibilityLabel("Delete")
        .accessibilityIdentifier("tv.lock.delete")
      }
    }
    .disabled(!enabled)
    .focusSection()
  }

  private func key(_ digit: Character) -> some View {
    Button { press(digit) } label: {
      Text(String(digit)).font(.title2.weight(.semibold)).frame(width: 120, height: 80)
    }
    .accessibilityIdentifier("tv.lock.key.\(digit)")
  }
}
#endif
