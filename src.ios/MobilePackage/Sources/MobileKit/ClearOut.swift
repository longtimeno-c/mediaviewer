// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Clear out on the phone (#832 S7): the desktop's piles of likely junk, from this phone's Photos and
// from the server's folders, reviewed one card at a time. Left bins, right keeps, up skips. Nothing
// goes anywhere until the summary's "Move to the trash": Photos asks first and keeps them 30 days in
// Recently Deleted; the server's go to its trash, where its owner can put them back.
import Foundation
import UIKit

/// Where a candidate lives, and so how it is binned.
public enum ClearOutPlace: String, Sendable, Hashable {
  /// This phone's Photos library: PhotoKit, behind its own prompt, into Recently Deleted.
  case photos
  /// A folder on the server (the catalogue's): to the server's trash.
  case server
}

public struct ClearOutCandidate: Sendable, Hashable, Identifiable {
  /// Photos' local identifier, or the catalogue's key.
  public let id: String
  public let place: ClearOutPlace
  /// Every pile it is in (the desktop's ids); `pile` is the one it is reviewed under.
  public let piles: [String]
  public let reasons: [String]
  /// The device whose screen size it has ("iPhone 15"), else "".
  public let screen: String
  public let bytes: Int64
  public let isClip: Bool
  public let takenAt: Date?
  /// A server item, for its picture through the library's images; nil for Photos.
  public let item: MediaItem?
  /// The sample library's demo: nothing real behind it, and its keeps are its own.
  public let isDemo: Bool

  public init(id: String, place: ClearOutPlace, piles: [String], reasons: [String], screen: String = "",
              bytes: Int64 = 0, isClip: Bool = false, takenAt: Date? = nil, item: MediaItem? = nil,
              isDemo: Bool = false) {
    self.isDemo = isDemo
    self.id = id
    self.place = place
    self.piles = piles
    self.reasons = reasons
    self.screen = screen
    self.bytes = bytes
    self.isClip = isClip
    self.takenAt = takenAt
    self.item = item
  }

  /// The pile it shows under, and its bin rate counts toward: its own, never Likely junk.
  public var pile: String { piles.first { $0 != ClearOutPiles.likelyJunk } ?? piles.first ?? "" }

  public static func == (a: Self, b: Self) -> Bool { a.id == b.id && a.place == b.place }
  public func hash(into h: inout Hasher) {
    h.combine(id)
    h.combine(place)
  }
}

/// "Keep all like this": a pile, in one place (the phone's Photos and the server keep their own).
public struct ClearOutKeptPile: Sendable, Hashable {
  public let place: ClearOutPlace
  public let pile: String
  /// Kept in the sample's demo: never hides the person's own pile.
  public let isDemo: Bool

  public init(place: ClearOutPlace, pile: String, isDemo: Bool = false) {
    self.place = place
    self.pile = pile
    self.isDemo = isDemo
  }
}

/// What one look over the phone and the server found.
public struct ClearOutFind: Sendable {
  /// Most obviously junk first.
  public var candidates: [ClearOutCandidate]
  /// Items a protection kept out (favourites, albums, edits, IDs, ...): only counted.
  public var protectedCount: Int
  /// false: the server's folders were not looked at (no catalogue, or no changes allowed there).
  public var serverLooked: Bool

  public init(candidates: [ClearOutCandidate], protectedCount: Int = 0, serverLooked: Bool = false) {
    self.candidates = candidates
    self.protectedCount = protectedCount
    self.serverLooked = serverLooked
  }
}

/// How Move to the trash went.
public struct ClearOutBinned: Sendable, Equatable {
  public var binned: Int
  public var bytes: Int64
  /// Photos' prompt answered "Don't Allow": those are kept, untouched.
  public var declined: Int
  /// Could not be moved (the server refused, or was out of reach): kept, untouched.
  public var failed: Int
  /// Favourited, edited or put in an album since the look: protected now, kept, untouched.
  public var protectedNow: Int

  public init(binned: Int = 0, bytes: Int64 = 0, declined: Int = 0, failed: Int = 0, protectedNow: Int = 0) {
    self.binned = binned
    self.bytes = bytes
    self.declined = declined
    self.failed = failed
    self.protectedNow = protectedNow
  }
}

public enum ClearOutUnavailable: Error, Sendable, Equatable {
  /// Full Photos access was not given and there is no server catalogue to look at.
  case noAccess
}

public protocol ClearOutService: Sendable {
  /// Asks for Photos access if it was never asked; true once full access is given (a limited
  /// selection hides albums, so what is protected cannot be told).
  func requestPhotosAccess() async -> Bool
  /// Judges this phone's Photos and the server's folders. Kept items and kept piles are left out.
  func find() async throws -> ClearOutFind
  func thumbnail(of candidate: ClearOutCandidate, side: CGFloat) async -> UIImage?
  /// Remembers one review's keeps on this phone, so they are never suggested again; `piles`: "keep
  /// all like this", never suggested again from that pile in that place. It replaces what the same
  /// review (`reviewed`, every card it showed) was remembered with before, so it may be called
  /// again as the review goes on and an undone keep is forgotten.
  func remember(kept: [ClearOutCandidate], piles: Set<ClearOutKeptPile>, reviewed: [ClearOutCandidate]) async
  /// Moves these to the trash: Photos' after its prompt, the server's to its trash.
  func bin(_ candidates: [ClearOutCandidate]) async -> ClearOutBinned
  /// Forgets every keep and kept pile: everything may be suggested again.
  func forgetKeeps() async
}

public struct NoClearOut: ClearOutService {
  public init() {}
  public func requestPhotosAccess() async -> Bool { false }
  public func find() async throws -> ClearOutFind { ClearOutFind(candidates: []) }
  public func thumbnail(of candidate: ClearOutCandidate, side: CGFloat) async -> UIImage? { nil }
  public func remember(kept: [ClearOutCandidate], piles: Set<ClearOutKeptPile>, reviewed: [ClearOutCandidate]) async {}
  public func bin(_ candidates: [ClearOutCandidate]) async -> ClearOutBinned { ClearOutBinned() }
  public func forgetKeeps() async {}
}

public enum ClearOutDecision: String, Sendable, Equatable {
  case bin, keep, skip
}

/// The review, as pure state: the card on top, the answers so far, and Undo. The screen draws it.
public struct ClearOutReview: Sendable, Equatable {
  public private(set) var queue: [ClearOutCandidate]
  public private(set) var answers: [String: ClearOutDecision] = [:]
  /// "Keep all like this": piles whose remaining cards were kept in one go.
  public private(set) var keptPiles: Set<ClearOutKeptPile> = []
  private var position = 0
  private var history: [Step] = []

  private struct Step: Sendable, Equatable {
    let position: Int
    /// The answers before the step, of the cards it changed.
    let before: [String: ClearOutDecision?]
    let keptPile: ClearOutKeptPile?
  }

  public init(_ candidates: [ClearOutCandidate]) {
    queue = candidates
  }

  /// The card to answer, else nil: the review is done (the summary shows).
  public var current: ClearOutCandidate? { position < queue.count ? queue[position] : nil }
  public var isDone: Bool { current == nil }
  public var remaining: Int { max(queue.count - position, 0) }
  public var canUndo: Bool { !history.isEmpty }

  public var toBin: [ClearOutCandidate] { queue.filter { answers[$0.id] == .bin } }
  public var toBinBytes: Int64 { toBin.reduce(0) { $0 + $1.bytes } }
  public var kept: [ClearOutCandidate] { queue.filter { answers[$0.id] == .keep } }

  public mutating func answer(_ decision: ClearOutDecision) {
    guard let card = current else { return }
    history.append(Step(position: position, before: [card.id: answers[card.id]], keptPile: nil))
    answers[card.id] = decision
    position += 1
    advance()
  }

  /// Keeps this card and every card after it from the same pile in the same place, and remembers
  /// the pile.
  public mutating func keepAllLikeThis() {
    guard let card = current else { return }
    let pile = ClearOutKeptPile(place: card.place, pile: card.pile, isDemo: card.isDemo)
    var before: [String: ClearOutDecision?] = [:]
    for c in queue[position...] where c.pile == pile.pile && c.place == pile.place {
      before[c.id] = answers[c.id]
      answers[c.id] = .keep
    }
    history.append(Step(position: position, before: before, keptPile: keptPiles.contains(pile) ? nil : pile))
    keptPiles.insert(pile)
    advance()
  }

  /// Takes back the last answer (or keep all like this) and shows its card again.
  public mutating func undo() {
    guard let step = history.popLast() else { return }
    for (id, previous) in step.before { answers[id] = previous }
    if let pile = step.keptPile { keptPiles.remove(pile) }
    position = step.position
  }

  /// A change of mind in the summary: bin a kept card or keep a binned one. A card of a kept pile
  /// that is no longer kept takes the pile out of "keep all like this".
  public mutating func change(_ id: String, to decision: ClearOutDecision) {
    guard let card = queue.first(where: { $0.id == id }) else { return }
    answers[id] = decision
    if decision != .keep { keptPiles = keptPiles.filter { !($0.pile == card.pile && $0.place == card.place) } }
  }

  /// Past the cards already answered (keep all like this answers those ahead).
  private mutating func advance() {
    while position < queue.count, answers[queue[position].id] != nil { position += 1 }
  }
}

/// The desktop's pile ids, and their names (the Mac's `ClearOutText`).
public enum ClearOutPiles {
  public static let likelyJunk = "likely_junk"

  public static func title(_ id: String) -> String {
    switch id {
    case "likely_junk": return "Likely junk"
    case "old_screenshots": return "Screenshots older than a year"
    case "recent_screenshots": return "Recent screenshots"
    case "screen_recordings": return "Screen recordings"
    case "downloaded_clips": return "Downloaded clips"
    case "short_clips": return "Clips under 3 seconds"
    case "still_silent_clips": return "Silent, still clips"
    case "black_shots": return "Black, blank and pocket shots"
    case "saved_from_apps": return "Saved from messages and apps"
    case "memes_and_apps": return "Memes and app screens"
    case "rejected": return "Things you rejected"
    case "old_documents": return "Old receipts and documents"
    default: return "Other"
    }
  }

  public static func reason(_ id: String, screen: String) -> String? {
    switch id {
    case "screenshot": return "Screenshot"
    case "screenshot_name": return "Named as a screenshot"
    case "screen_size": return screen.isEmpty ? "Screen size" : "At \(screen) size"
    case "png": return "PNG"
    case "no_camera": return "No camera"
    case "screen_recording": return "Screen recording"
    case "screen_recording_name": return "Named as a recording"
    case "short": return "Very short"
    case "vertical": return "Vertical"
    case "reencoded": return "Re-encoded"
    case "downloaded_name": return "Downloader's name"
    case "app_handle": return "An app's handle"
    case "black": return "Nearly black"
    case "blank": return "Blank"
    case "pocket": return "Looks like a pocket"
    case "still": return "Nothing moves"
    case "silent": return "No sound"
    case "accidental": return "Started by accident"
    case "looks_screen": return "Looks like a screen"
    case "blurry": return "Blurry"
    case "messaging_name": return "Saved from a chat app"
    case "messaging_size": return "A chat app's size"
    case "no_date": return "No date taken"
    case "looks_app": return "Looks like an app"
    case "looks_chat": return "Looks like a chat"
    case "looks_meme": return "Looks like a meme"
    case "text": return "Mostly text"
    case "over_a_year": return "Over a year old"
    case "rejected": return "Rejected"
    case "document": return "A document"
    case "app_name": return "An app's name"
    default: return nil
    }
  }

  /// The chips under a card: "Screenshot · At iPhone 15 size · Over a year old".
  public static func chips(_ c: ClearOutCandidate) -> [String] {
    c.reasons.compactMap { reason($0, screen: c.screen) }
  }
}
