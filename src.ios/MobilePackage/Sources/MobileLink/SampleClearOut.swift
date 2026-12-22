// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// The sample library's Clear out demo (#832 S7; owner 2026-11-12: every phone feature demoable in
// SAMPLE). The signed sample has no junk in it, and republishing it needs the owner's OK, so the
// demo pile is drawn here: made-up screenshots, a pocket shot and a meme, with the reasons the
// desktop's rules give such files. Binning them hides them on this phone only; nothing of the
// person's Photos or of the sample's catalogue is touched.
import Foundation
import MobileKit
import UIKit

enum SampleClearOut {
  struct Demo {
    let id: String
    let piles: [String]
    let reasons: [String]
    let screen: String
    let bytes: Int64
    let daysOld: Int
    let draw: Drawing
  }

  enum Drawing { case chat, app, map, black, meme, settings }

  static let demos: [Demo] = [
    Demo(id: "sample-clearout-1", piles: ["likely_junk", "old_screenshots"],
         reasons: ["screenshot", "screen_size", "png", "no_camera", "looks_chat", "over_a_year"],
         screen: "iPhone 15", bytes: 1_240_000, daysOld: 540, draw: .chat),
    Demo(id: "sample-clearout-2", piles: ["old_screenshots"], reasons: ["screenshot", "screen_size", "png", "over_a_year"],
         screen: "iPhone 15", bytes: 980_000, daysOld: 420, draw: .map),
    Demo(id: "sample-clearout-3", piles: ["old_screenshots"], reasons: ["screenshot", "screen_size", "png", "looks_app", "over_a_year"],
         screen: "iPhone 15", bytes: 760_000, daysOld: 610, draw: .settings),
    Demo(id: "sample-clearout-4", piles: ["recent_screenshots"], reasons: ["screenshot", "screen_size", "png", "looks_app"],
         screen: "iPhone 15", bytes: 820_000, daysOld: 75, draw: .app),
    Demo(id: "sample-clearout-5", piles: ["likely_junk", "black_shots"], reasons: ["black", "pocket"],
         screen: "", bytes: 310_000, daysOld: 200, draw: .black),
    Demo(id: "sample-clearout-6", piles: ["memes_and_apps"], reasons: ["no_camera", "looks_meme", "text"],
         screen: "", bytes: 140_000, daysOld: 380, draw: .meme),
  ]

  static func candidates(hiding kept: LinkClearOut.Kept) -> [ClearOutCandidate] {
    demos.filter { !kept.sampleBinned.contains($0.id) && !kept.sample.contains($0.id) && !kept.samplePiles.contains(pile(of: $0)) }
      .map { d in
        ClearOutCandidate(id: d.id, place: .photos, piles: d.piles, reasons: d.reasons, screen: d.screen, bytes: d.bytes,
                          takenAt: Date(timeIntervalSinceNow: -Double(d.daysOld) * 86_400), isDemo: true)
      }
  }

  static func isDemo(_ id: String) -> Bool { id.hasPrefix("sample-clearout-") }

  private static func pile(of d: Demo) -> String { d.piles.first { $0 != ClearOutPiles.likelyJunk } ?? "" }

  /// The demo's picture, drawn at a phone screen's shape (the black shot and meme at a photo's).
  static func picture(_ id: String) -> UIImage? {
    guard let d = demos.first(where: { $0.id == id }) else { return nil }
    let size = d.draw == .black || d.draw == .meme ? CGSize(width: 600, height: 600) : CGSize(width: 393, height: 852)
    let format = UIGraphicsImageRendererFormat()
    format.scale = 2
    return UIGraphicsImageRenderer(size: size, format: format).image { ctx in
      let c = ctx.cgContext
      let w = size.width, h = size.height
      func box(_ r: CGRect, _ color: UIColor, radius: CGFloat = 12) {
        color.setFill()
        UIBezierPath(roundedRect: r, cornerRadius: radius).fill()
      }
      func text(_ s: String, _ at: CGPoint, size: CGFloat, _ color: UIColor = .label, weight: UIFont.Weight = .regular) {
        (s as NSString).draw(at: at, withAttributes: [.font: UIFont.systemFont(ofSize: size, weight: weight),
                                                     .foregroundColor: color])
      }
      switch d.draw {
      case .chat:
        box(CGRect(x: 0, y: 0, width: w, height: h), .demoBackground, radius: 0)
        box(CGRect(x: 0, y: 0, width: w, height: 110), .demoSecondaryBackground, radius: 0)
        text("Sam", CGPoint(x: w / 2 - 18, y: 64), size: 18, weight: .semibold)
        let lines: [(String, Bool)] = [("Are we still on for Friday?", false), ("Yes! 7pm?", true),
                                       ("Perfect, see you there", false), ("Bring the board game", false),
                                       ("Which one?", true), ("The one with the trains", false)]
        for (n, line) in lines.enumerated() {
          let y = 140 + CGFloat(n) * 70
          let width = CGFloat(line.0.count) * 8.5 + 28
          box(CGRect(x: line.1 ? w - width - 16 : 16, y: y, width: width, height: 44),
              line.1 ? .systemBlue : .demoFill, radius: 20)
          text(line.0, CGPoint(x: (line.1 ? w - width - 16 : 16) + 14, y: y + 12), size: 15, line.1 ? .white : .label)
        }
      case .map:
        box(CGRect(x: 0, y: 0, width: w, height: h), UIColor(red: 0.91, green: 0.94, blue: 0.88, alpha: 1), radius: 0)
        UIColor.white.setStroke()
        for n in 0..<9 {
          let p = UIBezierPath()
          p.lineWidth = n % 3 == 0 ? 14 : 6
          p.move(to: CGPoint(x: 0, y: CGFloat(n) * 110 + 30))
          p.addLine(to: CGPoint(x: w, y: CGFloat(n) * 90 + 120))
          p.stroke()
        }
        box(CGRect(x: w / 2 - 12, y: h / 2 - 12, width: 24, height: 24), .systemRed, radius: 12)
        box(CGRect(x: 16, y: h - 170, width: w - 32, height: 130), .demoBackground, radius: 18)
        text("Parking, level 3", CGPoint(x: 32, y: h - 150), size: 20, weight: .semibold)
        text("Saved 2 hours ago", CGPoint(x: 32, y: h - 118), size: 15, .secondaryLabel)
      case .settings, .app:
        box(CGRect(x: 0, y: 0, width: w, height: h), .demoGroupedBackground, radius: 0)
        text(d.draw == .app ? "Today" : "Wi-Fi", CGPoint(x: 20, y: 60), size: 32, weight: .bold)
        for n in 0..<8 {
          let y = 120 + CGFloat(n) * 64
          box(CGRect(x: 16, y: y, width: w - 32, height: 54), .demoSecondaryGroupedBackground)
          box(CGRect(x: 28, y: y + 12, width: 30, height: 30), [.systemBlue, .systemOrange, .systemGreen, .systemPink][n % 4], radius: 7)
          text(["Network", "Updates", "Steps", "Battery", "Focus", "Screen Time", "Sounds", "Privacy"][n],
               CGPoint(x: 72, y: y + 16), size: 17)
        }
      case .black:
        c.setFillColor(UIColor(white: 0.03, alpha: 1).cgColor)
        c.fill(CGRect(x: 0, y: 0, width: w, height: h))
        c.setFillColor(UIColor(red: 0.12, green: 0.08, blue: 0.05, alpha: 1).cgColor)
        c.fillEllipse(in: CGRect(x: w * 0.55, y: h * 0.1, width: w * 0.6, height: h * 0.5))
      case .meme:
        box(CGRect(x: 0, y: 0, width: w, height: h), .systemTeal, radius: 0)
        box(CGRect(x: 60, y: 140, width: w - 120, height: h - 280), UIColor(white: 1, alpha: 0.35), radius: 30)
        text("WHEN THE MEETING", CGPoint(x: 70, y: 40), size: 44, .white, weight: .heavy)
        text("COULD HAVE BEEN AN EMAIL", CGPoint(x: 20, y: h - 90), size: 40, .white, weight: .heavy)
      }
    }
  }
}

/// The demo screenshots' colours: the phone's own on iPhone and iPad. tvOS has none of these (the
/// Apple TV app compiles MobileLink too), so there they are the light-mode values.
private extension UIColor {
  #if os(tvOS)
  static let demoBackground = UIColor.white
  static let demoSecondaryBackground = UIColor(red: 0.95, green: 0.95, blue: 0.97, alpha: 1)
  static let demoFill = UIColor(red: 0.46, green: 0.46, blue: 0.5, alpha: 0.12)
  static let demoGroupedBackground = UIColor(red: 0.95, green: 0.95, blue: 0.97, alpha: 1)
  static let demoSecondaryGroupedBackground = UIColor.white
  #else
  static var demoBackground: UIColor { .systemBackground }
  static var demoSecondaryBackground: UIColor { .secondarySystemBackground }
  static var demoFill: UIColor { .tertiarySystemFill }
  static var demoGroupedBackground: UIColor { .systemGroupedBackground }
  static var demoSecondaryGroupedBackground: UIColor { .secondarySystemGroupedBackground }
  #endif
}
