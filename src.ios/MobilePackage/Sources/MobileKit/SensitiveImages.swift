// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// #833 on the phone: what the desktop blurs (its catalogue's `sensitive` set, sent only while
// Settings → Local search → Sensitive content is on there) is blurred here too: the grid's tiles,
// the filmstrip, and the viewer, which shows the blurred picture and a Show bar until asked.
// "Show" lasts until the app leaves the screen (it locks then, when the lock is on); nothing about
// it is stored. The phone judges nothing itself: no model, no score, only the desktop's set.
import CoreGraphics
import Foundation
import UIKit

/// What the viewer asks of the images it shows: whether one is blurred, and to show it.
public protocol SensitiveGate: AnyObject, Sendable {
  /// Blurred now: in the desktop's set and not shown since the app came to the screen.
  func isBlurred(_ item: MediaItem) -> Bool
  /// Shows the item until the app leaves the screen; its ladder carries on to the real picture.
  func reveal(_ item: MediaItem)
  /// The app left the screen: every item shown is blurred again.
  func blurAgain()
  /// Changes each time something is shown or blurred again, for views that redraw on it.
  var revision: Int { get }
}

/// An `ImageLadder` that blurs the items `flagged` names until they are shown.
public final class SensitiveImages: ImageLadder, SensitiveGate, @unchecked Sendable {
  /// Posted on the main queue when an item is shown or every item is blurred again: tiles load
  /// their picture again.
  public static let changed = Notification.Name("mediaviewer.sensitive.changed")

  private let base: ImageLadder
  private let flagged: @Sendable (MediaID) -> Bool
  private let lock = NSLock()
  private var shown: Set<MediaID> = []
  private var waiters: [UUID: (MediaID, CheckedContinuation<Bool, Never>)] = [:]
  private var blurred = NSCache<NSString, UIImage>()
  private var revisionValue = 0

  /// `flagged`: in the catalogue's set (cheap: called on the main thread for first paint).
  public init(base: ImageLadder, flagged: @escaping @Sendable (MediaID) -> Bool) {
    self.base = base
    self.flagged = flagged
    blurred.countLimit = 2000
  }

  public var revision: Int { lock.withLock { revisionValue } }

  public func isBlurred(_ item: MediaItem) -> Bool { isBlurred(item.id) }

  private func isBlurred(_ id: MediaID) -> Bool {
    guard flagged(id) else { return false }
    return lock.withLock { !shown.contains(id) }
  }

  public func reveal(_ item: MediaItem) {
    let resumed: [CheckedContinuation<Bool, Never>] = lock.withLock {
      shown.insert(item.id)
      revisionValue += 1
      let mine = waiters.filter { $0.value.0 == item.id }
      for key in mine.keys { waiters[key] = nil }
      return mine.values.map(\.1)
    }
    for c in resumed { c.resume(returning: true) }
    Self.post()
  }

  private static func post() {
    DispatchQueue.main.async { NotificationCenter.default.post(name: changed, object: nil) }
  }

  public func blurAgain() {
    let any: Bool = lock.withLock {
      guard !shown.isEmpty else { return false }
      shown.removeAll()
      revisionValue += 1
      return true
    }
    if any { Self.post() }  // nothing was shown: nothing to draw again
  }

  // MARK: - The ladder, blurred where it must be

  public func cachedImage(for id: MediaID) -> UIImage? {
    guard let image = base.cachedImage(for: id) else { return nil }
    return isBlurred(id) ? blur(image, id: id) : image
  }

  public func placeholder(for item: MediaItem) async -> UIImage? {
    guard let image = await base.placeholder(for: item) else { return nil }
    return isBlurred(item) ? blur(image, id: item.id) : image
  }

  public func thumbnail(for item: MediaItem) async -> UIImage? {
    guard let image = await base.thumbnail(for: item) else { return nil }
    return isBlurred(item) ? blur(image, id: item.id) : image
  }

  public func face(for person: Person) async -> UIImage? {
    isBlurred(person.face) ? nil : await base.face(for: person)
  }

  public func cachedFace(for person: Person) -> UIImage? {
    isBlurred(person.face) ? nil : base.cachedFace(for: person)
  }

  /// Blurred: the blurred tile, then nothing until Show, then the real ladder. The original is
  /// never fetched for a picture no one has asked to see.
  public func ladder(for item: MediaItem, fittingPixels: CGSize) -> AsyncThrowingStream<LadderEvent, Error> {
    guard isBlurred(item) else { return base.ladder(for: item, fittingPixels: fittingPixels) }
    return AsyncThrowingStream { continuation in
      let task = Task { [self] in
        if let small = await self.thumbnail(for: item) {
          continuation.yield(.image(small, isOriginal: false))
        }
        guard await waitForShow(item.id) else {
          continuation.finish()
          return
        }
        do {
          for try await event in base.ladder(for: item, fittingPixels: fittingPixels) {
            continuation.yield(event)
          }
          continuation.finish()
        } catch {
          continuation.finish(throwing: error)
        }
      }
      continuation.onTermination = { _ in task.cancel() }
    }
  }

  public func prefetch(_ items: [MediaItem], fittingPixels: CGSize) {
    // A blurred item's original is not fetched ahead: it may never be asked for.
    base.prefetch(items.filter { !isBlurred($0) }, fittingPixels: fittingPixels)
  }

  public func length(for item: MediaItem) async -> TimeInterval? { await base.length(for: item) }
  public func photoFacts(for item: MediaItem) async -> PhotoFacts? { await base.photoFacts(for: item) }

  /// True once the item is shown; false when the wait is cancelled.
  private func waitForShow(_ id: MediaID) async -> Bool {
    let key = UUID()
    return await withTaskCancellationHandler {
      await withCheckedContinuation { (c: CheckedContinuation<Bool, Never>) in
        // Cancelled before this ran: onCancel found no waiter, so none is left behind.
        let now: Bool? = lock.withLock {
          if shown.contains(id) { return true }
          if Task.isCancelled { return false }
          waiters[key] = (id, c)
          return nil
        }
        if let now { c.resume(returning: now) }
      }
    } onCancel: {
      let c = lock.withLock { waiters.removeValue(forKey: key)?.1 }
      c?.resume(returning: false)
    }
  }

  // MARK: - The blur

  /// The picture down to about 10 cells on its long edge, then back up smoothly: nothing of it
  /// can be made out, but its colours stay, as the desktop's blurred tiles (image/sensitive_blur).
  private func blur(_ image: UIImage, id: MediaID) -> UIImage {
    let key = "\(id.catalogue)/\(id.raw)/\(Int(image.size.width * image.scale))" as NSString
    if let hit = blurred.object(forKey: key) { return hit }
    let out = Self.blurred(image) ?? image
    blurred.setObject(out, forKey: key)
    return out
  }

  public static func blurred(_ image: UIImage) -> UIImage? {
    guard let cg = image.cgImage, cg.width > 0, cg.height > 0 else { return nil }
    let long = max(cg.width, cg.height)
    let scale = 10.0 / Double(long)
    let small = CGSize(width: max(1, Int((Double(cg.width) * scale).rounded())),
                       height: max(1, Int((Double(cg.height) * scale).rounded())))
    guard let tiny = draw(cg, into: small, quality: .medium) else { return nil }
    // Up to 64 px on the long edge, smoothly; the view scales that the rest of the way.
    let upScale = 64.0 / Double(long)
    let up = CGSize(width: max(1, Int((Double(cg.width) * upScale).rounded())),
                    height: max(1, Int((Double(cg.height) * upScale).rounded())))
    guard let soft = draw(tiny, into: up, quality: .high) else { return nil }
    return UIImage(cgImage: soft, scale: 1, orientation: image.imageOrientation)
  }

  private static func draw(_ cg: CGImage, into size: CGSize, quality: CGInterpolationQuality) -> CGImage? {
    guard let ctx = CGContext(data: nil, width: Int(size.width), height: Int(size.height), bitsPerComponent: 8,
                              bytesPerRow: 0, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                              bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
    ctx.interpolationQuality = quality
    ctx.draw(cg, in: CGRect(origin: .zero, size: size))
    return ctx.makeImage()
  }
}
