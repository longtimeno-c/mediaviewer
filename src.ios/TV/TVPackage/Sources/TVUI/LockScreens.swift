// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The owner's lock on the TV (TVKit's TVLock, docs/plans/apple-tv.md "Lock"): a window of its own
// above the app's, so it covers a clip or a slideshow as well as the library. In it, a number pad
// the Siri Remote moves through, for the library's 6-digit PIN. Forget is there for a PIN nobody
// remembers; with no PIN from the owner yet, a line says so.
import MobileKit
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

  @State private var typed = ""
  @State private var line: String?
  @State private var confirmingForget = false
  /// Ticks while a wait runs, so the line counts down.
  @State private var tick = Date()

  private var lock: TVLock { model.lock }
  private var waiting: Bool { (lock.pins.waitUntil ?? .distantPast) > tick }

  var body: some View {
    ZStack {
      Color.black.ignoresSafeArea()
      if lock.needsOwnerPin {
        // The owner requires the lock and set no PIN (or it has not come yet): nothing to type.
        VStack(spacing: 40) {
          Image(systemName: "lock.fill").font(.system(size: 64)).foregroundStyle(.secondary)
            .accessibilityHidden(true)
          Text("This library needs its PIN").font(.title2.weight(.semibold)).accessibilityAddTraits(.isHeader)
          Text(TVWords.lockNoPin).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 1200)
          HStack(spacing: 40) {
            Button("Check again") { Task { await model.retryConnection() } }
              .accessibilityIdentifier("tv.lock.check")
            forgetButton
          }
        }
        .confirmationDialog("Forget this library?", isPresented: $confirmingForget, titleVisibility: .visible) {
          forgetConfirmation
        } message: { forgetMessage }
      } else if lock.isLocked {
        // Only the cover while the app is not in front, or once it is open: nothing to press.
        VStack(spacing: 32) {
          Image(systemName: "lock.fill").font(.system(size: 64)).foregroundStyle(.secondary)
            .accessibilityHidden(true)
          Text("MediaViewer is locked").font(.title2.weight(.semibold)).accessibilityAddTraits(.isHeader)
          Text("Enter the library's PIN.").foregroundStyle(.secondary)
          dots
          Text(waiting ? waitLine : (line ?? lock.hint ?? " "))
            .foregroundStyle(.secondary)
            .accessibilityIdentifier("tv.lock.line")
          PinPad(enabled: !waiting && !lock.pins.isChecking, press: press,
                 delete: { if !typed.isEmpty { typed.removeLast() } })
          forgetButton
        }
        .confirmationDialog("Forget this library?", isPresented: $confirmingForget, titleVisibility: .visible) {
          forgetConfirmation
        } message: { forgetMessage }
      }
    }
    .task(id: lock.pins.waitUntil) {
      // Counts the wait down a second at a time, then lets the pad take presses again.
      while let until = lock.pins.waitUntil, until > Date(), !Task.isCancelled {
        tick = Date()
        try? await Task.sleep(for: .seconds(1))
      }
      tick = Date()
    }
    .onChange(of: lock.isLocked) { _, locked in if locked { typed = ""; line = nil } }
  }

  private var forgetButton: some View {
    Button("Forget this library") { confirmingForget = true }
      .accessibilityIdentifier("tv.lock.forget")
  }

  @ViewBuilder private var forgetConfirmation: some View {
    Button("Forget", role: .destructive) { model.forgetLibrary() }
  }

  private var forgetMessage: Text {
    Text("Everything MediaViewer keeps on this Apple TV is removed. Nothing on your server changes. You'll need a new code to connect again.")
  }

  private var waitLine: String {
    let left = max(0, Int(((lock.pins.waitUntil ?? tick).timeIntervalSince(tick)).rounded(.up)))
    let text = left >= 60 ? "\((left + 59) / 60) minute\((left + 59) / 60 == 1 ? "" : "s")" : "\(left) second\(left == 1 ? "" : "s")"
    return "Too many wrong PINs. Try again in \(text)."
  }

  private var dots: some View {
    HStack(spacing: 28) {
      ForEach(0..<PinGate.digits, id: \.self) { i in
        Circle()
          .strokeBorder(.white.opacity(0.7), lineWidth: 3)
          .background(Circle().fill(i < typed.count ? .white : .clear))
          .frame(width: 34, height: 34)
      }
    }
    .accessibilityElement()
    .accessibilityLabel("\(typed.count) of \(PinGate.digits) digits")
    .accessibilityIdentifier("tv.lock.dots")
  }

  private func press(_ digit: Character) {
    guard typed.count < PinGate.digits, !waiting, !lock.pins.isChecking else { return }
    typed.append(digit)
    line = nil
    guard typed.count == PinGate.digits else { return }
    let pin = typed
    Task {
      let outcome = await lock.enter(pin)
      typed = ""
      tick = Date()
      switch outcome {
      case .opened, .waiting: line = nil
      case .wrong(let until): line = until == nil ? "That isn't the library's PIN." : nil
      case .unusable: line = "This library's PIN needs a newer MediaViewer. Update the app."
      }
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
