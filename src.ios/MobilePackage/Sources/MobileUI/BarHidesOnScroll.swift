import SwiftUI

extension EnvironmentValues {
  /// Owner, 2026-12-14: on a library page the navigation bar gets out of the way of the photos.
  /// Set on the pages that want it; off in Select mode, where the bar holds the actions.
  @Entry var barHidesOnScroll = false
}

/// Hides the navigation bar while the photos scroll down, and brings it back on the way up or at
/// the top, as Safari and Photos do. The bounce past either end is not a direction.
private struct BarHidesOnScroll: ViewModifier {
  @Environment(\.barHidesOnScroll) private var enabled
  @Environment(\.accessibilityReduceMotion) private var reduceMotion
  @State private var hidden = false
  /// Where the last change of direction was: the bar moves once the scroll has gone this far past it.
  @State private var anchor: CGFloat = 0

  private static let travel: CGFloat = 24

  func body(content: Content) -> some View {
    content
      .onScrollGeometryChange(for: Offset.self) { geometry in
        Offset(y: geometry.contentOffset.y + geometry.contentInsets.top,
               max: max(0, geometry.contentSize.height - geometry.containerSize.height + geometry.contentInsets.top
                          + geometry.contentInsets.bottom))
      } action: { _, now in
        guard enabled else { return }
        if now.y <= Self.travel { set(false, at: now.y); return }
        guard now.y <= now.max else { return }  // the bounce at the bottom
        let moved = now.y - anchor
        if hidden ? moved < 0 : moved > 0 {
          if abs(moved) > Self.travel { set(!hidden, at: now.y) }
        } else {
          anchor = now.y  // still going the bar's way: the threshold counts from here
        }
      }
      .onChange(of: enabled) { _, on in if !on { hidden = false } }
      .toolbarVisibility(enabled && hidden ? .hidden : .automatic, for: .navigationBar)
  }

  private func set(_ hide: Bool, at y: CGFloat) {
    anchor = y
    guard hide != hidden else { return }
    withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.2)) { hidden = hide }
  }

  private struct Offset: Equatable {
    var y: CGFloat
    var max: CGFloat
  }
}

extension View {
  func barHidesOnScroll() -> some View { modifier(BarHidesOnScroll()) }
}
