// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// docs/plans/mobile.md §12: the library's 6-digit PIN, typed on the lock screen. Six dots, a line
// for a wrong PIN or the wait after too many, and a keypad; the sixth digit sends it.
import MobileKit
import SwiftUI

struct PhonePinPad: View {
  let lock: AppLock
  @State private var typed = ""
  @State private var line = ""
  @State private var now = Date()
  private let tick = Timer.publish(every: 1, on: .main, in: .common).autoconnect()

  private var waitLeft: Int? {
    guard let until = lock.pins.waitUntil else { return nil }
    let left = Int(until.timeIntervalSince(now).rounded(.up))
    return left > 0 ? left : nil
  }

  private var busy: Bool { lock.pins.isChecking || waitLeft != nil }

  var body: some View {
    VStack(spacing: 16) {
      Text(LockCopy.enterPin)
        .font(.subheadline)
        .foregroundStyle(Theme.body)
      HStack(spacing: 14) {
        ForEach(0..<PinGate.digits, id: \.self) { i in
          Circle()
            .strokeBorder(Theme.title, lineWidth: 1.5)
            .background(Circle().fill(i < typed.count ? Theme.title : .clear))
            .frame(width: 14, height: 14)
        }
      }
      .accessibilityElement()
      .accessibilityLabel("\(typed.count) of \(PinGate.digits) digits")
      .accessibilityIdentifier("lock.pin.dots")
      Text(waitLeft.map(LockCopy.wait) ?? (line.isEmpty ? (lock.pinHint ?? " ") : line))
        .font(.footnote)
        .foregroundStyle(line.isEmpty && waitLeft == nil ? Theme.body : Theme.danger)
        .multilineTextAlignment(.center)
        .fixedSize(horizontal: false, vertical: true)
        .accessibilityIdentifier("lock.pin.line")
      Grid(horizontalSpacing: 20, verticalSpacing: 14) {
        ForEach([["1", "2", "3"], ["4", "5", "6"], ["7", "8", "9"]], id: \.self) { row in
          GridRow { ForEach(row, id: \.self) { key($0) } }
        }
        GridRow {
          Color.clear.frame(width: 72, height: 72)
          key("0")
          Button { if !typed.isEmpty { typed.removeLast() } } label: {
            Image(systemName: "delete.left").font(.title3).frame(width: 72, height: 72)
          }
          .foregroundStyle(Theme.title)
          .disabled(typed.isEmpty || busy)
          .accessibilityLabel("Delete")
          .accessibilityIdentifier("lock.pin.delete")
        }
      }
    }
    .onReceive(tick) { now = $0 }
  }

  private func key(_ digit: String) -> some View {
    Button { press(digit) } label: {
      Text(digit)
        .font(.title.weight(.regular))
        .frame(width: 72, height: 72)
        .background(Circle().fill(Theme.surface))
    }
    .foregroundStyle(Theme.title)
    .disabled(busy)
    .accessibilityIdentifier("lock.pin.\(digit)")
  }

  private func press(_ digit: String) {
    guard typed.count < PinGate.digits, !busy else { return }
    typed += digit
    line = ""
    guard typed.count == PinGate.digits else { return }
    let pin = typed
    Task {
      let outcome = await lock.enterPin(pin)
      typed = ""
      now = Date()
      switch outcome {
      case .opened, .waiting: line = ""
      case .wrong(let until): line = until == nil ? LockCopy.wrongPin : ""
      case .unusable: line = LockCopy.unusablePin
      }
    }
  }
}
