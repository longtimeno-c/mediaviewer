// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Clear out (#832 S7): one card at a time. Swipe left to bin, right to keep, up to skip; Undo takes
// the last answer back; a long press keeps every card like it. Nothing moves until the summary's
// "Move to the trash".
import MobileKit
import SwiftUI

enum ClearOutIDs {
  static let settingsRow = "settings.clearOut"
  static let look = "clearOut.look"
  static let card = "clearOut.card"
  static let bin = "clearOut.bin"
  static let keep = "clearOut.keep"
  static let skip = "clearOut.skip"
  static let undo = "clearOut.undo"
  static let keepAll = "clearOut.keepAll"
  static let moveToTrash = "clearOut.moveToTrash"
  static let summary = "clearOut.summary"
  static let done = "clearOut.done"
}

enum ClearOutCopy {
  static let intro = "Clear out finds screenshots, screen recordings, accidental clips and other likely junk on "
    + "this phone and in your server's folders. Nothing is suggested that you favourited, edited, put in an "
    + "album or that looks like an ID, a ticket or a receipt."
  static let howTo = "Swipe left to bin, right to keep, up to skip. Nothing moves until you say so at the end."
  static let nothing = "Nothing to clear out. Things you kept are never suggested again."
  static let noAccess = "Clear out needs full access to Photos (Settings → Privacy → Photos), or a server library "
    + "with folders this phone may change."
  static let photosTrash = "Photos asks before deleting, and keeps them in Recently Deleted for 30 days."
  static let serverTrash = "Files from your server go to its trash, where they can be put back."

  static func bytes(_ n: Int64) -> String { ByteCountFormatter.string(fromByteCount: n, countStyle: .file) }

  static func toBin(_ count: Int, _ bytes: Int64) -> String {
    count == 1 ? "1 to move to the trash (\(Self.bytes(bytes)))" : "\(count) to move to the trash (\(Self.bytes(bytes)))"
  }

  static func result(_ r: ClearOutBinned) -> String {
    var parts = [r.binned == 1 ? "1 moved to the trash" : "\(r.binned) moved to the trash"]
    if r.bytes > 0 { parts[0] += ", \(bytes(r.bytes)) freed" }
    if r.declined > 0 { parts.append("\(r.declined) kept: Photos was not allowed to delete them") }
    if r.failed > 0 { parts.append("\(r.failed) could not be moved and were left as they were") }
    if r.protectedNow > 0 {
      parts.append("\(r.protectedNow) kept: favourited, edited or put in an album since")
    }
    return parts.joined(separator: ". ") + "."
  }

  static func protected(_ n: Int) -> String {
    n == 1 ? "1 more is protected and never shown." : "\(n) more are protected and never shown."
  }
}

struct ClearOutScreen: View {
  @Environment(AppModel.self) private var model
  private var service: ClearOutService { model.services.clearOut }

  enum Stage: Equatable {
    case start, looking, unavailable, reviewing, summary, moving, done(ClearOutBinned)
  }

  @State private var stage = Stage.start
  @State private var review = ClearOutReview([])
  @State private var protectedCount = 0
  @State private var drag = CGSize.zero
  /// The last keeps save: each waits for the one before, so the newest answers are what stays.
  @State private var saving: Task<Void, Never>?

  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 16) {
        switch stage {
        case .start: start
        case .looking: ProgressView("Looking…").frame(maxWidth: .infinity, minHeight: 200)
        case .unavailable: note(ClearOutCopy.noAccess)
        case .reviewing: reviewing
        case .summary, .moving: summary
        case .done(let result): done(result)
        }
      }
      .frame(maxWidth: Theme.readableWidth)
      .padding(Theme.inset)
      .frame(maxWidth: .infinity)
    }
    .background(Theme.ground)
    .navigationTitle("Clear out")
    .navigationBarTitleDisplayMode(.inline)
  }

  // MARK: Stages

  private var start: some View {
    VStack(alignment: .leading, spacing: 12) {
      note(ClearOutCopy.intro)
      note(ClearOutCopy.howTo)
      Button("Look for junk") { Task { await look() } }
        .buttonStyle(PrimaryButtonStyle())
        .accessibilityIdentifier(ClearOutIDs.look)
    }
  }

  @ViewBuilder
  private var reviewing: some View {
    if let card = review.current {
      VStack(spacing: 12) {
        Text(ClearOutPiles.title(card.pile)).font(.headline).foregroundStyle(Theme.title)
        Text("\(review.remaining) left").font(.footnote.monospacedDigit()).foregroundStyle(Theme.body)
        CardView(candidate: card, service: service)
          .offset(drag)
          .rotationEffect(.degrees(Double(drag.width) / 20))
          .overlay(alignment: .top) { dragHint }
          .gesture(DragGesture()
            .onChanged { drag = $0.translation }
            .onEnded { end in
              let t = end.translation
              withAnimation(.snappy) { drag = .zero }
              if t.width < -100 { answer(.bin) } else if t.width > 100 { answer(.keep) } else if t.height < -100 { answer(.skip) }
            })
          .onLongPressGesture { keepAllLikeThis() }
          .accessibilityIdentifier(ClearOutIDs.card)
          .accessibilityElement(children: .combine)
          .accessibilityAction(named: "Bin") { answer(.bin) }
          .accessibilityAction(named: "Keep") { answer(.keep) }
          .accessibilityAction(named: "Skip") { answer(.skip) }
          .accessibilityAction(named: "Keep all like this") { keepAllLikeThis() }
        HStack(spacing: 12) {
          action("Bin", "trash", Theme.danger, ClearOutIDs.bin) { answer(.bin) }
          action("Skip", "arrow.up", Theme.body, ClearOutIDs.skip) { answer(.skip) }
          action("Keep", "checkmark", Theme.accent, ClearOutIDs.keep) { answer(.keep) }
        }
        HStack {
          Button("Undo") {
            review.undo()
            saveKeeps()
          }
            .disabled(!review.canUndo)
            .accessibilityIdentifier(ClearOutIDs.undo)
          Spacer()
          Button("Keep all like this") { keepAllLikeThis() }
            .accessibilityIdentifier(ClearOutIDs.keepAll)
        }
        .font(.subheadline)
      }
    } else {
      // Every card answered: the summary.
      Color.clear.onAppear { stage = .summary }
    }
  }

  private var summary: some View {
    let bins = review.toBin
    return VStack(alignment: .leading, spacing: 12) {
      if bins.isEmpty {
        note(review.queue.isEmpty ? ClearOutCopy.nothing : "Nothing to move to the trash.")
      } else {
        Text(ClearOutCopy.toBin(bins.count, review.toBinBytes)).font(.headline).foregroundStyle(Theme.title)
          .accessibilityIdentifier(ClearOutIDs.summary)
        InfoCard {
          VStack(alignment: .leading, spacing: 8) {
            ForEach(bins) { c in
              HStack {
                Text(ClearOutPiles.title(c.pile)).font(.subheadline).foregroundStyle(Theme.title)
                Spacer()
                Text(ClearOutCopy.bytes(c.bytes)).font(.footnote.monospacedDigit()).foregroundStyle(Theme.body)
                Button("Keep") {
                  review.change(c.id, to: .keep)
                  saveKeeps()
                }
                .font(.footnote).disabled(stage == .moving)
              }
            }
          }
        }
        if bins.contains(where: { $0.place == .photos }) { note(ClearOutCopy.photosTrash) }
        if bins.contains(where: { $0.place == .server }) { note(ClearOutCopy.serverTrash) }
        Button(stage == .moving ? "Moving…" : "Move to the trash") { Task { await moveToTrash() } }
          .buttonStyle(PrimaryButtonStyle())
          .disabled(stage == .moving)
          .accessibilityIdentifier(ClearOutIDs.moveToTrash)
      }
      if protectedCount > 0 { note(ClearOutCopy.protected(protectedCount)) }
      if review.canUndo && stage != .moving {
        Button("Back to the cards") {
          review.undo()
          saveKeeps()
          stage = .reviewing
        }
        .font(.subheadline)
      }
    }
  }

  private func done(_ result: ClearOutBinned) -> some View {
    VStack(alignment: .leading, spacing: 12) {
      note(ClearOutCopy.result(result)).accessibilityIdentifier(ClearOutIDs.done)
      Button("Look again") { Task { await look() } }.buttonStyle(PrimaryButtonStyle())
    }
  }

  // MARK: Parts

  @ViewBuilder
  private var dragHint: some View {
    if drag.width < -40 {
      label("Bin", Theme.danger)
    } else if drag.width > 40 {
      label("Keep", Theme.accent)
    } else if drag.height < -40 {
      label("Skip", Theme.body)
    }
  }

  private func label(_ text: String, _ color: Color) -> some View {
    Text(text).font(.title2.weight(.bold)).foregroundStyle(color)
      .padding(.horizontal, 12).padding(.vertical, 4)
      .background(Theme.surface, in: Capsule())
      .padding(.top, 16)
  }

  private func action(_ title: String, _ symbol: String, _ color: Color, _ id: String,
                      _ run: @escaping () -> Void) -> some View {
    Button(action: run) {
      Label(title, systemImage: symbol).font(.subheadline.weight(.semibold)).foregroundStyle(color)
        .frame(maxWidth: .infinity, minHeight: 44)
        .background(Theme.surface, in: RoundedRectangle(cornerRadius: Theme.cardRadius))
    }
    .accessibilityIdentifier(id)
  }

  private func note(_ text: String) -> some View {
    Text(text).font(.subheadline).foregroundStyle(Theme.body).fixedSize(horizontal: false, vertical: true)
  }

  // MARK: Doing

  private func look() async {
    stage = .looking
    _ = await service.requestPhotosAccess()
    do {
      let found = try await service.find()
      review = ClearOutReview(found.candidates)
      protectedCount = found.protectedCount
      stage = found.candidates.isEmpty ? .summary : .reviewing
    } catch {
      stage = .unavailable
    }
  }

  private func answer(_ decision: ClearOutDecision) {
    review.answer(decision)
    if decision == .keep { saveKeeps() }
    if review.isDone { stage = .summary }
  }

  private func keepAllLikeThis() {
    review.keepAllLikeThis()
    saveKeeps()
    if review.isDone { stage = .summary }
  }

  /// The review's keeps as they stand (it replaces what this review saved before, so an undone keep
  /// is forgotten): saved as they change, so a review cut short by the app being closed keeps them.
  private func saveKeeps() {
    let kept = review.kept, piles = review.keptPiles, reviewed = review.queue
    let service = service, before = saving
    saving = Task {
      await before?.value
      await service.remember(kept: kept, piles: piles, reviewed: reviewed)
    }
  }

  private func moveToTrash() async {
    stage = .moving
    let bins = review.toBin
    saveKeeps()
    let result = await service.bin(bins)
    stage = .done(result)
  }
}

/// One card: the picture, and why it was picked.
private struct CardView: View {
  let candidate: ClearOutCandidate
  let service: ClearOutService
  @State private var picture: UIImage?

  var body: some View {
    VStack(alignment: .leading, spacing: 8) {
      ZStack {
        Theme.lifted
        if let picture {
          Image(uiImage: picture).resizable().scaledToFit()
        } else {
          ProgressView()
        }
        if candidate.isClip {
          Image(systemName: "play.circle.fill").font(.largeTitle).foregroundStyle(.white.opacity(0.85))
        }
      }
      .frame(height: 380)
      .clipShape(RoundedRectangle(cornerRadius: Theme.cardRadius))
      Text(ClearOutPiles.chips(candidate).joined(separator: " · "))
        .font(.footnote).foregroundStyle(Theme.body).fixedSize(horizontal: false, vertical: true)
      HStack {
        if let taken = candidate.takenAt { Text(taken, style: .date) }
        Spacer()
        if candidate.bytes > 0 { Text(ClearOutCopy.bytes(candidate.bytes)) }
        Text(candidate.place == .photos ? "On this phone" : "On your server")
      }
      .font(.caption).foregroundStyle(Theme.body)
    }
    .padding(10)
    .background(Theme.surface, in: RoundedRectangle(cornerRadius: Theme.cardRadius))
    .task(id: candidate.id) {
      picture = nil
      picture = await service.thumbnail(of: candidate, side: 380)
    }
  }
}
