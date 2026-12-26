// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Getting a library onto the Apple TV (docs/plans/apple-tv.md "Pairing"): the sample library with
// one press, or the person's own server through the pairing link MediaViewer shows on their
// computer, pasted from their iPhone (tvOS offers the iPhone's keyboard for this field), never typed
// with the remote. As on the phone, the TV shows the library's name and key fingerprint and the
// person confirms they match the computer's before pairing finishes.
import MobileKit
import SwiftUI
import TVKit

#if os(tvOS)  // the TV's own screens; the package also builds for iOS, for TVKit's tests

struct WelcomeScreen: View {
  @Bindable var model: TVModel
  @State private var pairing: PairRequest?

  var body: some View {
    VStack(spacing: 48) {
      Spacer()
      Image(systemName: "photo.stack")
        .font(.system(size: 120, weight: .light))
        .foregroundStyle(.secondary)
      Text("MediaViewer")
        .font(.system(size: 76, weight: .semibold))
      Text("Your photos and videos, from your own server, on the big screen.")
        .font(.title3)
        .foregroundStyle(.secondary)
      HStack(spacing: 40) {
        Button("Connect to your server") { pairing = PairRequest(code: nil) }
          .accessibilityIdentifier("tv.welcome.connect")
        Button("Try the sample library") { pairing = PairRequest(code: "SAMPLE") }
          .accessibilityIdentifier("tv.welcome.sample")
      }
      .padding(.top, 24)
      Spacer()
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .fullScreenCover(item: $pairing) { request in
      PairScreen(model: model, given: request.code) { pairing = nil }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color.black.ignoresSafeArea())  // the welcome screen must not show through
    }
    #if DEBUG
    // Checking in the Simulator: open a library at launch without the remote.
    .task {
      if let code = ProcessInfo.processInfo.environment["MV_TV_PAIR_CODE"], !code.isEmpty { pairing = PairRequest(code: code) }
    }
    #endif
  }
}

struct PairRequest: Identifiable {
  let id = UUID()
  let code: String?
}

struct PairScreen: View {
  @Bindable var model: TVModel
  let given: String?
  let close: () -> Void

  private enum Phase: Equatable {
    case askForLink
    case reading
    case check(LibraryIdentity)
    case pairing(String)
    case failed(String)
  }

  @State private var phase: Phase = .askForLink
  @State private var pasted = ""
  @State private var code = ""

  private var isSample: Bool {
    ["SAMPLE", "GUEST", "LOCKED"].contains(code.uppercased()) || code.lowercased().hasPrefix("mediaviewer://sample")
  }

  var body: some View {
    VStack(spacing: 40) {
      switch phase {
      case .askForLink: askForLink
      case .reading: ProgressView("Reading the code…")
      case .check(let identity): check(identity)
      case .pairing(let step): ProgressView(step)
      case .failed(let line):
        Text(line).font(.title3).multilineTextAlignment(.center)
        HStack(spacing: 40) {
          // A code given (the sample library) is asked for again; a pasted one goes back to the field.
          Button("Try again") {
            if given != nil { Task { await read() } } else { phase = .askForLink }
          }
          Button("Cancel", action: close)
        }
      }
    }
    .padding(80)
    .frame(maxWidth: 1400)
    .task {
      if let given {
        code = given
        await read()
      }
    }
  }

  private var askForLink: some View {
    VStack(alignment: .leading, spacing: 32) {
      Text("Connect to your server").font(.title2.weight(.semibold))
      Text("""
        1. On your Mac or PC, open MediaViewer and choose Add a phone. It shows a code and a pairing link.
        2. Copy the pairing link to your iPhone (Universal Clipboard does it on a Mac).
        3. Select the field below. Your iPhone offers its keyboard for this Apple TV: paste the link there.
        """)
        .font(.body)
        .foregroundStyle(.secondary)
      TextField("Pairing link", text: $pasted)
        .accessibilityIdentifier("tv.pair.link")
        .onSubmit { Task { await submit() } }
      HStack(spacing: 40) {
        Button("Connect") { Task { await submit() } }
          .disabled(PairingInput.code(in: pasted) == nil)
        Button("Cancel", action: close)
      }
    }
  }

  private func check(_ identity: LibraryIdentity) -> some View {
    VStack(spacing: 32) {
      if identity.isSample {
        Text("The sample library").font(.title2.weight(.semibold))
        Text("A few photos and videos to try MediaViewer with. Nothing of yours is involved.")
          .foregroundStyle(.secondary)
        guestLine(identity)
        HStack(spacing: 40) {
          Button("Open it") { Task { await pair(identity) } }
            .accessibilityIdentifier("tv.pair.confirm")
          Button("Cancel", action: close)
        }
      } else {
        Text("Does your computer show the same?").font(.title2.weight(.semibold))
        Text(identity.name).font(.title3)
        Text(identity.fingerprint)
          .font(.system(.title3, design: .monospaced))
          .padding(24)
          .background(.thinMaterial, in: RoundedRectangle(cornerRadius: 16))
        guestLine(identity)
        HStack(spacing: 40) {
          Button("They match") { Task { await pair(identity) } }
            .accessibilityIdentifier("tv.pair.confirm")
          Button("They don't match") {
            phase = .failed("Don't connect: this code is not from your computer. Make a new one on your computer.")
          }
        }
      }
    }
  }

  @ViewBuilder
  private func guestLine(_ identity: LibraryIdentity) -> some View {
    if let guestFor = identity.guestFor {
      Text(TVWords.guestAccess(for: guestFor)).foregroundStyle(.secondary)
    }
    if identity.lockRequired {
      Text(TVWords.lockAtPairing).foregroundStyle(.secondary).multilineTextAlignment(.center)
        .frame(maxWidth: 1200)
    }
  }

  private func submit() async {
    guard let found = PairingInput.code(in: pasted) else { return }
    code = found
    await read()
  }

  private func read() async {
    phase = .reading
    do {
      let identity = try await model.services.connection.identify(code: code)
      // A library its owner requires locked opens here only with its PIN: one without stays out.
      phase = identity.lockRequired && !identity.lockPin ? .failed(TVWords.lockRequired) : .check(identity)
    } catch let failure as PairingFailure {
      phase = .failed(TVWords.line(for: failure, sample: isSample))
    } catch {
      phase = .failed(TVWords.line(for: .codeNotReadable, sample: isSample))
    }
  }

  private func pair(_ identity: LibraryIdentity) async {
    phase = .pairing(identity.isSample ? "Opening the sample library…" : "Connecting…")
    do {
      for try await event in model.services.connection.pair(code: code, confirmed: identity) {
        if case .working(let step) = event, !identity.isSample { phase = .pairing(Self.words(for: step)) }
      }
      guard !Task.isCancelled else { return }
      model.paired()
      close()
    } catch let failure as PairingFailure {
      phase = .failed(TVWords.line(for: failure, sample: isSample))
    } catch {
      phase = .failed(TVWords.line(for: .codeNotReadable, sample: isSample))
    }
  }

  static func words(for step: PairingStep) -> String {
    switch step {
    case .mac: return "Checking the code…"
    case .synology: return "Connecting to your server…"
    case .outsideRoute: return "Checking it can be reached from outside your home…"
    }
  }
}

struct FirstCopyScreen: View {
  @Bindable var model: TVModel

  private enum State: Equatable {
    case starting
    case copying(done: Int64, total: Int64)
    case failed(String)
  }

  @State private var state: State = .starting
  @State private var attempt = 0

  var body: some View {
    VStack(spacing: 40) {
      Text(model.connection.isSample ? "Opening the sample library" : "Copying your library")
        .font(.title2.weight(.semibold))
      switch state {
      case .starting:
        ProgressView()
      case .copying(let done, let total):
        ProgressView(value: total > 0 ? Double(done) / Double(total) : 0)
          .frame(width: 900)
        Text("\(ByteCountFormatter.string(fromByteCount: done, countStyle: .file)) of \(ByteCountFormatter.string(fromByteCount: total, countStyle: .file))")
          .foregroundStyle(.secondary)
      case .failed(let line):
        Text(line).foregroundStyle(.secondary)
        HStack(spacing: 40) {
          Button("Try again") { attempt += 1 }
          Button("Forget this library") { model.forgetLibrary() }
        }
      }
    }
    .task(id: attempt) { await copy() }
  }

  private func copy() async {
    state = .starting
    do {
      // The TV is never on mobile data.
      for try await event in model.services.sync.firstCopy(overMobileData: true) {
        switch event {
        case .waitingForWiFi(let total): state = .copying(done: 0, total: total)
        case .copying(let done, let total), .resuming(let done, let total): state = .copying(done: done, total: total)
        }
      }
      guard !Task.isCancelled else { return }
      model.copied()
    } catch {
      guard !Task.isCancelled else { return }
      state = .failed(TVWords.line(for: (error as? CopyFailure) ?? .synologyUnreachable, sample: model.connection.isSample))
    }
  }
}
#endif
